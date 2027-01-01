// SPDX-License-Identifier: MIT
#include "hwmmu_audit.h"

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace xlt
{

bool g_hwmmu_wfi_stats_on = false;
bool g_hwmmu_audit_on = false;

namespace
{

constexpr unsigned kMaxAuditCpus = 16;
constexpr unsigned kMaxTbiPcs = 64;

enum : int {
    kAuditReasonHalted = 0,
    kAuditReasonBudget = 1,
    kAuditReasonWfi = 2,
    kAuditReasonOff = 3,
    kAuditReasonWfeYield = 4,
};

struct CpuSliceState {
    bool ever_entered = false;
    bool running = false;
    bool is_sep = false;
    int last_reason = kAuditReasonOff;
    uint64_t last_ts_ns = 0;
    uint64_t exec_ns = 0;
    uint64_t wfi_ns = 0;
    uint64_t wfe_ns = 0;
    uint64_t bql_gap_ns = 0;
    uint64_t slices_budget = 0;
    uint64_t slices_wfi = 0;
    uint64_t slices_wfe = 0;
    uint64_t slices_other = 0;
    uint64_t total_insns = 0;
};

struct TbiPcEntry {
    uint64_t pc = 0;
    uint64_t count = 0;
    uint16_t top16 = 0;
    uint8_t is_write = 0;
    uint8_t el = 0;
};

struct AuditState {
    std::mutex wfi_mu;
    uint64_t t0_ns = 0;
    uint64_t last_ev_ns = 0;
    uint64_t last_dump_ns = 0;
    uint32_t running_mask = 0;
    uint32_t online_mask = 0;
    uint32_t wfi_mask = 0xFFFFu; /* unbooted CPUs start parked/off */
    uint64_t wall_total_ns = 0;
    uint64_t wall_all_ap_not_running_ns = 0;
    uint64_t wall_all_ap_wfi_ns = 0;
    uint64_t wall_all_9_wfi_ns = 0;
    uint64_t wall_ap_active_hist[9] = {};
    uint64_t wall_sep_running_ns = 0;
    uint64_t wall_sep_wfi_ns = 0;
    CpuSliceState cpus[kMaxAuditCpus] = {};

    /* HWMMU / TBI / PML4 atomic counters (index 0=AP, 1=SEP). */
    std::atomic<uint64_t> slow_data_total[2]{};
    std::atomic<uint64_t> slow_data_non_canon[2]{};
    std::atomic<uint64_t> slow_data_non_canon_rd[2]{};
    std::atomic<uint64_t> slow_data_non_canon_wr[2]{};
    std::atomic<uint64_t> slow_data_non_canon_el0[2]{};
    std::atomic<uint64_t> slow_data_non_canon_el1[2]{};
    std::atomic<uint64_t> slow_data_jit[2]{};
    std::atomic<uint64_t> slow_data_interp[2]{};

    std::atomic<uint64_t> ptw_ok_total[2]{};
    std::atomic<uint64_t> ptw_tbi_stripped_data[2]{};
    std::atomic<uint64_t> ptw_tbi_stripped_fetch[2]{};
    std::atomic<uint64_t> ptw_granule_4k[2]{};
    std::atomic<uint64_t> ptw_granule_16k[2]{};
    std::atomic<uint64_t> ptw_granule_64k[2]{};
    std::atomic<uint64_t> ptw_l2_block[2]{};
    std::atomic<uint64_t> ptw_l3_page[2]{};
    std::atomic<uint64_t> ptw_sprr_on[2]{};
    std::atomic<uint64_t> ptw_gxf_on[2]{};
    std::atomic<uint64_t> ptw_reserved_pml4[2]{};
    std::atomic<uint64_t> pml4_seen[2][512]{};
    std::atomic<uint64_t> va_bits_seen[2][65]{};

    std::atomic<uint64_t> soft_tlb_fills[2]{};
    std::atomic<uint64_t> sprr_switches[2][2]{}; /* [is_sep][for_el0] */
    std::atomic<uint64_t> tlbi_counts[2][4]{};   /* 0=full, 1=va, 2=asid, 3=range */

    std::mutex tbi_pc_mu;
    TbiPcEntry tbi_pcs[kMaxTbiPcs] = {};
    unsigned tbi_pc_n = 0;
    uint64_t tbi_pc_overflow = 0;

    FILE *log_fp = nullptr;
};

AuditState &state()
{
    static AuditState s;
    return s;
}

uint64_t now_ns()
{
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

void advance_wall_locked(AuditState &s, uint64_t ts)
{
    if (s.t0_ns == 0) {
        s.t0_ns = ts;
        s.last_ev_ns = ts;
        s.last_dump_ns = ts;
        return;
    }
    if (ts <= s.last_ev_ns)
        return;
    const uint64_t dt = ts - s.last_ev_ns;
    s.last_ev_ns = ts;
    s.wall_total_ns += dt;

    const uint32_t ap_run_mask = s.running_mask & 0xFFu;
    const unsigned ap_active = static_cast<unsigned>(__builtin_popcount(ap_run_mask));
    s.wall_ap_active_hist[ap_active <= 8u ? ap_active : 8u] += dt;

    const uint32_t online_ap = s.online_mask & 0xFFu;
    if (ap_active == 0) {
        s.wall_all_ap_not_running_ns += dt;
        if (online_ap != 0 && (s.wfi_mask & online_ap) == online_ap) {
            s.wall_all_ap_wfi_ns += dt;
            if ((s.running_mask & (1u << 8)) == 0 && (s.wfi_mask & (1u << 8)) != 0)
                s.wall_all_9_wfi_ns += dt;
        }
    }
    if ((s.running_mask & (1u << 8)) != 0)
        s.wall_sep_running_ns += dt;
    else if ((s.online_mask & (1u << 8)) != 0 && (s.wfi_mask & (1u << 8)) != 0)
        s.wall_sep_wfi_ns += dt;
}

FILE *audit_fp(AuditState &s)
{
    return s.log_fp != nullptr ? s.log_fp : stderr;
}

void dump_snapshot_locked(AuditState &s, uint64_t ts, const char *tag)
{
    FILE *fp = audit_fp(s);
    const double wall_s = static_cast<double>(s.wall_total_ns) / 1e9;
    const double all_ap_wfi_s = static_cast<double>(s.wall_all_ap_wfi_ns) / 1e9;
    const double all_ap_norun_s = static_cast<double>(s.wall_all_ap_not_running_ns) / 1e9;
    const double all_9_wfi_s = static_cast<double>(s.wall_all_9_wfi_ns) / 1e9;
    const double sep_run_s = static_cast<double>(s.wall_sep_running_ns) / 1e9;
    const double sep_wfi_s = static_cast<double>(s.wall_sep_wfi_ns) / 1e9;

    double ap_exec_sum = 0.0;
    double ap_wfi_sum = 0.0;
    double ap_bql_sum = 0.0;
    uint64_t ap_insns_sum = 0;
    for (unsigned i = 0; i < 8; ++i) {
        ap_exec_sum += static_cast<double>(s.cpus[i].exec_ns) / 1e9;
        ap_wfi_sum += static_cast<double>(s.cpus[i].wfi_ns) / 1e9;
        ap_bql_sum += static_cast<double>(s.cpus[i].bql_gap_ns) / 1e9;
        ap_insns_sum += s.cpus[i].total_insns;
    }
    const double sep_exec = static_cast<double>(s.cpus[8].exec_ns) / 1e9;
    const double sep_wfi = static_cast<double>(s.cpus[8].wfi_ns) / 1e9;
    const double sep_bql = static_cast<double>(s.cpus[8].bql_gap_ns) / 1e9;

    if (g_hwmmu_wfi_stats_on) {
        std::fprintf(
            fp,
            "[M9.0-WFI %s t=%.2fs] wall=%.2fs all_ap_wfi=%.2fs (%.1f%%) all_ap_idle=%.2fs (%.1f%%) "
            "all_9_wfi=%.2fs (%.1f%%) | ap_exec_sum=%.2fs ap_wfi_sum=%.2fs ap_bql_sum=%.2fs "
            "ap_insns=%" PRIu64 " | sep_run=%.2fs sep_wfi=%.2fs sep_bql=%.2fs sep_insns=%" PRIu64
            " | ap_conc=[0:%.1f 1:%.1f 2:%.1f 3:%.1f 4:%.1f 5:%.1f 6:%.1f 7:%.1f 8:%.1f]\n",
            tag, wall_s, wall_s, all_ap_wfi_s,
            wall_s > 0 ? 100.0 * all_ap_wfi_s / wall_s : 0.0, all_ap_norun_s,
            wall_s > 0 ? 100.0 * all_ap_norun_s / wall_s : 0.0, all_9_wfi_s,
            wall_s > 0 ? 100.0 * all_9_wfi_s / wall_s : 0.0, ap_exec_sum, ap_wfi_sum, ap_bql_sum,
            ap_insns_sum, sep_exec, sep_wfi, sep_bql, s.cpus[8].total_insns,
            static_cast<double>(s.wall_ap_active_hist[0]) / 1e9,
            static_cast<double>(s.wall_ap_active_hist[1]) / 1e9,
            static_cast<double>(s.wall_ap_active_hist[2]) / 1e9,
            static_cast<double>(s.wall_ap_active_hist[3]) / 1e9,
            static_cast<double>(s.wall_ap_active_hist[4]) / 1e9,
            static_cast<double>(s.wall_ap_active_hist[5]) / 1e9,
            static_cast<double>(s.wall_ap_active_hist[6]) / 1e9,
            static_cast<double>(s.wall_ap_active_hist[7]) / 1e9,
            static_cast<double>(s.wall_ap_active_hist[8]) / 1e9);
        (void)sep_run_s;
        (void)sep_wfi_s;
    }

    if (std::strcmp(tag, "FINAL") == 0) {
        if (g_hwmmu_wfi_stats_on) {
            for (unsigned i = 0; i < 9; ++i) {
                const auto &c = s.cpus[i];
                if (!c.ever_entered)
                    continue;
                std::fprintf(
                    fp,
                    "[M9.0-CPU%u%s] exec=%.2fs wfi=%.2fs wfe=%.2fs bql_gap=%.2fs "
                    "slices(budget=%" PRIu64 " wfi=%" PRIu64 " wfe=%" PRIu64 " other=%" PRIu64
                    ") insns=%" PRIu64 "\n",
                    i, i == 8 ? "(SEP)" : "(AP)", static_cast<double>(c.exec_ns) / 1e9,
                    static_cast<double>(c.wfi_ns) / 1e9, static_cast<double>(c.wfe_ns) / 1e9,
                    static_cast<double>(c.bql_gap_ns) / 1e9, c.slices_budget, c.slices_wfi,
                    c.slices_wfe, c.slices_other, c.total_insns);
            }
        }
        if (g_hwmmu_audit_on) {
            for (unsigned dom = 0; dom < 2; ++dom) {
                const char *dn = dom == 0 ? "AP" : "SEP";
                const uint64_t sdt = s.slow_data_total[dom].load(std::memory_order_relaxed);
                const uint64_t snc = s.slow_data_non_canon[dom].load(std::memory_order_relaxed);
                std::fprintf(
                    fp,
                    "[M9.0-TBI %s] slow_data=%" PRIu64 " (jit=%" PRIu64 " interp=%" PRIu64
                    ") non_canon=%" PRIu64 " (%.4f%% of slow, rd=%" PRIu64 " wr=%" PRIu64
                    " el0=%" PRIu64 " el1=%" PRIu64 ") | fills=%" PRIu64 " ptw_ok=%" PRIu64
                    " ptw_tbi_data=%" PRIu64 " ptw_tbi_fetch=%" PRIu64
                    " | gran(4K=%" PRIu64 " 16K=%" PRIu64 " 64K=%" PRIu64
                    ") blk(L2=%" PRIu64 " L3=%" PRIu64 ") sprr_walks=%" PRIu64 " gxf_walks=%" PRIu64
                    " | sprr_sw(el1=%" PRIu64 " el0=%" PRIu64 ") tlbi(full=%" PRIu64
                    " va=%" PRIu64 " asid=%" PRIu64 " rng=%" PRIu64 ") reserved_pml4=%" PRIu64 "\n",
                    dn, sdt, s.slow_data_jit[dom].load(std::memory_order_relaxed),
                    s.slow_data_interp[dom].load(std::memory_order_relaxed), snc,
                    sdt > 0 ? 100.0 * static_cast<double>(snc) / static_cast<double>(sdt) : 0.0,
                    s.slow_data_non_canon_rd[dom].load(std::memory_order_relaxed),
                    s.slow_data_non_canon_wr[dom].load(std::memory_order_relaxed),
                    s.slow_data_non_canon_el0[dom].load(std::memory_order_relaxed),
                    s.slow_data_non_canon_el1[dom].load(std::memory_order_relaxed),
                    s.soft_tlb_fills[dom].load(std::memory_order_relaxed),
                    s.ptw_ok_total[dom].load(std::memory_order_relaxed),
                    s.ptw_tbi_stripped_data[dom].load(std::memory_order_relaxed),
                    s.ptw_tbi_stripped_fetch[dom].load(std::memory_order_relaxed),
                    s.ptw_granule_4k[dom].load(std::memory_order_relaxed),
                    s.ptw_granule_16k[dom].load(std::memory_order_relaxed),
                    s.ptw_granule_64k[dom].load(std::memory_order_relaxed),
                    s.ptw_l2_block[dom].load(std::memory_order_relaxed),
                    s.ptw_l3_page[dom].load(std::memory_order_relaxed),
                    s.ptw_sprr_on[dom].load(std::memory_order_relaxed),
                    s.ptw_gxf_on[dom].load(std::memory_order_relaxed),
                    s.sprr_switches[dom][0].load(std::memory_order_relaxed),
                    s.sprr_switches[dom][1].load(std::memory_order_relaxed),
                    s.tlbi_counts[dom][0].load(std::memory_order_relaxed),
                    s.tlbi_counts[dom][1].load(std::memory_order_relaxed),
                    s.tlbi_counts[dom][2].load(std::memory_order_relaxed),
                    s.tlbi_counts[dom][3].load(std::memory_order_relaxed),
                    s.ptw_reserved_pml4[dom].load(std::memory_order_relaxed));

                std::fprintf(fp, "[M9.0-PML4 %s] active slots:", dn);
                for (unsigned p = 0; p < 512; ++p) {
                    const uint64_t cnt = s.pml4_seen[dom][p].load(std::memory_order_relaxed);
                    if (cnt != 0)
                        std::fprintf(fp, " [%u]=%" PRIu64, p, cnt);
                }
                std::fprintf(fp, "\n[M9.0-VABITS %s] active:", dn);
                for (unsigned b = 0; b <= 64; ++b) {
                    const uint64_t cnt = s.va_bits_seen[dom][b].load(std::memory_order_relaxed);
                    if (cnt != 0)
                        std::fprintf(fp, " %ub=%" PRIu64, b, cnt);
                }
                std::fprintf(fp, "\n");
            }
            {
                std::lock_guard<std::mutex> lk(s.tbi_pc_mu);
                std::fprintf(fp, "[M9.0-TBI-PCS] distinct=%u overflow=%" PRIu64 "\n", s.tbi_pc_n,
                             s.tbi_pc_overflow);
                for (unsigned i = 0; i < s.tbi_pc_n; ++i) {
                    const auto &e = s.tbi_pcs[i];
                    std::fprintf(fp, "  pc=0x%016" PRIx64 " top16=0x%04x %s el%u count=%" PRIu64 "\n",
                                 e.pc, e.top16, e.is_write ? "WR" : "RD", e.el, e.count);
                }
            }
        }
    } else if (g_hwmmu_audit_on) {
        const uint64_t sdt = s.slow_data_total[0].load(std::memory_order_relaxed);
        const uint64_t snc = s.slow_data_non_canon[0].load(std::memory_order_relaxed);
        const uint64_t rsv = s.ptw_reserved_pml4[0].load(std::memory_order_relaxed) +
                             s.ptw_reserved_pml4[1].load(std::memory_order_relaxed);
        std::fprintf(
            fp,
            "[M9.0-TBI %s t=%.2fs] AP slow_data=%" PRIu64 " non_canon=%" PRIu64
            " (%.4f%%) ptw_ok=%" PRIu64 " fills=%" PRIu64 " sprr_sw=%" PRIu64 "/%" PRIu64
            " tlbi_full=%" PRIu64 " tlbi_va=%" PRIu64 " reserved_pml4=%" PRIu64 "\n",
            tag, wall_s, sdt, snc,
            sdt > 0 ? 100.0 * static_cast<double>(snc) / static_cast<double>(sdt) : 0.0,
            s.ptw_ok_total[0].load(std::memory_order_relaxed),
            s.soft_tlb_fills[0].load(std::memory_order_relaxed),
            s.sprr_switches[0][0].load(std::memory_order_relaxed),
            s.sprr_switches[0][1].load(std::memory_order_relaxed),
            s.tlbi_counts[0][0].load(std::memory_order_relaxed),
            s.tlbi_counts[0][1].load(std::memory_order_relaxed), rsv);
    }
    std::fflush(fp);
    (void)ts;
}

void atexit_dump()
{
    AuditState &s = state();
    std::lock_guard<std::mutex> lk(s.wfi_mu);
    const uint64_t ts = now_ns();
    advance_wall_locked(s, ts);
    dump_snapshot_locked(s, ts, "FINAL");
    if (s.log_fp != nullptr) {
        std::fclose(s.log_fp);
        s.log_fp = nullptr;
    }
}

bool env_on(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
}

} // namespace

void hwmmu_audit_init_once()
{
    static std::once_flag once;
    std::call_once(once, []() {
        g_hwmmu_wfi_stats_on = env_on("XLT_WFI_TIME_STATS");
        g_hwmmu_audit_on = env_on("XLT_HWMMU_AUDIT");
        if (g_hwmmu_wfi_stats_on || g_hwmmu_audit_on) {
            const char *path = std::getenv("XLT_AUDIT_LOG");
            if (path != nullptr && path[0] != '\0') {
                state().log_fp = std::fopen(path, "w");
            }
            std::atexit(atexit_dump);
        }
    });
}

void hwmmu_audit_slice_enter(unsigned cpu_id, bool is_sep)
{
    if (!hwmmu_wfi_stats_enabled())
        return;
    const unsigned id = cpu_id < kMaxAuditCpus ? cpu_id : (kMaxAuditCpus - 1u);
    const uint64_t ts = now_ns();
    AuditState &s = state();
    std::lock_guard<std::mutex> lk(s.wfi_mu);
    advance_wall_locked(s, ts);
    CpuSliceState &c = s.cpus[id];
    c.is_sep = is_sep;
    if (c.ever_entered && !c.running && ts > c.last_ts_ns) {
        const uint64_t gap = ts - c.last_ts_ns;
        if (c.last_reason == kAuditReasonWfi || c.last_reason == kAuditReasonOff ||
            c.last_reason == kAuditReasonHalted) {
            c.wfi_ns += gap;
        } else if (c.last_reason == kAuditReasonWfeYield) {
            c.wfe_ns += gap;
        } else {
            c.bql_gap_ns += gap;
        }
    }
    c.ever_entered = true;
    c.running = true;
    c.last_ts_ns = ts;
    s.online_mask |= (1u << id);
    s.running_mask |= (1u << id);
    s.wfi_mask &= ~(1u << id);
}

void hwmmu_audit_slice_exit(unsigned cpu_id, bool is_sep, int reason, uint64_t insns)
{
    if (!hwmmu_wfi_stats_enabled())
        return;
    const unsigned id = cpu_id < kMaxAuditCpus ? cpu_id : (kMaxAuditCpus - 1u);
    const uint64_t ts = now_ns();
    AuditState &s = state();
    std::lock_guard<std::mutex> lk(s.wfi_mu);
    advance_wall_locked(s, ts);
    CpuSliceState &c = s.cpus[id];
    c.is_sep = is_sep;
    if (c.running && ts > c.last_ts_ns) {
        c.exec_ns += (ts - c.last_ts_ns);
    }
    c.running = false;
    c.last_reason = reason;
    c.last_ts_ns = ts;
    c.total_insns += insns;
    if (reason == kAuditReasonBudget)
        c.slices_budget++;
    else if (reason == kAuditReasonWfi)
        c.slices_wfi++;
    else if (reason == kAuditReasonWfeYield)
        c.slices_wfe++;
    else
        c.slices_other++;

    s.running_mask &= ~(1u << id);
    if (reason == kAuditReasonWfi || reason == kAuditReasonOff || reason == kAuditReasonHalted)
        s.wfi_mask |= (1u << id);
    else
        s.wfi_mask &= ~(1u << id);

    if (ts - s.last_dump_ns >= 5000000000ULL) {
        s.last_dump_ns = ts;
        dump_snapshot_locked(s, ts, "SNAP");
    }
}

void hwmmu_audit_data_access(unsigned cpu_id, bool is_sep, uint64_t va, uint64_t pc,
                             bool is_write, bool is_jit_slow, unsigned el)
{
    (void)cpu_id;
    if (!hwmmu_audit_enabled())
        return;
    AuditState &s = state();
    const unsigned dom = is_sep ? 1u : 0u;
    s.slow_data_total[dom].fetch_add(1, std::memory_order_relaxed);
    if (is_jit_slow)
        s.slow_data_jit[dom].fetch_add(1, std::memory_order_relaxed);
    else
        s.slow_data_interp[dom].fetch_add(1, std::memory_order_relaxed);

    const uint16_t top16 = static_cast<uint16_t>(va >> 48);
    if (top16 != 0x0000u && top16 != 0xffffu) {
        s.slow_data_non_canon[dom].fetch_add(1, std::memory_order_relaxed);
        if (is_write)
            s.slow_data_non_canon_wr[dom].fetch_add(1, std::memory_order_relaxed);
        else
            s.slow_data_non_canon_rd[dom].fetch_add(1, std::memory_order_relaxed);
        if (el == 0)
            s.slow_data_non_canon_el0[dom].fetch_add(1, std::memory_order_relaxed);
        else
            s.slow_data_non_canon_el1[dom].fetch_add(1, std::memory_order_relaxed);

        std::lock_guard<std::mutex> lk(s.tbi_pc_mu);
        for (unsigned i = 0; i < s.tbi_pc_n; ++i) {
            if (s.tbi_pcs[i].pc == pc && s.tbi_pcs[i].top16 == top16) {
                s.tbi_pcs[i].count++;
                return;
            }
        }
        if (s.tbi_pc_n < kMaxTbiPcs) {
            auto &e = s.tbi_pcs[s.tbi_pc_n++];
            e.pc = pc;
            e.count = 1;
            e.top16 = top16;
            e.is_write = is_write ? 1 : 0;
            e.el = static_cast<uint8_t>(el);
        } else {
            s.tbi_pc_overflow++;
        }
    }
}

void hwmmu_audit_translate_ok(unsigned cpu_id, bool is_sep, uint64_t raw_va, uint64_t canon_va,
                              unsigned page_shift, int level, bool is_block, bool execute,
                              bool write, unsigned va_bits, bool sprr_on, bool gxf_on)
{
    (void)write;
    if (!hwmmu_audit_enabled())
        return;
    AuditState &s = state();
    const unsigned dom = is_sep ? 1u : 0u;
    s.ptw_ok_total[dom].fetch_add(1, std::memory_order_relaxed);

    const unsigned pml4 = static_cast<unsigned>((canon_va >> 39) & 0x1ffu);
    s.pml4_seen[dom][pml4].fetch_add(1, std::memory_order_relaxed);
    if (pml4 >= 256u && pml4 <= 259u) {
        const uint64_t n = s.ptw_reserved_pml4[dom].fetch_add(1, std::memory_order_relaxed);
        if (n < 16) {
            std::fprintf(stderr,
                         "XLT_HWMMU_AUDIT_CONFLICT: cpu=%u sep=%u raw_va=0x%" PRIx64
                         " canon_va=0x%" PRIx64 " pml4=%u exec=%u\n",
                         cpu_id, dom, raw_va, canon_va, pml4, execute ? 1u : 0u);
        }
    }

    if (raw_va != canon_va) {
        if (execute)
            s.ptw_tbi_stripped_fetch[dom].fetch_add(1, std::memory_order_relaxed);
        else
            s.ptw_tbi_stripped_data[dom].fetch_add(1, std::memory_order_relaxed);
    }

    if (page_shift == 12u)
        s.ptw_granule_4k[dom].fetch_add(1, std::memory_order_relaxed);
    else if (page_shift == 14u)
        s.ptw_granule_16k[dom].fetch_add(1, std::memory_order_relaxed);
    else
        s.ptw_granule_64k[dom].fetch_add(1, std::memory_order_relaxed);

    if (is_block && level == 2)
        s.ptw_l2_block[dom].fetch_add(1, std::memory_order_relaxed);
    else if (level == 3)
        s.ptw_l3_page[dom].fetch_add(1, std::memory_order_relaxed);

    if (va_bits <= 64u)
        s.va_bits_seen[dom][va_bits].fetch_add(1, std::memory_order_relaxed);
    if (sprr_on)
        s.ptw_sprr_on[dom].fetch_add(1, std::memory_order_relaxed);
    if (gxf_on)
        s.ptw_gxf_on[dom].fetch_add(1, std::memory_order_relaxed);
}

void hwmmu_audit_soft_tlb_fill(bool is_sep)
{
    if (!hwmmu_audit_enabled())
        return;
    state().soft_tlb_fills[is_sep ? 1u : 0u].fetch_add(1, std::memory_order_relaxed);
}

void hwmmu_audit_sprr_switch(bool is_sep, bool for_el0)
{
    if (!hwmmu_audit_enabled())
        return;
    state().sprr_switches[is_sep ? 1u : 0u][for_el0 ? 1u : 0u].fetch_add(
        1, std::memory_order_relaxed);
}

void hwmmu_audit_tlbi(bool is_sep, unsigned kind)
{
    if (!hwmmu_audit_enabled())
        return;
    if (kind < 4u)
        state().tlbi_counts[is_sep ? 1u : 0u][kind].fetch_add(1, std::memory_order_relaxed);
}

} // namespace xlt
