// SPDX-License-Identifier: MIT
/*
 * p2.cpp — stage-1 MMU, synchronous aborts and ERET for the P2 engine.
 *
 * The P2 path is an interpreter over the same neutral Insn model used by the JIT. It is entered
 * only while SCTLR_EL1.M is set, so the M1 flat-RAM fast path is unchanged. Keeping the walker and
 * the exception model in the engine makes the first milestone testable without changing the
 * committed QEMU patch series.
 */
#include "code_cache.h"
#include "sampling.h"
#include "p2.h"
#include "hwmmu_audit.h"
#include "hwmmu/kvm_vcpu.h"

#include "fp.h"
#include "vec.h"

#include "decode.h"
#include "exclusive.h"
#include "libxlt.h"
#include "xlt_insn.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_set>

namespace xlt
{

__extension__ typedef __int128 int128_t;
__extension__ typedef unsigned __int128 uint128_t;

namespace
{

/* How many exceptions may be delivered while the previous one has not ERETed
 * before the engine treats it as a faulting-vector cascade and parks the vCPU. */
constexpr unsigned kNestedExceptionLimit = 8;

/* XLT_TLBI_STATS: count the sources of chain-epoch invalidations and TLB flushes so a
 * full boot can show which guest behaviour keeps resetting the chain tables. */
struct P2InvDbg {
    std::atomic<uint64_t> tlbi_va{0}, tlbi_asid{0}, tlbi_range{0}, tlbi_vmalle1{0},
        tlbi_vmalle1is{0}, tlbi_default{0};
    std::atomic<uint64_t> inv_sctlr{0}, inv_tcr{0}, inv_mair{0}, inv_vbar{0},
        inv_hvc_asid{0}, inv_sprr{0}, inv_gxf{0}, inv_reset{0}, inv_tlbi_api{0};
    std::atomic<uint64_t> remote_ovf{0}, bump_chain_epoch{0}, codehit_chain{0}, drop_half{0},
        drop_asid{0}, drop_va{0}, drop_range{0};
    std::atomic<uint64_t> rpush_full{0}, rpush_va{0}, rpush_asid{0}, rpush_range{0},
        rdrain_ops{0}, asid_scans{0};
    std::atomic<uint64_t> chain_va_inval{0}, chain_va_edges{0};
};

P2InvDbg &p2_inv_dbg()
{
    static P2InvDbg dbg;
    static const bool once = []() {
        const char *e = std::getenv("XLT_TLBI_STATS");
        if (e != nullptr && e[0] != '\0' && e[0] != '0') {
            std::atexit([]() {
                P2InvDbg &d = p2_inv_dbg();
                auto v = [&](const char *nm, const std::atomic<uint64_t> &c) {
                    std::fprintf(stderr, " %s=%llu", nm,
                                 (unsigned long long)c.load(std::memory_order_relaxed));
                };
                std::fprintf(stderr, "XLTTLBI");
                v("tlbi_va", d.tlbi_va); v("tlbi_asid", d.tlbi_asid);
                v("tlbi_range", d.tlbi_range); v("tlbi_vmalle1", d.tlbi_vmalle1);
                v("tlbi_vmalle1is", d.tlbi_vmalle1is); v("tlbi_default", d.tlbi_default);
                v("inv_sctlr", d.inv_sctlr); v("inv_tcr", d.inv_tcr); v("inv_mair", d.inv_mair);
                v("inv_vbar", d.inv_vbar); v("inv_hvc_asid", d.inv_hvc_asid);
                v("inv_sprr", d.inv_sprr); v("inv_gxf", d.inv_gxf); v("inv_reset", d.inv_reset);
                v("inv_tlbi_api", d.inv_tlbi_api); v("remote_ovf", d.remote_ovf);
                v("bump_chain_epoch", d.bump_chain_epoch); v("codehit_chain", d.codehit_chain);
                v("drop_half", d.drop_half); v("drop_asid", d.drop_asid);
                v("drop_va", d.drop_va); v("drop_range", d.drop_range);
                v("rpush_full", d.rpush_full); v("rpush_va", d.rpush_va);
                v("rpush_asid", d.rpush_asid); v("rpush_range", d.rpush_range);
                v("rdrain_ops", d.rdrain_ops); v("asid_scans", d.asid_scans);
                v("chain_va_inval", d.chain_va_inval); v("chain_va_edges", d.chain_va_edges);
                std::fprintf(stderr, "\n");
                std::fflush(stderr);
            });
            return true;
        }
        return false;
    }();
    (void)once;
    return dbg;
}

#define P2DBG(field) p2_inv_dbg().field.fetch_add(1, std::memory_order_relaxed)
#define P2DBG_ADD(field, n) p2_inv_dbg().field.fetch_add((n), std::memory_order_relaxed)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 256ULL * 1024 * 1024;

/* HALT-SET-* diagnostics: opt-in. Under QEMU every vCPU kick used to print one. */
bool halt_diag()
{
    static const bool enabled = std::getenv("XLT_HALT_DIAG") != nullptr;
    return enabled;
}

/* XLT_EXC_TRACE: log every exception entry (ec/iss/pc/from-EL/SPSR/ELR) and every ERET so the
 * EL1<->EL0 transitions and the first delivery of a cascade can be read off one log. */
bool exc_trace()
{
    static const bool enabled = std::getenv("XLT_EXC_TRACE") != nullptr;
    return enabled;
}
constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kGicrBase = 0x080a0000ull;
constexpr uint64_t kGicrFrame = 0x20000ull;
/* -M xlt advertises one redistributor frame per vCPU and allows up to 4 vCPUs; model all of
 * them (frames at or beyond the live CPU count read TYPER, writes are RAZ/WI) so a guest can
 * never fall through to the host bridge and abort QEMU with exit(70). */
constexpr uint64_t kGicrFrames = 4;

/* Guest device windows serviced by the host MMIO bridge (mirrors the -M xlt memory map in
 * xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch and 0004-...-smp.patch). Anything else is
 * not a physical address the host can service: it must become a guest data abort, never an
 * address_space_rw() (which aborts QEMU with exit(70) on an unassigned address). The GICR
 * window is owned by the in-tree GIC model below, not by the host. */
constexpr uint64_t kDevGicdBase = 0x08000000ull;
constexpr uint64_t kDevGicdSize = 0x00010000ull;
constexpr uint64_t kDevUartBase = 0x09000000ull;
constexpr uint64_t kDevUartSize = 0x1000ull;
constexpr uint64_t kDevFwCfgBase = 0x09020000ull;
constexpr uint64_t kDevFwCfgSize = 0x18ull;
constexpr uint64_t kDevPflashBase = 0x00000000ull;
constexpr uint64_t kDevPflashSize = 128ull * 1024ull * 1024ull; /* both 64 MiB banks */
constexpr uint64_t kDevVirtioBase = 0x0a000000ull;
constexpr uint64_t kDevVirtioSize = 32ull * 0x200ull;
constexpr uint64_t kDevPayloadBase = 0xf0000000ull;
constexpr uint64_t kDevPayloadSize = 256ull * 1024ull * 1024ull; /* 0xF0000000..4GiB */

__attribute__((always_inline)) inline bool window_contains(uint64_t addr, unsigned size,
                                                   uint64_t base, uint64_t len)
{
    return addr >= base && len >= size && addr - base <= len - size;
}

/* ICC_PMR_EL1 plus the ICC_* group the in-tree GIC model understands. In external-GIC mode
 * these are owned by the host: the engine must not touch its local ICC state. */
bool is_icc_sysreg(uint32_t reg)
{
    /* PMR lives in C4_C6; the group-0/1 interface words are C8, C9 (AP0R/AP1R) and
     * C11..C12 (DIR, RPR, the SGI requests, IAR, EOIR, HPPIR, BPR, CTLR, SRE, IGRPEN). */
    return reg == 0xc230u || (reg >= 0xc640u && reg <= 0xc64bu) ||
           (reg >= 0xc659u && reg <= 0xc667u);
}

bool icc_trace()
{
    static const bool enabled = std::getenv("XLT_ICC_TRACE") != nullptr;
    return enabled;
}

/* Arch timer registers.  In external-GIC (accelerator) mode the host QEMU owns the arch
 * timer as well: its gt_timer raises the virtual-timer PPI, which re-enters the engine as an
 * external interrupt line.  If the engine kept these reads/writes to itself the host timer
 * would never see a guest deadline and never fire (the guest then spins on CNTVCT). */
bool is_timer_sysreg(uint32_t reg)
{
    switch (reg) {
    case 0xdf00: /* CNTFRQ_EL0 */
    case 0xdf01: /* CNTPCT_EL0 */
    case 0xdf02: /* CNTVCT_EL0 */
    case 0xdf10: /* CNTP_TVAL_EL0 */
    case 0xdf11: /* CNTP_CTL_EL0 */
    case 0xdf12: /* CNTP_CVAL_EL0 */
    case 0xdf18: /* CNTV_TVAL_EL0 */
    case 0xdf19: /* CNTV_CTL_EL0 */
    case 0xdf1a: /* CNTV_CVAL_EL0 */
    case 0xe700: /* CNTVOFF_EL2 */
    case 0xc708: /* CNTKCTL_EL1 */
        return true;
    default:
        return false;
    }
}

/* M1.5f: the hypervisor physical timer (CNTHP_*) is not modelled. Delegation covers it when a
 * host publishes the timer callbacks; without one the access is reported once and left to the
 * host's generic fallback instead of silently reading zero every time. */
bool is_cnthp_sysreg(uint32_t reg)
{
    return reg == 0xf710u || reg == 0xf711u || reg == 0xf712u; /* CNTHP_TVAL/CTL/CVAL_EL2 */
}

bool timer_trace()
{
    static const bool enabled = std::getenv("XLT_TIMER_TRACE") != nullptr;
    return enabled;
}

bool xlt_device_window(uint64_t addr, unsigned size)
{
    const bool ok = window_contains(addr, size, kDevGicdBase, kDevGicdSize) ||
                    window_contains(addr, size, kDevUartBase, kDevUartSize) ||
                    window_contains(addr, size, kDevFwCfgBase, kDevFwCfgSize) ||
                    window_contains(addr, size, kDevPflashBase, kDevPflashSize) ||
                    window_contains(addr, size, kDevVirtioBase, kDevVirtioSize) ||
                    window_contains(addr, size, kDevPayloadBase, kDevPayloadSize) ||
                    window_contains(addr, size, kGicrBase, kGicrFrame * kGicrFrames);
    static const bool dev_log = std::getenv("XLT_DEV_LOG") != nullptr;
    if (!ok && dev_log) {
        static unsigned rejected = 0;
        if (++rejected <= 48u || (rejected & 0xfffffu) == 0u)
            std::fprintf(stderr, "xlt: DEV-REJECT addr=%016llx size=%u n=%u\n",
                         (unsigned long long)addr, size, rejected);
    }
    return ok;
}

/* 4 KiB mask used only where the engine is deliberately 4 KiB-granular: the JIT Inline
 * SoftTLB page index, the compiled-page (IC IVAU) index and the flat MMU-off path.
 * Stage-1 translation derives its own mask from the granule selected by TCR_EL1. */
constexpr uint32_t kPageMask = 0xfff;

/* Stage-1 translation granules.  TCR_EL1.TG0 (bits 15:14) selects the granule for the
 * TTBR0 walk and TG1 (bits 31:30) for the TTBR1 walk, and the two fields do **not** share
 * an encoding: TG0 is 0b00 = 4 KiB, 0b01 = 64 KiB, 0b10 = 16 KiB, while TG1 is
 * 0b01 = 16 KiB, 0b10 = 4 KiB, 0b11 = 64 KiB.  Every level indexes (granule shift - 3) VA
 * bits, so one walker covers all three layouts.  Decoding TG1 with the TG0 table is what
 * made the high half look unmapped: XNU/iBoot program TG1 = 0b01 (16 KiB) and the old
 * "2 means 16 KiB" test read that as 4 KiB, walked the TTBR1 table at the wrong level with
 * a 9-bit index and raised a spurious translation fault on the first kernel-VA access
 * from EL0 (pc=0x700b4fa0, far=0xfffffcf000000000). */
constexpr unsigned kGranule4KShift = 12;
constexpr unsigned kGranule16KShift = 14;
constexpr unsigned kGranule64KShift = 16;
/* TCR_EL1.DS (bit 59): 52-bit intermediate physical addresses, which is what enables a
 * 16 KiB L1 block descriptor (64 GiB). L2 blocks (32 MiB) never need it. */
constexpr uint64_t kTcrDs = 1ULL << 59;

/* The engine that owns the executing slice.  Thread-local (M1.6): the JIT trampolines in this
 * file resolve their host through this slot, so two vCPUs running concurrently on different
 * host threads must never see each other's engine.  It is set by make_current() on the thread
 * that is about to execute the slice and cleared again when the slice ends. */
thread_local P2Engine *g_engine = nullptr;
thread_local void *g_dump_impl_void = nullptr;
thread_local void (*g_dump_cb)(CpuRegs *regs) = nullptr;

/* M1.22: set by the sysreg trampolines when the host's cpreg access check trapped an MRS/MSR;
 * the JIT lowering checks it right after the call and exits without storing. */
thread_local bool g_sysreg_trapped = false;

/* The vCPU that owns the GICv3 distributor programming (cpu0 = the first engine).  A new
 * vCPU's private copy of the distributor state is seeded from it on PSCI CPU_ON so that
 * GICD_CTLR/IGROUPR/priority — programmed once by the boot CPU — are visible to every core. */
/* The vCPU that seeds GIC distributor state into newly created engines.  Written by the
 * constructor (possibly from another host thread) and read by reset paths, so access is
 * atomic. */
std::atomic<P2Engine *> g_boot_engine{nullptr};

/* Registered vCPUs, in PSCI index order.  SEV, TLBI-IS and IC IALLU have to reach all of them;
 * the cooperative scheduler runs on one host thread, the accel path may not, so the registry is
 * guarded by a mutex and every broadcast iterates over a snapshot taken under that lock. */
std::vector<P2Engine *> g_engines;
std::shared_mutex g_engines_mutex;

/* M1.6 opt-in: an isolated engine is not put into g_engines at all, so SEV/TLBI-IS/IC IALLU stay
 * private to it.  That is what lets an accel host run every vCPU on its own thread without a
 * global lock; it is only valid when the guest does not use SGI/SEV for cross-CPU coordination. */
bool g_isolated_engines = false;

/* Every engine, isolated or not.  Exclusive-monitor invalidation is a coherence requirement,
 * not a cooperative broadcast: a store from one vCPU has to drop every other vCPU's
 * reservation on the same 128-byte block, including when the accel host runs each vCPU on
 * its own thread with g_engines left empty (g_isolated_engines==true).  Guarded by the same
 * registry mutex. */
std::vector<P2Engine *> g_excl_engines;

std::vector<P2Engine *> snapshot_engines()
{
    std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
    return g_engines;
}

/* Broadcast helper (M1.6): the registry lock is held while the snapshot is taken *and* used.
 * A snapshot alone cannot make concurrent create/destroy safe — an engine could be destroyed
 * between the copy and the call — so the collection and every call happen under the lock.
 * No callback re-enters the registry (they only touch the target engine's own state), so this
 * cannot deadlock; the lock is not held on the normal execution path. */
template <typename Fn> void for_each_engine(Fn fn)
{
    std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
    const std::vector<P2Engine *> snapshot = g_engines;
    for (P2Engine *engine : snapshot)
        fn(engine);
}

bool isolated_engines_enabled()
{
    return g_isolated_engines;
}

/* Monotonic source of Inline-SoftTLB epochs.  Never reuse a value, not even under concurrency:
 * an epoch is namespaced by vCPU index and published into the shared JitTlbState, so a TLB entry
 * filled by one vCPU can never match another vCPU's current epoch — that only holds if every
 * vCPU takes a distinct value. */
std::atomic<uint64_t> g_tlb_epoch_seq{1};

uint64_t next_tlb_epoch()
{
    return g_tlb_epoch_seq.fetch_add(1, std::memory_order_relaxed);
}

/* Cooperative SMP: IC invalidation and the compiled-page index are process-wide because the
 * translated block cache is shared by every vCPU.  Any CPU's IC IVAU/IALLU must therefore
 * invalidate blocks that any other CPU may execute.  Use separate 262,144-bit (32 KiB)
 * 2-hash VA/PA bloom filters so tens of thousands of 16 KiB shared-cache code pages never
 * saturate the filter and cause false-positive chain flushes on data-page TLBIs. */
static constexpr size_t kCompiledBloomWords = 65536u;
static constexpr uint64_t kCompiledBloomMask = (kCompiledBloomWords * 64ULL) - 1ULL;

struct P2IcState {
    uint64_t epoch = 1;
    uint64_t verify_gen = 0;
    uint64_t va_bloom[kCompiledBloomWords] = {};
    uint64_t pa_bloom[kCompiledBloomWords] = {};
    std::unordered_set<uint64_t> va_pages;
    std::unordered_set<uint64_t> pa_pages;
    std::vector<std::pair<uint64_t, uint64_t>> pending;
};
P2IcState g_ic;

/* SGI delivery across vCPUs; installed by LibXlt when more than one engine exists. */
P2SgiRouter g_sgi_router = nullptr;
/* M1.5c: cooperative PSCI hooks installed by LibXlt (see p2_set_psci_hooks). */
P2PsciCpuOn g_psci_cpu_on = nullptr;
P2PsciAffinity g_psci_affinity = nullptr;
void *g_psci_opaque = nullptr;
P2GicMirror g_gic_mirror = nullptr;
void *g_gic_mirror_opaque = nullptr;
bool g_gic_mirror_active = false;
void *g_sgi_opaque = nullptr;

const Operand &none_operand()
{
    static const Operand none{};
    return none;
}

const Operand &op(const Insn &insn, unsigned index)
{
    return index < insn.operand_count ? insn.operands[index] : none_operand();
}

bool is_imm(const Insn &insn, unsigned index)
{
    return index < insn.operand_count && insn.operands[index].kind == OperandKind::kImm;
}

bool is_reg(const Insn &insn, unsigned index)
{
    return index < insn.operand_count && insn.operands[index].kind == OperandKind::kReg &&
           insn.operands[index].reg.valid();
}

bool is_vec(const Insn &insn, unsigned index)
{
    return index < insn.operand_count && insn.operands[index].kind == OperandKind::kVec;
}

bool is_mem(const Insn &insn, unsigned index)
{
    return index < insn.operand_count && insn.operands[index].kind == OperandKind::kMem;
}

uint64_t mask_width(unsigned bits)
{
    return bits >= 64 ? ~0ULL : ((1ULL << bits) - 1);
}

uint64_t sext(uint64_t value, unsigned bits)
{
    if (bits == 0)
        return 0;
    if (bits >= 64)
        return value;
    /* Mask to `bits` first: callers pass full register values, and the (v ^ m) - m
     * trick only sign-extends when every bit above the sign bit is clear. */
    value &= (1ULL << bits) - 1ULL;
    const uint64_t m = 1ULL << (bits - 1);
    return (value ^ m) - m;
}

} // namespace

void JitDirectEdgeRegistry::add(JitDirectEdge *edge)
{
    if (edge == nullptr)
        return;
    const uint64_t va = __atomic_load_n(&edge->expected_va, __ATOMIC_ACQUIRE);
    const uint64_t page = va >> 12;
    Shard &sh = shards[page & (kShards - 1)];
    std::lock_guard<std::mutex> lock(sh.mu);
    std::vector<JitDirectEdge *> &vec = sh.by_page[page];
    for (JitDirectEdge *e : vec) {
        if (e == edge)
            return;
    }
    vec.push_back(edge);
}

void JitDirectEdgeRegistry::invalidate_range(uint64_t base, uint64_t end)
{
    if (end <= base)
        return;
    const uint64_t first_page = base >> 12;
    const uint64_t last_page = (end - 1) >> 12;
    /* Retire matching edges from the registry: they are re-added by the next patch,
     * so stale edges from promoted/recompiled blocks do not accumulate and make every
     * invalidation walk a huge list. */
    auto scrub = [&](std::vector<JitDirectEdge *> &vec) {
        size_t w = 0;
        for (size_t i = 0; i < vec.size(); ++i) {
            JitDirectEdge *e = vec[i];
            const uint64_t va = __atomic_load_n(&e->expected_va, __ATOMIC_ACQUIRE);
            if (va != kChainInvalidVa && va >= base && va < end) {
                __atomic_store_n(&e->key_epoch, 0ULL, __ATOMIC_RELEASE);
                P2DBG(chain_va_edges);
            } else {
                vec[w++] = e;
            }
        }
        vec.resize(w);
        return vec.empty();
    };
    if (last_page - first_page <= 64ULL) {
        /* Small invalidation (typical TLBI VA): lock only the shards owning the
         * affected pages instead of all 64 shards. */
        for (uint64_t p = first_page;; ++p) {
            Shard &sh = shards[p & (kShards - 1)];
            std::lock_guard<std::mutex> lock(sh.mu);
            auto it = sh.by_page.find(p);
            if (it != sh.by_page.end() && scrub(it->second))
                sh.by_page.erase(it);
            if (p == last_page)
                break;
        }
        return;
    }
    for (size_t s = 0; s < kShards; ++s) {
        Shard &sh = shards[s];
        std::lock_guard<std::mutex> lock(sh.mu);
        if (sh.by_page.empty())
            continue;
        if (last_page - first_page <= 4096) {
            const uint64_t first = first_page + ((s - first_page) & (kShards - 1));
            for (uint64_t p = first; p <= last_page; p += kShards) {
                auto it = sh.by_page.find(p);
                if (it == sh.by_page.end())
                    continue;
                if (scrub(it->second))
                    sh.by_page.erase(it);
            }
        } else {
            for (auto it = sh.by_page.begin(); it != sh.by_page.end();) {
                if (it->first < first_page || it->first > last_page) {
                    ++it;
                    continue;
                }
                if (scrub(it->second))
                    it = sh.by_page.erase(it);
                else
                    ++it;
            }
        }
    }
}

void JitDirectEdgeRegistry::clear()
{
    for (size_t s = 0; s < kShards; ++s) {
        Shard &sh = shards[s];
        std::lock_guard<std::mutex> lock(sh.mu);
        sh.by_page.clear();
    }
}


static void excl_invalidate_peers(uint64_t addr, uint32_t size);

static int gxf_msr_vreg(uint32_t reg, bool *read_only);

namespace {
/* AppleVirtVReg positions the engine models, in apple_virt_hvc.h enum order. */
enum : unsigned {
    kVregSprrConfig = 0,
    kVregGxfConfig = 1,
    kVregSprrMask = 5, /* S3_6_C15_C3_1: SPRR mask, MSR-programmed on the in-band path */
    kVregSprrStatus = 6,
    kVregSprrConfigEl1 = 7, /* S3_6_C15_C1_0 in the SPRR view: NOT the GXF status word */
    kVregGxfStatus = 2,
    kVregGxfEnter = 3,
    kVregGxfAbort = 4,
    kVregAspsrGl11 = 9,
    kVregSpGl11 = 10,
    kVregTpidrGl11 = 11,
    kVregVbarGl11 = 12,
    kVregSpsrGl11 = 13,
    kVregEsrGl11 = 14,
    kVregElrGl11 = 15,
    kVregFarGl11 = 16,
    kVregTtbr0El1 = 17,
    kVregTtbr1El1 = 18,
    kVregTcrEl1 = 19,
    kVregSctlrEl1 = 20,
    kVregSpEl1 = 21,
    kVregLimit = 32,
};
} // namespace

/* M1.28 diagnostic stub (debug-only, default off): XLT_FORCE_RET_PC=<pc>[,<x0>]
 * makes the engine return immediately when execution reaches <pc>, with x0 set to the
 * given value, as if the function at <pc> returned.  Used to test whether skipping a
 * failing self-test (e.g. the corecrypto FIPS POST) lets the boot continue; it is not
 * part of the translation semantics and is only armed through the environment. */
struct ForceRet {
    struct Entry {
        uint64_t pc = 0;   /* as given: runtime VA or kernelcache link/file offset */
        uint64_t x0 = 0;
        bool stop_dump = false; /* XLT_STOP_DUMP_PC: print the XLT_DUMP_PTR bytes and halt */
    };
    bool on = false;
    std::vector<Entry> entries;
};

/* Runtime VA of a kernelcache link/file address, given the kernel entry VA.  The link
 * space is 0xfffffe0007004000 + file, the entry link is 0xfffffe000951c000, so
 * runtime = entry + file - 0x2518000.
 *
 * The two spaces overlap numerically, so the split must use the link base, not a round
 * number: kernelcache file offsets stay below the guest image size (~43 MiB), while every
 * kernel link VA starts at __TEXT (0x7004000).  Values in [0x7004000, 0x10000000) are
 * *link* VAs (e.g. the rsa_sig body at link 0x8c623e0); classifying them as file offsets
 * moved every such debug window 0x7004000 too far, so XLT_CALL_TRACE never armed. */
inline uint64_t force_ret_va(uint64_t pc, uint64_t kernel_anchor)
{
    if (kernel_anchor == 0)
        return pc;
    if (pc >= 0xffff000000000000ull)
        return pc; /* already a runtime VA */
    if (pc >= 0x7004000ull)
        return kernel_anchor + pc - 0x951c000ull; /* kernel link VA */
    return kernel_anchor + pc - 0x2518000ull;     /* kernelcache file offset */
}

inline ForceRet force_ret_cfg()
{
    ForceRet c;
    {
        const char *e = std::getenv("XLT_FORCE_RET_PC");
        if (e != nullptr) {
        /* Accept "<pc>[:<x0>]" entries separated by commas; a bare number below 0x10000
         * following a pc is that pc's return value (the historical "<pc>,<x0>" form). */
        std::vector<std::string> tokens;
        std::string cur;
        for (const char *q = e; *q != '\0'; ++q) {
            if (*q == ',') {
                if (!cur.empty())
                    tokens.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(*q);
            }
        }
        if (!cur.empty())
            tokens.push_back(cur);
        const char *pend = nullptr;
        uint64_t pending_pc = 0;
        bool have_pending = false;
        bool have_x0 = false;
        for (const auto &t : tokens) {
            const char *colon = std::strchr(t.c_str(), ':');
            const uint64_t v = std::strtoull(t.c_str(), const_cast<char **>(&pend), 0);
            if (pend == t.c_str())
                continue;
            if (colon != nullptr) {
                uint64_t x = std::strtoull(colon + 1, nullptr, 0);
                c.entries.push_back({v, x});
                have_pending = false;
                continue;
            }
            if (have_pending && !have_x0 && v < 0x10000ull) {
                c.entries.push_back({pending_pc, v});
                have_pending = false;
                have_x0 = true;
                continue;
            }
            pending_pc = v;
            have_pending = true;
            have_x0 = false;
        }
        if (have_pending)
            c.entries.push_back({pending_pc, 0});
        }
    }
    /* XLT_STOP_DUMP_PC reuses exactly this table: a force-ret entry that prints the
     * XLT_DUMP_PTR bytes and halts instead of redirecting to lr. */
    if (const char *sd = std::getenv("XLT_STOP_DUMP_PC")) {
        const uint64_t p = std::strtoull(sd, nullptr, 0);
        if (p != 0) {
            ForceRet::Entry en;
            en.pc = p;
            en.stop_dump = true;
            c.entries.push_back(en);
        }
    }
    c.on = !c.entries.empty();
    /* Announce the table once per configuration (this runs per instruction). */
    static std::string announced;
    std::string sig;
    for (const auto &en : c.entries) {
        sig += std::to_string(en.pc) + ":" + std::to_string(en.x0) +
               (en.stop_dump ? "s" : "") + ",";
    }
    if (sig != announced) {
        announced = sig;
        for (const auto &en : c.entries)
            std::fprintf(stderr,
                         "xlt: FORCE-RET armed pc=%llx x0=%llx%s (link/file; VA resolved with "
                         "the kernel anchor at run time)\n",
                         (unsigned long long)en.pc, (unsigned long long)en.x0,
                         en.stop_dump ? " stop-dump" : "");
    }
    return c;
}

/* Applies the XLT_FORCE_RET_PC stub to a pc about to execute: sets x0 and returns to lr.
 * Returns true when the stub fired (the caller must not execute the instruction/block). */
/* M1.29 instruction-level differential trace (debug-only, default off):
 * XLT_REGS_TRACE=<link_lo>:<link_hi> prints one line per executed instruction inside the
 * window — pc, raw instruction word, x0..x30, sp and nzcv — so a TCG run (gdb si + info
 * registers over the same window) can be diffed instruction by instruction.  The window is
 * normalised exactly like XLT_FORCE_RET_PC (force_ret_va(), kernelcache link/file or runtime
 * VA), and the accelerator's dispatcher routes the window through the interpreter so the JIT
 * and interpreted paths print identical lines. */
struct RegsTrace {
    bool on = false;
    uint64_t lo = 0;
    uint64_t hi = 0;
};

inline RegsTrace regs_trace_cfg()
{
    const char *e = std::getenv("XLT_REGS_TRACE");
    RegsTrace c;
    if (e == nullptr || *e == '\0')
        return c;
    c.lo = std::strtoull(e, nullptr, 0);
    const char *colon = std::strchr(e, ':');
    c.hi = colon != nullptr ? std::strtoull(colon + 1, nullptr, 0) : 0;
    c.on = c.hi > c.lo;
    return c;
}

/* The window bounds are run through force_ret_va(), so XLT_REGS_TRACE accepts exactly the
 * same forms as XLT_FORCE_RET_PC (kernelcache file offset, low link VA or runtime VA). */
inline bool in_regs_trace_window(const RegsTrace &c, uint64_t pc, uint64_t kernel_anchor)
{
    if (!c.on)
        return false;
    const uint64_t lo = force_ret_va(c.lo, kernel_anchor);
    const uint64_t hi = force_ret_va(c.hi, kernel_anchor);
    return pc >= lo && pc < hi;
}

/* M1.29: XLT_REGS_TRACE_V=1 appends q0..q31 (128-bit, high half first) to each XR line.
 * The original fields stay byte-identical so existing diff scripts keep working. */
inline bool regs_trace_v_on()
{
    const char *e = std::getenv("XLT_REGS_TRACE_V");
    return e != nullptr && *e != '\0' && std::strcmp(e, "0") != 0;
}

inline void print_regs_trace(const CpuRegs *regs, uint64_t pc, uint32_t insn)
{
    std::fprintf(stderr, "XR pc=%016llx insn=%08x", (unsigned long long)pc, insn);
    for (int i = 0; i < 31; ++i)
        std::fprintf(stderr, " x%d=%016llx", i, (unsigned long long)regs->x[i]);
    std::fprintf(stderr, " sp=%016llx nzcv=%02x", (unsigned long long)regs->sp,
                 unsigned(regs->nzcv >> 28) & 0xf);
    if (regs_trace_v_on()) {
        for (int i = 0; i < 32; ++i)
            std::fprintf(stderr, " q%d=%016llx%016llx", i,
                         (unsigned long long)regs->v[i].hi,
                         (unsigned long long)regs->v[i].lo);
    }
    std::fputc('\n', stderr);
}

/* M1.29: XLT_STORE_TRACE=<va_lo>:<va_hi> prints one XS line per guest store whose target
 * VA is in the window (after force_ret_va() normalisation, so link/file/runtime windows all
 * work).  XLT_STORE_TRACE_MAX caps the printed lines (default 200000). */
struct StoreTrace {
    bool on = false;
    uint64_t lo = 0;
    uint64_t hi = 0;
    uint64_t limit = 200000;
};

inline StoreTrace store_trace_cfg()
{
    StoreTrace c;
    const char *e = std::getenv("XLT_STORE_TRACE");
    if (e == nullptr || *e == '\0')
        return c;
    c.lo = std::strtoull(e, nullptr, 0);
    const char *colon = std::strchr(e, ':');
    c.hi = colon != nullptr ? std::strtoull(colon + 1, nullptr, 0) : 0;
    c.on = c.hi > c.lo;
    if (const char *l = std::getenv("XLT_STORE_TRACE_MAX")) {
        const unsigned long long lim = std::strtoull(l, nullptr, 0);
        if (lim != 0)
            c.limit = lim;
    }
    return c;
}

inline bool in_store_trace_window(const StoreTrace &c, uint64_t addr, uint64_t kernel_anchor)
{
    if (!c.on)
        return false;
    const uint64_t lo = force_ret_va(c.lo, kernel_anchor);
    const uint64_t hi = force_ret_va(c.hi, kernel_anchor);
    return addr >= lo && addr < hi;
}

inline void print_store_trace(uint64_t pc, uint64_t addr, unsigned size, uint64_t value)
{
    const unsigned bits = size >= 8 ? 64u : size * 8u;
    const uint64_t mask = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
    std::fprintf(stderr, "XS pc=%016llx addr=%016llx size=%u val=%0*llx\n",
                 (unsigned long long)pc, (unsigned long long)addr, size, (int)(size * 2),
                 (unsigned long long)(value & mask));
}

/* M1.30: XLT_DUMP_VA=<va>:<len>[:<file>][,<va>:<len>[:<file>]...] dumps arbitrary guest
 * VAs through the engine's own VA -> PA walk (read_guest_bytes).  The dump fires at the
 * XLT_STOP_DUMP_PC stop-dump point, or at XLT_DUMP_VA_AT=<pc> (kernelcache link address or
 * runtime VA, normalised like XLT_DUMP_AT_PC).  Each range prints
 *   XLTM va=<va> len=<len> sha256=<hex>
 * with a 256-byte hexdump, and, when <file> is given, writes the raw bytes there.
 * Debug-only, default off; no semantic change. */
struct DumpVaRange {
    uint64_t va = 0;
    uint64_t len = 0;
    std::string file;
    int reg = -1; /* -1: literal va; 0..30: xN; 31: sp (VA resolved at dump time) */
    long long off = 0; /* signed offset added to the register value */
};

struct DumpVaCfg {
    bool on = false;
    uint64_t at_pc = 0;
    std::vector<DumpVaRange> ranges;
};

inline DumpVaCfg dump_va_cfg()
{
    DumpVaCfg c;
    const char *e = std::getenv("XLT_DUMP_VA");
    if (e != nullptr && *e != '\0') {
        /* Token forms:  <va>:<len>[:<file>] | @xN:<len>[:<file>] | reg:<xN|sp>:<off>:<len>[:<file>]
         * The register forms resolve the VA at dump time (x0..x30/sp plus a signed offset), so
         * a buffer whose address is only known at run time (e.g. slide-dependent kernel heap)
         * can be dumped from the stop-dump point without predicting its VA in advance. */
        const char *p = e;
        while (*p != '\0') {
            while (*p == ' ' || *p == ',')
                ++p;
            if (*p == '\0')
                break;
            DumpVaRange r;
            uint64_t va = 0;
            long long off = 0;
            char *end = nullptr;
            bool form_ok = false;
            if (std::strncmp(p, "reg:", 4) == 0) {
                const char *q = p + 4;
                const char *re = q;
                if (re[0] == 'x' || re[0] == 'X') {
                    char *nre = nullptr;
                    const long rn = std::strtol(re + 1, &nre, 10);
                    if (nre != re + 1 && rn >= 0 && rn <= 30) {
                        r.reg = static_cast<int>(rn);
                        q = nre;
                    }
                } else if (re[0] == 's' && re[1] == 'p') {
                    r.reg = 31;
                    q = re + 2;
                }
                if (r.reg >= 0 && *q == ':') {
                    end = const_cast<char *>(q + 1);
                    off = std::strtoull(end, &end, 0);
                    form_ok = true;
                }
            } else if (*p == '@') {
                const char *q = p + 1;
                if (*q == 'x' || *q == 'X')
                    ++q;
                char *re = nullptr;
                const long rn = std::strtol(q, &re, 10);
                if (re != q && rn >= 0 && rn <= 30) {
                    r.reg = static_cast<int>(rn);
                    end = re;
                    form_ok = true;
                } else if (q[0] == 's' && q[1] == 'p') {
                    r.reg = 31;
                    end = const_cast<char *>(q + 2);
                    form_ok = true;
                }
            } else {
                va = std::strtoull(p, &end, 0);
                if (end != p && *end == ':') {
                    form_ok = true;
                } else {
                    end = const_cast<char *>(p);
                }
            }
            if (!form_ok || *end != ':') {
                while (*p != ',' && *p != '\0')
                    ++p;
                continue;
            }
            const char *lp = end + 1;
            const uint64_t len = std::strtoull(lp, &end, 0);
            if (end != nullptr && *end == ':') {
                const char *fs = end + 1;
                const char *fe = fs;
                while (*fe != ',' && *fe != '\0')
                    ++fe;
                r.file.assign(fs, static_cast<size_t>(fe - fs));
                end = const_cast<char *>(fe);
            }
            r.va = va;
            r.len = len;
            r.off = off;
            if (r.len != 0)
                c.ranges.push_back(r);
            p = (end != nullptr) ? end : p;
        }
    }
    if (const char *at = std::getenv("XLT_DUMP_VA_AT")) {
        c.at_pc = std::strtoull(at, nullptr, 0);
    }
    c.on = !c.ranges.empty();
    return c;
}

inline bool force_ret_take(const ForceRet &fr, CpuRegs *regs, uint64_t pc,
                          uint64_t kernel_anchor = 0, const HostOps *host = nullptr)
{
    if (!fr.on)
        return false;
    for (const ForceRet::Entry &en : fr.entries) {
        const uint64_t target = force_ret_va(en.pc, kernel_anchor);
        if (pc != target)
            continue;
        if (en.stop_dump) {
            /* Print the bytes behind every XLT_DUMP_PTR register (default x0,x1) and stop
             * the run: the engine loops exit on halted and the accelerator idles the vCPU. */
            std::fprintf(stderr, "XLTD pc=%016llx stop=1\n", (unsigned long long)pc);
            if (g_dump_cb != nullptr)
                g_dump_cb(regs);
            regs->halted = 1;
            return true;
        }
        std::fprintf(stderr, "xlt: FORCE-RET hit pc=%llx x0=%llx lr=%llx anchor=%llx\n",
                     (unsigned long long)pc, (unsigned long long)en.x0,
                     (unsigned long long)regs->x[30], (unsigned long long)kernel_anchor);
        regs->x[0] = en.x0;
        regs->pc = regs->x[30];
        return true;
    }
    return false;
}


/* ---- M1.32cg (t171): host atomics for guest LSE read-modify-write instructions ----------
 * Every vCPU engine in this process shares the same host bytes of a RAM window, so a guest
 * LSE atomic must be one host atomic on that backing store.  The legacy sequences (the
 * interpreter's read_data -> xlt_lse_op -> write_data and the JIT's emitLoad -> op ->
 * emitStore) are plain load/store pairs: two vCPUs can read the same old value and both
 * write back their update (lost update, or a torn 64-bit value).
 *
 * lse_host_order maps the decoder's lse_order (0 none, 1 acquire, 2 release, 3 acq_rel)
 * onto the C++ memory model.  Accesses are naturally aligned 1/2/4/8-byte operations. */

int lse_host_order(unsigned order)
{
    switch (order) {
    case 1: return __ATOMIC_ACQUIRE;
    case 2: return __ATOMIC_RELEASE;
    case 3: return __ATOMIC_ACQ_REL;
    default: return __ATOMIC_RELAXED;
    }
}

int lse_host_fail_order(unsigned order)
{
    return order == 1 || order == 3 ? __ATOMIC_ACQUIRE : __ATOMIC_RELAXED;
}

template <typename U>
uint64_t lse_host_rmw(U *p, unsigned op, uint64_t src, int order, int fail_order)
{
    const U s = static_cast<U>(src);
    switch (op) {
    case 0: return __atomic_fetch_add(p, s, order);
    case 1: return __atomic_fetch_and(p, static_cast<U>(~s), order);
    case 2: return __atomic_fetch_xor(p, s, order);
    case 3: return __atomic_fetch_or(p, s, order);
    case 8: return __atomic_exchange_n(p, s, order);
    default: {
        /* smax/smin/umax/umin: no host fetch-max; a CAS loop with xlt_lse_op's semantics. */
        U old = __atomic_load_n(p, __ATOMIC_RELAXED);
        for (;;) {
            const U nv =
                static_cast<U>(xlt_lse_op(op, sizeof(U), static_cast<uint64_t>(old), src));
            if (__atomic_compare_exchange_n(p, &old, nv, false, order, fail_order))
                return static_cast<uint64_t>(old);
        }
    }
    }
}

template <typename U>
uint64_t lse_host_cas(U *p, uint64_t cmp, uint64_t newv, int order, int fail_order, bool *wrote)
{
    U expected = static_cast<U>(cmp);
    const U desired = static_cast<U>(newv);
    *wrote = __atomic_compare_exchange_n(p, &expected, desired, false, order, fail_order);
    return static_cast<uint64_t>(expected);
}

/* CASP with 8-byte halves is a 16-byte single-copy atomic compare-swap.  On x86-64 the
 * host's lock cmpxchg16b performs it (gcc only inlines the __int128 builtin with -mcx16,
 * which the build does not pass).  Other hosts fall back to a lock shared by all CASP
 * callers; a mixed 16-byte/8-byte guest access on the same storage is a CONSTRAINED
 * UNPREDICTABLE race in ARM too, so this is the best available fallback. */
bool lse_host_cas16(uint64_t *p, uint64_t *old_lo, uint64_t *old_hi, uint64_t new_lo,
                    uint64_t new_hi, int order)
{
#if defined(__x86_64__)
    (void)order;
    uint64_t lo = *old_lo;
    uint64_t hi = *old_hi;
    unsigned char ok = 0;
    __asm__ __volatile__("lock cmpxchg16b %1\n\tsetz %0"
                         : "=q"(ok), "+m"(*p), "+a"(lo), "+d"(hi)
                         : "b"(new_lo), "c"(new_hi)
                         : "memory", "cc");
    *old_lo = lo;
    *old_hi = hi;
    return ok != 0;
#else
    static std::mutex cas16_lock;
    std::lock_guard<std::mutex> g(cas16_lock);
    (void)order;
    if (p[0] == *old_lo && p[1] == *old_hi) {
        p[0] = new_lo;
        p[1] = new_hi;
        return true;
    }
    *old_lo = p[0];
    *old_hi = p[1];
    return false;
#endif
}

struct P2Engine::Impl {
    const HostOps *host = nullptr;
    /* Back-pointer to the public object, so interpreter trampolines can bind the process-wide
     * current-engine slot (g_engine) to this vCPU without a scheduler call. */
    P2Engine *owner = nullptr;
    CpuRegs *regs = nullptr;
    hwmmu::KvmVcpu *hwmmu_vcpu = nullptr;
    /* Replay of KVM-native guest TLBI ops: the Ring-3 helper already invalidated
     * the shadow roots inside KVM, so host P2 must not enqueue duplicate shadow
     * TLBI commands (which for large ranges would reset all shadow roots). */
    bool suppress_hwmmu_shadow_cmd = false;
    /* Environment knobs consulted on every interpreted instruction / block dispatch / eret /
     * guest store.  They are parsed once per engine at construction: the 2026-12 ignition
     * profile showed getenv+strncmp at ~25% of total boot CPU because these were re-read on
     * every instruction.  The accelerator and the tests set the environment before
     * constructing the engine, so per-engine caching preserves their semantics. */
    bool call_trace_dbg_ = std::getenv("XLT_CALL_TRACE_DBG") != nullptr;
    bool tramp_trace_ = std::getenv("XLT_TRAMP_TRACE") != nullptr;
    bool dbg_pc_ = std::getenv("XLT_DBG_PC") != nullptr;
    bool sev_trace_ = std::getenv("XLT_SEV_TRACE") != nullptr;
    bool smp_trace_ = std::getenv("XLT_SMP_TRACE") != nullptr;
    bool gl0_permissive_ = std::getenv("XLT_GL0_PERMISSIVE") != nullptr;
    bool gl0_entry_log_ = std::getenv("XLT_GL0_ENTRY_LOG") != nullptr;
    bool eret_log_ = std::getenv("XLT_ERET_LOG") != nullptr;
    bool elr_trace_ = std::getenv("XLT_ELR_TRACE") != nullptr;
    bool sctlr_trace_ = std::getenv("XLT_SCTLR_TRACE") != nullptr;
    bool stop_dump_env_ = [] {
        const char *e = std::getenv("XLT_STOP_DUMP_PC");
        return e != nullptr && *e != '\0';
    }();
    bool dump_at_pc_env_ = [] {
        const char *e = std::getenv("XLT_DUMP_AT_PC");
        return e != nullptr && *e != '\0';
    }();
    bool lse_softtlb_en_ = [] {
        const char *e = std::getenv("XLT_LSE_SOFTTLB");
        return e == nullptr || *e == '\0' || std::strcmp(e, "0") != 0;
    }();
    bool sysreg_trace_en_ = std::getenv("XLT_SYSREG_TRACE_PC_START") != nullptr ||
                            std::getenv("XLT_SYSREG_TRACE_PC_END") != nullptr;
    bool insn_trace_en_ = [] {
        const char *a = std::getenv("XLT_INSN_TRACE_LINK");
        const char *b = std::getenv("XLT_INSN_TRACE_RELVBAR");
        const char *c = std::getenv("XLT_INSN_TRACE_PC_OFF");
        return (a != nullptr && a[0] != '\0') || (b != nullptr && b[0] != '\0') ||
               (c != nullptr && c[0] != '\0');
    }();
    bool disp_ring_en_ = [] {
        const char *e = std::getenv("XLT_DISP_RING");
        return e != nullptr && *e != '\0' && std::strcmp(e, "0") != 0;
    }();
    ForceRet fr_cfg_ = force_ret_cfg();
    RegsTrace regs_trace_cfg_ = regs_trace_cfg();
    StoreTrace store_trace_cfg_ = store_trace_cfg();
    DumpVaCfg dump_va_state_ = dump_va_cfg();

    /* M1.27: period-2 panic-loop detection for the per-vCPU LAST-PCS ring. */
    uint64_t last_pcs_hist[2] = {0, 0};
    uint64_t last_pcs_dumped = 0;
    /* M1.29: XLT_STORE_TRACE line counter (per engine). */
    uint64_t store_trace_count_ = 0;
    unsigned last_pcs_n = 0;

    /* t121 (XLT_LSE_CAS_LOG): shadow of the page-table slots an SPTM CAS just wrote. An
     * SPTM "casl wrote=1" can still be undone by a later plain store before the faulting
     * EL1 walk re-reads the slot; these entries let that writer (or a stale read) show up
     * with its PC in the log. Diagnostics only: the shadow never changes guest state. */
    struct CasShadowEntry {
        uint64_t pa;
        uint64_t val;
        uint64_t cas_pc;
        uint64_t cas_addr;
    };
    CasShadowEntry cas_shadow[16] = {};
    unsigned cas_shadow_n = 0;
    /* JIT slow-path store PC hint (see cas_shadow_on_write); valid only inside mmu_slow_write. */
    uint64_t store_pc_hint = 0;
    struct StorePcHintScope {
        uint64_t *slot;
        uint64_t saved;
        StorePcHintScope(uint64_t *s, uint64_t v) : slot(s), saved(*s) { *slot = v; }
        ~StorePcHintScope() { *slot = saved; }
    };
    static bool cas_shadow_on()
    {
        static const bool on = [] {
            const char *e = std::getenv("XLT_LSE_CAS_LOG");
            return e != nullptr && e[0] != '\0';
        }();
        return on;
    }
    void cas_shadow_note(uint64_t pa, uint64_t val, uint64_t cas_pc, uint64_t cas_addr)
    {
        if (!cas_shadow_on())
            return;
        for (unsigned i = 0; i < cas_shadow_n; i++) {
            if (cas_shadow[i].pa == pa) {
                cas_shadow[i].val = val;
                cas_shadow[i].cas_pc = cas_pc;
                cas_shadow[i].cas_addr = cas_addr;
                return;
            }
        }
        if (cas_shadow_n < 16) {
            cas_shadow[cas_shadow_n++] = {pa, val, cas_pc, cas_addr};
        } else {
            std::memmove(&cas_shadow[0], &cas_shadow[1], sizeof(cas_shadow[0]) * 15);
            cas_shadow[15] = {pa, val, cas_pc, cas_addr};
        }
    }
    void cas_shadow_on_write(uint64_t pa, unsigned size, uint64_t value)
    {
        if (!cas_shadow_on())
            return;
        for (unsigned i = 0; i < cas_shadow_n; i++) {
            CasShadowEntry &e = cas_shadow[i];
            if (pa != e.pa)
                continue;
            if (value == e.val)
                return;
            /* cur_pc is only refreshed by the interpreter; a JIT slow-path store passes its
             * own instruction PC through mmu_slow_write(), so prefer the store_pc_hint. */
            const uint64_t wpc = store_pc_hint != 0 ? store_pc_hint : cur_pc;
            std::fprintf(stderr,
                         "xlt: LCAS-COL pa=%llx size=%u value=%llx cas_new=%llx cas_pc=%llx "
                         "cas_addr=%llx writer_pc=%llx el=%u g=%u\n",
                         (unsigned long long)pa, size, (unsigned long long)value,
                         (unsigned long long)e.val, (unsigned long long)e.cas_pc,
                         (unsigned long long)e.cas_addr, (unsigned long long)wpc, current_el(),
                         current_guarded() ? 1u : 0u);
            e.val = value;
            e.cas_pc = cur_pc;
            e.cas_addr = 0;
            return;
        }
    }
    void cas_shadow_on_read(uint64_t pa, unsigned size, const uint8_t *bytes) const
    {
        if (!cas_shadow_on() || size != 8)
            return;
        for (unsigned i = 0; i < cas_shadow_n; i++) {
            const CasShadowEntry &e = cas_shadow[i];
            if (pa != e.pa)
                continue;
            uint64_t v = 0;
            for (unsigned b = 0; b < 8; b++)
                v |= static_cast<uint64_t>(bytes[b]) << (8 * b);
            if (v != e.val)
                std::fprintf(stderr,
                             "xlt: LCAS-RD pa=%llx read=%llx cas_new=%llx cas_pc=%llx "
                             "read_pc=%llx el=%u g=%u\n",
                             (unsigned long long)pa, (unsigned long long)v,
                             (unsigned long long)e.val, (unsigned long long)e.cas_pc,
                             (unsigned long long)cur_pc, current_el(),
                             current_guarded() ? 1u : 0u);
            return;
        }
    }

    /* System registers. */
    uint64_t sctlr = 0x30c50838ULL;
    uint64_t ttbr0 = 0;
    uint64_t ttbr1 = 0;
    uint64_t tcr = 0;
    uint64_t mair = 0;
    uint64_t vbar = 0;
    uint64_t esr = 0;
    uint64_t far = 0;
    uint64_t elr = 0;
    /* ELR_EL1 write provenance (diagnostics only): an ERET to 0 parks the guest vector
     * before the path that cleared ELR is visible, so record who wrote it last. */
    uint64_t elr_src_pc = 0;
    uint64_t elr_src_val = 0;
    const char *elr_src_why = "init";
    bool eret_from_jit = false;
    /* Recent-exception and recent-block rings (diagnostics only): an ERET to a bogus ELR
     * needs the sequence that produced it, not just the last writer. */
    struct ExcRec {
        uint32_t ec;
        uint64_t elr;
        uint64_t spsr;
        uint64_t trap_pc;
        uint8_t from_el;
    };
    ExcRec exc_ring[8] = {};
    unsigned exc_pos = 0;
    struct DispRec {
        uint64_t pc;
        uint64_t next;
        uint64_t elr;
        uint64_t spsr;
        uint64_t gen;
        uint8_t reason;
    };
    DispRec disp_ring[64] = {};
    unsigned disp_pos = 0;
    uint64_t spsr = 0;
    uint64_t sp_el0 = 0;
    uint64_t sp_el1 = 0;
    uint64_t tpidr_el0 = 0;
    uint64_t tpidrro_el0 = 0;
    uint64_t mdscr = 0;
    uint64_t cpacr_el1 = 0;
    uint64_t tpidr_el1 = 0;
    uint64_t fpcr = 0;
    uint64_t fpsr = 0;
    uint64_t contextidr_el1 = 0;
    uint64_t par_el1 = 0;
    /* M1.28: FEAT_RNG.  The kernel's ccrng reads RNDR/RNDRRS for its entropy; a splitmix64
     * stream keeps the read non-zero and success-flagged (the guest checks NZCV).  Seeded from
     * the host clock so successive boots differ (a fixed seed is kept for the tests). */
    mutable uint64_t rng_state_ = 0x9e3779b97f4a7c15ull;
    /* M1.28: the kernel-entry pc (the KASLR slide moves the whole image, the offset from this
     * anchor does not).  Used by the *_OFF trace knobs and by the link->VA mapping.
     *
     * The anchor must not drift: the previous version set it from whichever pc first matched
     * the XNU entry pattern, so a run that entered the kernel through a different path could
     * anchor at a different pc and every link/offset window then mapped to a different VA.
     * Prefer the host-provided entry (HostOps::kernel_entry_pc, i.e. the image's LC_UNIXTHREAD
     * pc) and fall back to the pattern only when the host has none; either way it is set once. */
    uint64_t kernel_anchor_ = 0;
    void set_kernel_anchor(uint64_t pc)
    {
        if (kernel_anchor_ != 0)
            return;
        kernel_anchor_ = pc;
        /* A dump channel expressed in link space needs the anchor at *compile* time: blocks
         * compiled before the anchor was known were not split at the dump pc, so recompile
         * them now (the split makes the pc a block boundary the dispatcher can see). */
        if (owner != nullptr && dump_channel_active())
            owner->bump_code_epoch();
        announce_dump_resolution("anchor");
        if (std::getenv("XLT_TRACE_ANCHOR") != nullptr)
            std::fprintf(stderr, "xlt: TRACE-ANCHOR pc=%llx (host=%d)\n",
                         (unsigned long long)kernel_anchor_,
                         host != nullptr && host->kernel_entry_pc != 0 ? 1 : 0);
        else if (std::getenv("XLT_INSN_TRACE_PC_OFF") != nullptr ||
                 std::getenv("XLT_LAST_PCS_AFTER_OFF") != nullptr)
            std::fprintf(stderr, "xlt: KERNEL-ANCHOR pc=%llx\n",
                         (unsigned long long)kernel_anchor_);
    }
    /* M1.27: XLT_CALL_TRACE=<link_lo>:<link_hi> — debug-only call trace.  Every bl/blr/blraa
     * inside the window arms a per-vCPU pending record; when execution reaches the return
     * address (call site + 4) one line is printed with the result:
     *   XLTC pc=0x<call site> ret=0x<return point> x0=0x<x0> w0=0x<w0>
     * The window takes the same link-space form as XLT_INSN_TRACE_LINK (a full vm address is
     * also accepted).  Default off, no semantic change. */
    bool call_trace_on_ = false;
    uint64_t call_trace_lo_ = 0;
    uint64_t call_trace_hi_ = 0;
    /* Pending traced calls, innermost last.  One slot is not enough: a traced bl that calls
     * another traced function must print the inner return first and still remember the outer
     * one afterwards (real kernel code nests).  Tracing is diagnostic, so overflow drops the
     * oldest pending entry instead of growing without bound. */
    struct PendingCall {
        uint64_t site = 0;
        uint64_t tgt = 0;
        uint64_t ret = 0;
    };
    static constexpr unsigned kPendingCallSlots = 16;
    PendingCall pending_calls_[kPendingCallSlots];
    unsigned pending_call_count_ = 0;
    bool in_call_trace_window(uint64_t pc) const
    {
        if (!call_trace_on_ || call_trace_hi_ <= call_trace_lo_)
            return false;
        /* Exactly the XLT_FORCE_RET_PC conversion (force_ret_va), so a window that hits the
         * driver there hits the same code here: a runtime VA (>= 0xffff000000000000) is used
         * as-is, anything else is resolved against the kernel anchor. */
        if (call_trace_lo_ >= 0xffff000000000000ull || call_trace_hi_ >= 0xffff000000000000ull)
            return pc >= call_trace_lo_ && pc < call_trace_hi_;
        if (kernel_anchor_ == 0)
            return false;
        return pc >= force_ret_va(call_trace_lo_, kernel_anchor_) &&
               pc < force_ret_va(call_trace_hi_, kernel_anchor_);
    }
    void call_trace_arm(uint64_t cur_pc, uint64_t target)
    {
        if (!in_call_trace_window(cur_pc))
            return;
        if (pending_call_count_ == kPendingCallSlots) {
            std::memmove(pending_calls_, pending_calls_ + 1,
                         sizeof(PendingCall) * (kPendingCallSlots - 1));
            --pending_call_count_;
        }
        PendingCall &p = pending_calls_[pending_call_count_++];
        p.site = cur_pc;
        p.tgt = target;
        p.ret = cur_pc + 4;
        if (call_trace_dbg_)
            std::fprintf(stderr, "XLTC-ARM pc=0x%llx depth=%u\n", (unsigned long long)cur_pc,
                         pending_call_count_);
    }
    void call_trace_check(uint64_t pc)
    {
        if (call_trace_dbg_)
            std::fprintf(stderr, "XLTC-CHK pc=0x%llx pending=%u\n", (unsigned long long)pc,
                         pending_call_count_);
        /* Pop every pending call whose return point this is (nested returns can coincide).
         * The block is entered at the return address before its first instruction runs, so
         * x0 still holds the callee's result. */
        while (pending_call_count_ > 0 &&
               pending_calls_[pending_call_count_ - 1].ret == pc) {
            const PendingCall p = pending_calls_[--pending_call_count_];
            if (regs == nullptr)
                continue;
            const uint32_t w0 = (uint32_t)regs->x[0];
            std::fprintf(stderr,
                         "XLTC pc=0x%llx tgt=0x%llx ret=0x%llx x0=0x%llx w0=0x%08x%s\n",
                         (unsigned long long)p.site, (unsigned long long)p.tgt,
                         (unsigned long long)p.ret, (unsigned long long)regs->x[0], w0,
                         ((int32_t)w0 < 0) ? " FAIL" : "");
        }
    }
    /* M1.29: XLT_STORE_TRACE — one XS line per guest store in the window. */
    void store_trace(uint64_t pc, uint64_t addr, unsigned size, uint64_t value)
    {
        const StoreTrace &c = store_trace_cfg_;
        if (!c.on || store_trace_count_ >= c.limit ||
            !in_store_trace_window(c, addr, kernel_anchor_))
            return;
        ++store_trace_count_;
        print_store_trace(pc, addr, size, value);
    }
    uint64_t rndr_next() const
    {
        uint64_t z = (rng_state_ += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    /* PSTATE subset: M[3:0] (EL/handler), DAIF[9:6], IL[20]. NZCV stays in CpuRegs. */
    uint32_t pstate = 0x3c5;
    static constexpr uint32_t kPstateMask = 0x005013cf; /* PAN (22), IL, SSBS (12), DAIF, mode */
    /* SPSR keeps the flags in bits 31:28 (NZCV stays in CpuRegs.nzcv). */
    static constexpr uint32_t kSpsrMask = kPstateMask | 0xf0000000u;
    static constexpr uint32_t kPstatePan = 1u << 22;
    static constexpr uint32_t kPstateSsbs = 1u << 12;
    static constexpr uint32_t kPstateDit = 1u << 24;
    bool last_fault_write = false;
    uint32_t last_fault_fsc = 0;

    /* Direct-mapped last-N TLB: 4 sets x 128 entries via a 512-entry table. */
    struct TlbEntry {
        uint64_t va_page = 0;
        uint64_t pa_page = 0;
        /* Granule shift this entry was filled for. Kept per entry so a TCR granule change
         * can never alias a 4 KiB page slot onto a 16 KiB page slot (the epoch flush also
         * covers it, but the tag comparison makes the invariant local). */
        uint8_t page_shift = kGranule4KShift;
        bool af = false;
        bool ap_readonly = false;
        bool ap_user = false;
        bool uxn = false;
        bool pxn = false;
        uint32_t generation = 0;
        uint16_t asid = 0;
        bool valid = false;
    };
    TlbEntry tlb[512];
    /* Last-hit caches for the host RAM/MMIO window tables.  A vCPU engine executes on one
     * thread at a time and the host tables are immutable for the engine's lifetime, so a
     * plain cached index is safe; every hit is re-validated against the region's range. */
    mutable const void *ram_cache_tbl = nullptr;
    mutable unsigned ram_cache_count = 0;
    mutable int ram_cache_idx = -1;
    mutable const void *mmio_cache_tbl = nullptr;
    mutable unsigned mmio_cache_count = 0;
    mutable int mmio_cache_idx = -1;
    uint32_t generation = 1;
    JitTlbState *soft_tlb = nullptr;
    std::unique_ptr<JitTlbState> owned_soft_tlb;
    uint64_t ptw_walk_count = 0;
    uint64_t fault_diag_count = 0;

    /* Minimal single-CPU GICv3 model for the P2.3 oracle. QEMU's GICv3 CPU
     * interface is tied to a real ARMCPU's sysreg environment, which the xlt
     * execution engine does not have; the distributor/redistributor register
     * semantics needed by the fixture are therefore modelled here. */
    static constexpr unsigned kGicIntids = 256; /* GICD_TYPER ITLinesNumber=7 */
    static constexpr unsigned kGicWords = kGicIntids / 32;
    /* QEMU GICv3 no-security reset: DS|ARE (0x50).  ArmGicV3Dxe checks DS
     * before reconfiguring the interrupt groups to non-secure Group 1. */
    uint32_t gicd_ctlr = 0x50;
    bool gic_active = false;
    uint32_t gicd_igroupr[kGicWords] = {};
    uint32_t gicd_ienabler[kGicWords] = {};
    mutable uint32_t gicd_ispendr[kGicWords] = {};
    mutable uint32_t gicd_iactiver[kGicWords] = {};
    uint32_t gicd_icfgr[16] = {};
    uint64_t gicd_irouter[kGicIntids] = {};
    uint32_t gicr_ctlr = 0x2; /* GICR_CTLR reset: EnableLPIs */
    uint32_t gicr_waker = 0x6;
    uint32_t gicr_igroupr0 = 0; /* QEMU GICv3 no-security reset: groups clear */
    uint32_t gicr_ienabler0 = 0;
    mutable uint32_t gicr_ispendr0 = 0;
    mutable uint32_t gicr_iactiver0 = 0;
    uint8_t gic_priority[kGicIntids] = {};
    uint32_t icc_sre = 0x7;
    uint32_t icc_pmr = 0;
    uint32_t icc_bpr1 = 7;
    uint32_t icc_ctlr = 0x8c00;
    uint32_t icc_igrpen1 = 0;
    mutable uint32_t icc_rpr = 0xff;
    mutable uint32_t active_priority[kGicIntids] = {};
    mutable bool active[kGicIntids] = {};
    uint8_t gic_line[kGicIntids] = {};
    mutable uint8_t gic_line_armed[kGicIntids] = {};
    mutable uint32_t gic_line_pending_words[kGicWords] = {};
    mutable bool timer_active = false;
    bool wait_yield = false;

    Impl()
    {
        g_dump_impl_void = this;
        g_dump_cb = stop_dump_thunk;
        /* GICD_IGROUPR0 (SGI/PPI) is RAZ/WI under ARE; the group state for
         * PPIs lives in GICR_IGROUPR0.  SPIs default to Group 1. */
        gicd_igroupr[0] = 0;
        for (unsigned i = 1; i < kGicWords; i++)
            gicd_igroupr[i] = 0xffffffffu;
        /* SPRR status (S3_6_C15_C1_6) powers up with the machine's el1_perm_reset value;
         * the guarded world polls it and spins forever on a zero. */
        gxf_regs[6 /* kVregSprrStatus */] = 0x2020a52a302abaf5ull;
    }

    bool gic_pending(unsigned id) const
    {
        if (id >= kGicIntids || active[id])
            return false;
        const bool latch = id < 32 ? (gicr_ispendr0 & (1u << id)) != 0
                                   : (gicd_ispendr[id / 32] & (1u << (id % 32))) != 0;
        return latch || (gic_line[id] != 0 && gic_line_armed[id] != 0);
    }

    void gic_set_line(unsigned id, bool level)
    {
        if (id < kGicIntids) {
            if (level && gic_line[id] == 0)
                gic_line_armed[id] = 1;
            gic_line[id] = level ? 1 : 0;
            const unsigned w = id / 32;
            const uint32_t bit = 1u << (id % 32);
            if (gic_line[id] != 0 && gic_line_armed[id] != 0)
                gic_line_pending_words[w] |= bit;
            else
                gic_line_pending_words[w] &= ~bit;
        }
    }

    uint32_t gic_pending_word(unsigned word) const
    {
        const uint32_t latch = word == 0 ? gicr_ispendr0 : gicd_ispendr[word];
        return latch | gic_line_pending_words[word];
    }

    bool gic_enabled(unsigned id) const
    {
        if (id < 32)
            return (gicr_ienabler0 & (1u << id)) != 0;
        const unsigned w = id / 32;
        return (gicd_ienabler[w] & (1u << (id % 32))) != 0;
    }

    bool gic_group1(unsigned id) const
    {
        if (id < 32)
            return (gicr_igroupr0 & (1u << id)) != 0;
        const unsigned w = id / 32;
        return (gicd_igroupr[w] & (1u << (id % 32))) != 0;
    }

    void gic_set_active(unsigned id, bool value) const
    {
        if (id < 32) {
            if (value)
                gicr_iactiver0 |= 1u << id;
            else
                gicr_iactiver0 &= ~(1u << id);
            return;
        }
        const unsigned w = id / 32;
        const uint32_t bit = 1u << (id % 32);
        if (value)
            gicd_iactiver[w] |= bit;
        else
            gicd_iactiver[w] &= ~bit;
    }

    void gic_clear_pending(unsigned id) const
    {
        if (id < 32) {
            gicr_ispendr0 &= ~(1u << id);
            return;
        }
        const unsigned w = id / 32;
        gicd_ispendr[w] &= ~(1u << (id % 32));
    }

    void gic_set_pending(unsigned id, bool value) const
    {
        if (id < 32) {
            if (value)
                gicr_ispendr0 |= 1u << id;
            else
                gicr_ispendr0 &= ~(1u << id);
            return;
        }
        const unsigned w = id / 32;
        const uint32_t bit = 1u << (id % 32);
        if (value)
            gicd_ispendr[w] |= bit;
        else
            gicd_ispendr[w] &= ~bit;
    }

    /* M1.5a: one generic-timer timebase for every path. An accel host publishes its own
     * frequency and counter through HostOps (QEMU: gt_cntfrq_hz = 24 MHz), so CNTFRQ_EL0, the
     * CNTPCT/CNTVCT model and every timer deadline agree with the host's clock. Standalone
     * hosts leave the callbacks null and keep the 62.5 MHz CLOCK_MONOTONIC/16 model. */
    static constexpr uint64_t kStandaloneTimerHz = 62500000;
    mutable uint64_t host_tick_base = 0;
    mutable bool host_tick_base_set = false;
    /* M1.5a: per-engine halt. Never a process-wide flag: the AP and SEP engines share one
     * QEMU process and a kick (SIGUSR1) must not stop either of them. */
    std::atomic<int> halt_flag{0};
    uint32_t cntp_ctl = 0;
    uint64_t cntp_cval = 0;
    uint32_t cntv_ctl = 0;
    uint64_t cntv_cval = 0;
    mutable bool hw_timer_cache_valid = false;
    mutable uint64_t hw_timer_cache_ctl = 0;
    mutable uint64_t hw_timer_cache_cval = 0;
    mutable uint64_t hwmmu_excl_va = 0;
    mutable uint64_t hwmmu_excl_pa = 0;
    mutable uint64_t hwmmu_excl_val = 0;
    mutable uint32_t hwmmu_excl_size = 0;
    /* CNTVOFF_EL2: architectural offset applied to the virtual counter (CNTVCT = CNTPCT -
     * CNTVOFF). Zero by default, so the standalone/16K/P1 paths stay bit-identical. */
    uint64_t cntv_off = 0;
    uint64_t cntkctl = 0;

    bool has_exception = false;
    bool in_exception = false;
    /* Deliveries seen while in_exception is still set; see take_exception(). */
    unsigned nested_exceptions = 0;
    bool force_active = false;
    int watch_reg = -1;
    bool jit_mmu = false;
    bool force_flat = false;
    bool legacy_mmu_jit = false;
    uint32_t irq_seq = 0;
    uint64_t cur_pc = 0;
    /* M1.32cg (t171): true while a LSE helper runs on behalf of JIT-generated code (set by
     * P2Engine::lse_atomic_*), so faults are recorded as pending synchronous faults instead
     * of being delivered mid-block.  The interpreter calls the Impl methods directly. */
    bool lse_jit_caller = false;
    /* Last block PC noted by the JIT dispatcher. The interpreter updates cur_pc per
     * instruction; compiled blocks call into the sysreg helpers with no PC argument, so the
     * trace reports the block PC instead (stage-1 bring-up diffing only needs the address). */
    uint64_t block_pc_hint = 0;
    std::atomic<uint64_t> epoch{0};
    std::atomic<uint64_t> chain_ep{0};
    unsigned exc_prints = 0;
    std::unordered_set<uint64_t> undef_diag_seen;
    bool undef_diag_suppressed = false;
    std::unordered_set<uint64_t> bad_fault_seen;
    bool bad_fault_suppressed = false;
    /* XLT_DUMP_AT_PC=<pc> XLT_DUMP_VA=<va>[,<va>...] XLT_DUMP_LEN=<n>: when execution
     * reaches <pc> (a kernelcache link address or a full vm address), dump the first <n>
     * (default 16) bytes of each <va> to stderr as `XLTD vcpu=.. pc=.. va=.. bytes=..`.
     * Debug-only, default off. */
    uint64_t dump_at_pc_ = 0;
    struct DumpVa {
        bool indirect = false; /* [xN]+off / [sp+off] */
        int reg = -1;
        long long off = 0;
        uint64_t va = 0;
    };
    std::vector<DumpVa> dump_vas_;
    std::vector<int> dump_regs_; /* 0..30 = xN, 31 = sp, 32 = pc */
    std::vector<long> dump_reg_offsets_; /* reg+offset expressions */
    /* XLT_DUMP_PTR=<reg>[,<reg>...]: at the dump pc, dump the memory each register points
     * at (dump_len_ bytes, same `XLTD` line with reg=xN->).  Used to read a memcmp's two
     * buffers without knowing their addresses. */
    std::vector<int> dump_ptr_regs_; /* 0..30 = xN, 31 = sp */
    unsigned dump_len_ = 16;
    bool dump_parsed_ = false;

    /* XLT_INSN_TRACE_PC: instruction-level fetch report (see step_one). */
    unsigned insn_trace_hits = 0;
    /* XLT_EXC_TRACE=1: log every exception delivery (vector, SP bank, ELR). */
    bool exc_trace_enabled() {
        static const bool on = [] {
            const char *e = std::getenv("XLT_EXC_TRACE");
            return e != nullptr && e[0] != '\0' && e[0] != '0';
        }();
        return on;
    }
    /* XLT_BRANCH_TRACE=1: log every interpreted conditional branch. */
    bool branch_trace_enabled() {
        static const bool on = [] {
            const char *e = std::getenv("XLT_BRANCH_TRACE");
            return e != nullptr && e[0] != '\0' && e[0] != '0';
        }();
        return on;
    }
    /* XLT_SVC_TRACE: record the next EL0->EL1 SVC for syscall 294/536 so the
     * return (ERET) can be checked against the kernel's x0/C contract. */
    bool svc_trace = false;
    bool svc_trace_pending = false;
    uint64_t svc_trace_no = 0;
    uint64_t svc_trace_x0_in = 0;
    uint64_t svc_trace_ttbr0 = 0;
    unsigned in_exc_kind = 0; /* 1 = IRQ handler, 2 = synchronous handler */
    /* M1.2 external GIC: when the host owns the interrupt controller the engine never
     * inspects or mutates internal GIC/timer state; it only latches the two CPU lines and
     * takes them at a block boundary (poll_irq) subject to PSTATE.DAIF. */
    /* Written by the host's IRQ path, possibly from another thread; read at every
     * block boundary by the engine thread. */
    std::atomic<bool> ext_irq_line{false};
    std::atomic<bool> ext_fiq_line{false};
    struct IrqRec { uint32_t intid; uint32_t el; uint64_t elr; uint64_t spsr; };
    IrqRec irq_ring[8] = {};
    unsigned irq_ring_pos = 0;
    mutable uint64_t bad_phys_events = 0;
    /* Shared in cooperative mode (one process-wide JIT cache); per-engine in isolated
     * multi-threaded mode so concurrent vCPU threads never race on unordered_set/vector
     * or steal each other's pending invalidations. */
    P2IcState local_ic;
    P2IcState &ic_state = g_isolated_engines ? local_ic : g_ic;
    uint64_t &code_epoch = ic_state.epoch;
    uint64_t &ic_verify_gen = ic_state.verify_gen;

    /* P3.3 compiled-page presence index for selective per-page IC IVAU invalidation.
     * Avoids flushing the entire keyed code cache and ORC JIT modules when firmware
     * (e.g. EDK2 InvalidateInstructionCacheRange) runs IC IVAU over freshly loaded
     * buffers or single reused pool pages. */
    static constexpr uint64_t kNoInvalidPage = ~0ULL;
    uint64_t (&compiled_va_bloom)[kCompiledBloomWords] = ic_state.va_bloom;
    uint64_t (&compiled_pa_bloom)[kCompiledBloomWords] = ic_state.pa_bloom;
    std::atomic<uint64_t> remote_va_bloom[kCompiledBloomWords] = {};
    std::atomic<uint64_t> remote_pa_bloom[kCompiledBloomWords] = {};
    /* Coarse 256 KiB-region (va >> 18) compiled-code bloom (4 KiB, 32768 bits) so large
     * data-only range TLBIs (kRangeBig) skip the 512 KiB chain-table scan across all peers. */
    static constexpr size_t kRegionBloomWords = 512u;
    static constexpr uint64_t kRegionBloomMask = (kRegionBloomWords * 64ULL) - 1ULL;
    std::atomic<uint64_t> remote_region_bloom[kRegionBloomWords] = {};
    std::unordered_set<uint64_t> &compiled_va_pages = ic_state.va_pages;
    std::unordered_set<uint64_t> &compiled_pa_pages = ic_state.pa_pages;
    std::vector<std::pair<uint64_t, uint64_t>> &pending_invalid_pages = ic_state.pending;
    std::vector<std::pair<uint64_t, uint64_t>> pending_chain_inval_ranges;
    /* Content hash of each compiled code page (keyed by PA page).  IC IVAU on a
     * page whose bytes did not change since compilation must not retire its
     * translated blocks (guest often invalidates I-cache conservatively). */
    std::unordered_map<uint64_t, uint64_t> compiled_pa_hash;

    /* Per-ASID last-seen TTBR0 page-table root cache so switching TTBR0 between distinct
     * user ASIDs preserves hot ASID-tagged SoftTLB/P2-TLB entries without scanning 12K slots,
     * while reusing an ASID with a new BADDR without TLBI ASIDE1 still safely drops that ASID. */
    struct AsidBaseSlot {
        uint64_t base = 0;
        uint16_t asid = 0;
        bool valid = false;
    };
    static constexpr size_t kAsidBaseSize = 1024u;
    static constexpr uint64_t kAsidBaseMask = kAsidBaseSize - 1u;
    AsidBaseSlot ttbr0_asid_base[kAsidBaseSize] = {};

    void clear_ttbr0_asid_base()
    {
        std::memset(ttbr0_asid_base, 0, sizeof(ttbr0_asid_base));
    }

    void drop_ttbr0_asid_base(uint64_t asid)
    {
        AsidBaseSlot &slot = ttbr0_asid_base[asid & kAsidBaseMask];
        if (slot.valid && slot.asid == static_cast<uint16_t>(asid))
            slot.valid = false;
    }

    void bump_chain_epoch()
    {
        P2DBG(bump_chain_epoch);
        epoch.fetch_add(1, std::memory_order_release);
        chain_ep.fetch_add(1, std::memory_order_release);
    }

    /* Selective code-page TLBI: retire only the chain-table slots and patched direct
     * edges whose target VA lies in [base, end) instead of invalidating every chain
     * entry through bump_chain_epoch().  The table is a fixed 16K-entry scan, so the
     * cost is independent of the range size. */
    void invalidate_chain_va_range(uint64_t base, uint64_t end)
    {
        if (chain_state == nullptr || end <= base)
            return;
        /* A translated region may span a page boundary; its chain slot / direct
         * edge is keyed by the region's start VA, so a code write to the second
         * page must also retire regions starting in the preceding page. */
        const uint64_t lo = base > 4096ULL ? base - 4096ULL : 0ULL;
        P2DBG(chain_va_inval);
        if (host_chain_bloom_active) {
            const uint64_t p0 = lo >> 12;
            const uint64_t p1 = (end - 1ULL) >> 12;
            if (p1 - p0 <= 2ULL) {
                bool any = false;
                for (uint64_t p = p0; p <= p1; ++p) {
                    const uint64_t b = p & 8191ULL;
                    if (host_chain_page_bloom[b >> 6] & (1ULL << (b & 63ULL))) {
                        any = true;
                        break;
                    }
                }
                if (!any) {
                    if (chain_state->direct_edges != nullptr)
                        chain_state->direct_edges->invalidate_range(lo, end);
                    return;
                }
            }
        }
        /* Small range (<= 2 pages = <= 2048 4-byte PCs): probe only the exact 2-way buckets
         * instead of scanning all 16,384 entries (512 KiB). */
        if (end > lo && (end - lo) <= 8192ULL) {
            for (uint64_t va = lo & ~3ULL; va < end; va += 4ULL) {
                const uint32_t b = static_cast<uint32_t>(((va >> 2) ^ (va >> 16)) & kChainBucketMask);
                for (uint32_t w = 0; w < 2u; ++w) {
                    JitChainEntry &e = chain_state->slots[b * 2u + w];
                    const uint64_t key = __atomic_load_n(&e.key_va, __ATOMIC_ACQUIRE);
                    if (key == va && __atomic_load_n(&e.key_epoch, __ATOMIC_RELAXED) != 0ULL)
                        __atomic_store_n(&e.key_epoch, 0ULL, __ATOMIC_RELEASE);
                }
            }
        } else {
            for (uint32_t i = 0; i < kChainEntries; ++i) {
                JitChainEntry &e = chain_state->slots[i];
                const uint64_t key = __atomic_load_n(&e.key_va, __ATOMIC_ACQUIRE);
                if (key != kChainInvalidVa && key >= lo && key < end &&
                    __atomic_load_n(&e.key_epoch, __ATOMIC_RELAXED) != 0ULL)
                    __atomic_store_n(&e.key_epoch, 0ULL, __ATOMIC_RELEASE);
            }
        }
        if (chain_state->direct_edges != nullptr)
            chain_state->direct_edges->invalidate_range(lo, end);
    }

    /* Queue code-page invalidations so the dispatcher can selectively retire only the
     * affected host/KVM chain entries on the next dispatch instead of bumping the global
     * chain epoch (which would evict every hot kernel block). */
    void note_code_inval_page(uint64_t va_page)
    {
        va_page &= ~0xfffULL;
        if (va_page == 0)
            return;
        pending_invalid_pages.push_back({va_page, kNoInvalidPage});
    }

    void note_code_inval_range(uint64_t base, uint64_t end)
    {
        if (end <= base)
            return;
        const uint64_t pages = (end - base + 0xfffULL) >> 12;
        if (pages > 256ULL) {
            /* Huge ranges: queue a single range so the dispatcher clears only the
             * matching KVM chain/L1 entries instead of flushing every hot block. */
            pending_chain_inval_ranges.push_back({base & ~0xfffULL, end});
            return;
        }
        for (uint64_t va = base & ~0xfffULL; va < end; va += 0xfffULL + 1ULL)
            note_code_inval_page(va);
    }

    /* Per-ASID and per-half address-space generations folded into the JIT chain epoch
     * tags by the dispatcher.  TTBR0 context switches, TLBI ASIDE1 and TTBR base changes
     * only advance the affected generation, so chain entries of untouched spaces (notably
     * the TTBR1 kernel space) stay valid instead of forcing a global chain flush. */
    std::unique_ptr<uint16_t[]> asid_space_gen{new uint16_t[65536]()};
    uint32_t space_low_gen = 1;
    uint32_t space_high_gen = 1;
    uint64_t dbg_asid_bumps = 0;

    /* Per-ASID record of guest pages that have compiled code.  TLBI ASIDE1 only needs to
     * advance the ASID chain generation when a compiled code page's executable translation
     * actually changed; data-only shootdowns leave all code mappings intact. */
    struct CompiledAsidPage {
        uint64_t va_page = 0;
        uint64_t pa_page = 0;
        uint8_t mode = 0;
        uint32_t asid = 0;
    };
    std::unordered_map<uint32_t, std::vector<CompiledAsidPage>> compiled_asid_pages;
    /* VA -> compiled records for selective TLBI VA/range mapping validation.  A TLBI
     * only needs to retire compiled code when a recorded VA's translation changed. */
    std::map<uint64_t, std::vector<CompiledAsidPage>> compiled_va_index;
    uint64_t dbg_aside_keep = 0, dbg_aside_bump = 0, dbg_aside_other = 0, dbg_aside_mismatch = 0;

    uint64_t chain_space_token(uint64_t va, uint8_t mode = 3) const
    {
        const bool high = ((va >> 55) & 1ULL) != 0;
        const uint64_t asid = asid_for_va(va) & 0xffffULL;
        const uint64_t g = static_cast<uint64_t>(high ? space_high_gen : space_low_gen);
        /* Include the page-table base itself so switching between two TTBR0 bases
         * (same ASID) returns to the same token instead of minting a fresh epoch and
         * thrashing the chain cache.  Explicit TLB invalidations still bump the gens. */
        uint64_t base = (high ? ttbr1 : ttbr0) & 0x0000ffffffffffffULL;
        uint64_t x = base ^ (base >> 29);
        x *= 0x9E3779B97F4A7C15ULL;
        x ^= x >> 32;
        if (hwmmu_vcpu == nullptr || (mode == 3 && !high)) {
            /* EL0/user code chains are keyed by the per-ASID generation so a TLBI ASIDE1
             * retires only that address space (the gen bump is skipped when every compiled
             * code page of the ASID still translates to the same PA, see validate_asid_code_pages).
             * EL1/EL2 kernel chains stay hot across ASID switches and user ASIDE1
             * invalidations: their mappings live under the TTBR base, so the base/generation
             * terms (and code_gen flushes) are enough. */
            x ^= asid * 0xD6E8FEB86659FD93ULL;
            x ^= static_cast<uint64_t>(asid_space_gen[asid]) * 0x9E3779B97F4A7C15ULL;
        }
        x ^= (g << 40) ^ (static_cast<uint64_t>(high) << 63);
        x ^= x >> 31;
        x *= 0xBF58476D1CE4E5B9ULL;
        x ^= x >> 29;
        return x != 0 ? x : 1ULL;
    }

    void bump_half_space(bool high_half)
    {
        uint32_t &g = high_half ? space_high_gen : space_low_gen;
        if (++g == 0) {
            g = 1;
            bump_chain_epoch();
        }
    }

    bool validate_asid_code_pages(uint64_t asid)
    {
        if (hwmmu_vcpu == nullptr)
            return true;
        const uint32_t a = static_cast<uint32_t>(asid & 0xffffULL);
        static const bool aside_dbg = []() -> bool {
            const char *v = std::getenv("XLT_HWMMU_STATS");
            return v != nullptr && v[0] == '1';
        }();
        const auto dbg_log = [&]() {
            if (!aside_dbg)
                return;
            const uint64_t n = dbg_aside_keep + dbg_aside_bump;
            if (n <= 20u || (n % 1000u) == 0u)
                std::fprintf(stderr, "[dbg-aside1] n=%llu keep=%llu bump=%llu other=%llu mismatch=%llu asids=%zu\n",
                             (unsigned long long)n, (unsigned long long)dbg_aside_keep,
                             (unsigned long long)dbg_aside_bump, (unsigned long long)dbg_aside_other,
                             (unsigned long long)dbg_aside_mismatch, compiled_asid_pages.size());
        };
        auto it = compiled_asid_pages.find(a);
        if (it == compiled_asid_pages.end() || it->second.empty()) {
            dbg_aside_keep++;
            dbg_log();
            return true;
        }
        const bool match_low = (asid_for_va(0ULL) & 0xffffULL) == a;
        const bool match_high = (asid_for_va(~0ULL) & 0xffffULL) == a;
        if (!match_low && !match_high) {
            dbg_aside_other++;
            dbg_aside_bump++;
            dbg_log();
            for (const auto &rec : it->second)
                note_code_inval_page(rec.va_page);
            return false;
        }
        for (const auto &rec : it->second) {
            const bool high = ((rec.va_page >> 55) & 1ULL) != 0;
            if (high ? !match_high : !match_low) {
                dbg_aside_other++;
                dbg_aside_bump++;
                dbg_log();
                for (const auto &r : it->second)
                    note_code_inval_page(r.va_page);
                return false;
            }
            uint64_t xpa = 0;
            uint32_t fsc = 0;
            const int el0 = rec.mode == 3 ? 1 : 0;
            if (!translate(rec.va_page, false, true, &xpa, &fsc, el0, nullptr, false) ||
                (xpa & ~0xfffULL) != rec.pa_page) {
                dbg_aside_mismatch++;
                dbg_aside_bump++;
                dbg_log();
                for (const auto &r : it->second)
                    note_code_inval_page(r.va_page);
                return false;
            }
        }
        dbg_aside_keep++;
        dbg_log();
        return true;
    }

    bool validate_compiled_code_record(const CompiledAsidPage &rec)
    {
        if (hwmmu_vcpu == nullptr)
            return true;
        const uint64_t cur_asid = asid_for_va(rec.va_page) & 0xffffULL;
        if (static_cast<uint32_t>(cur_asid) != rec.asid)
            return false;
        uint64_t xpa = 0;
        uint32_t fsc = 0;
        const int el0 = rec.mode == 3 ? 1 : 0;
        if (!translate(rec.va_page, false, true, &xpa, &fsc, el0, nullptr, false))
            return false;
        return (xpa & ~0xfffULL) == (rec.pa_page & ~0xfffULL);
    }

    bool validate_va_code_pages(uint64_t va_base, unsigned page_shift, uint64_t asid, bool all_asids)
    {
        if (hwmmu_vcpu == nullptr)
            return true;
        const uint64_t end = va_base + (1ULL << page_shift);
        auto it = compiled_va_index.lower_bound(va_base);
        for (; it != compiled_va_index.end() && it->first < end; ++it) {
            for (const auto &rec : it->second) {
                if (!all_asids && rec.asid != static_cast<uint32_t>(asid & 0xffffULL))
                    continue;
                if (!validate_compiled_code_record(rec))
                    return false;
            }
        }
        return true;
    }

    bool validate_range_code_pages(uint64_t base, uint64_t end, uint64_t asid, bool all_asids)
    {
        if (hwmmu_vcpu == nullptr || end <= base)
            return true;
        auto it = compiled_va_index.lower_bound(base);
        for (; it != compiled_va_index.end() && it->first < end; ++it) {
            for (const auto &rec : it->second) {
                if (!all_asids && rec.asid != static_cast<uint32_t>(asid & 0xffffULL))
                    continue;
                if (!validate_compiled_code_record(rec))
                    return false;
            }
        }
        return true;
    }

    /* Collect only the compiled VA pages in [base,end) whose current translation no longer
     * matches the recorded PA.  Callers retire chain/L1 entries for just these pages instead
     * of every hot block in a large TLBI range (which caused a CM-exit storm after pmap
     * shootdowns). */
    void collect_changed_va_pages(uint64_t base, uint64_t end, uint64_t asid, bool all_asids,
                                  std::vector<uint64_t> &out)
    {
        out.clear();
        if (end <= base)
            return;
        if (hwmmu_vcpu == nullptr) {
            /* Non-hwmmu isolated SMP engines cannot cheaply validate the live PTE
             * translation from the owner thread; conservatively retire every compiled
             * page recorded in the affected window for the matching ASID. */
            auto it = compiled_va_index.lower_bound(base);
            for (; it != compiled_va_index.end() && it->first < end; ++it) {
                for (const auto &rec : it->second) {
                    if (!all_asids && rec.asid != static_cast<uint32_t>(asid & 0xffffULL))
                        continue;
                    out.push_back(it->first);
                    break;
                }
            }
            return;
        }
        auto it = compiled_va_index.lower_bound(base);
        for (; it != compiled_va_index.end() && it->first < end; ++it) {
            for (const auto &rec : it->second) {
                if (!all_asids && rec.asid != static_cast<uint32_t>(asid & 0xffffULL))
                    continue;
                if (!validate_compiled_code_record(rec)) {
                    out.push_back(it->first);
                    break;
                }
            }
        }
    }

    void bump_asid_space(uint64_t asid)
    {
        dbg_asid_bumps++;
        uint16_t &g = asid_space_gen[asid & 0xffffULL];
        if (++g == 0) {
            g = 1;
            bump_half_space(false);
            bump_half_space(true);
        }
    }

    void bump_all_space()
    {
        bump_half_space(false);
        bump_half_space(true);
    }

    /* Cross-vCPU lock-free coherence mailboxes for isolated multi-threaded engines
     * (TLBI *IS and IC IALLUIS/IC IVAU). */
    enum class RemoteTlbiKind : uint8_t { kFull = 0, kVa = 1, kAsid = 2, kRange = 3, kRangeBig = 4 };
    struct RemoteTlbiOp {
        RemoteTlbiKind kind = RemoteTlbiKind::kFull;
        bool all_asids = true;
        uint8_t page_shift = 12;
        uint64_t a = 0; /* va_base or range_descriptor */
        uint64_t b = 0; /* asid */
    };
    static constexpr unsigned kRemoteTlbiQueueCap = 1024u;
    JitChainState *chain_state = nullptr;
    bool host_chain_bloom_active = false;
    uint64_t host_chain_page_bloom[128] = {};
    std::mutex remote_tlbi_mu;
    RemoteTlbiOp remote_tlbi_q[kRemoteTlbiQueueCap] = {};
    unsigned remote_tlbi_count = 0;
    bool remote_tlbi_overflow = false;
    std::atomic<uint64_t> remote_tlbi_seq{0};
    uint64_t applied_tlbi_seq = 0;
    std::atomic<uint64_t> remote_ic_seq{0};
    uint64_t applied_ic_seq = 0;
    struct RemoteIcVaOp {
        uint64_t va_page = kNoInvalidPage;
        uint64_t pa_page = kNoInvalidPage;
    };
    static constexpr unsigned kRemoteIcVaQueueCap = 1024u;
    std::mutex remote_ic_va_mu;
    RemoteIcVaOp remote_ic_va_q[kRemoteIcVaQueueCap] = {};
    unsigned remote_ic_va_count = 0;
    bool remote_ic_va_overflow = false;
    std::atomic<uint64_t> remote_ic_va_seq{0};
    uint64_t applied_ic_va_seq = 0;
    std::atomic<bool> remote_bcast_pending{false};
    std::atomic<unsigned> cpu_index_atomic{0};

    /* Cooperative SMP state. */
    unsigned cpu_index = 0;
    unsigned cpu_count = 1;
    /* M1.32be: host-supplied MPIDR_EL1 affinity (mp-affinity).  Only valid when the
     * override flag is set; cpu_index stays the routing identity. */
    bool mpidr_affinity_override = false;
    uint64_t mpidr_affinity = 0;
    bool slice_mode = false;
    /* Per-vCPU architectural state (F3): the exclusive monitor and the event register belong to
     * the guest PE, not to the host thread that happens to run its slice. */
    ExclusiveMonitor excl;
    bool event_flag = false;
    uint64_t tlb_epoch_local = 0;
    uint64_t tlb_epoch_hi_local = 0;
    uint64_t tlb_epoch_el0_local = 0;
    uint64_t tlb_epoch_el0_hi_local = 0;
    struct SprrEpochSlot {
        uint64_t perm = 0;
        uint8_t flags = 0; /* bit0=sprr_enabled, bit1=guarded */
    };
    /* Low 4 bits of each SoftTLB epoch encode the active SPRR permission slot (0..14);
     * slot 15 (0xf) is reserved for remote atomic epoch bumps so fills between a remote
     * TLBI and the next publish_tlb_epoch() never alias any cached SPRR slot. */
    static constexpr unsigned kSprrSlotCap = 15;
    static constexpr uint64_t kSprrSlotRemote = 15ULL;
    static constexpr uint64_t kTlbBaseMask = 0xfffffffffULL; /* 36-bit base in bits [39:4] */
    SprrEpochSlot sprr_slots_el1[kSprrSlotCap] = {};
    unsigned sprr_slots_el1_count = 0;
    unsigned sprr_slot_el1 = 0;
    SprrEpochSlot sprr_slots_el0[kSprrSlotCap] = {};
    unsigned sprr_slots_el0_count = 0;
    unsigned sprr_slot_el0 = 0;
    bool wfi_stalled = false;
    bool wfe_stalled = false;
    /* Consecutive WFE yields across slices (M1.22 follow-up): the accel re-submits the SEP
     * slice immediately after a cooperative yield, and its `wfe; b .` poll loop starves the
     * AP.  Counting hunks (not per-run locals) lets the engine throttle it for real. */
    unsigned wfe_streak = 0;
    uint64_t wfe_streak_pc = 0;
    uint64_t wfi_pc = 0;
    uint64_t wfe_pc = 0;
    bool wait_is_wfe = false;
    bool off_requested = false;

    /* M1.5c Apple guarded world (apple-virt HVC ABI). gxf_regs mirrors the AppleVirtVReg
     * numbering from include/hw/arm/apple_virt_hvc.h; guarded is the world the vCPU is in and
     * gxf_saved keeps the unguarded EL1 state while a GENTER is active. pc_override tells
     * execute() that a hypercall moved the PC and the decode increment must not undo it. */
    uint64_t gxf_regs[32] = {};
    bool guarded = false;
    /* gxf_status_el[0] & 1: the vCPU is in GL0 (TXM) rather than the unguarded EL0 world.
     * TCG keeps this separate from gxf_status_el[1] because an ERET from GL1 to EL0 is what
     * enters GL0 (target/arm/tcg/helper-a64.c:743-749). */
    bool guarded_el0 = false;
    bool pc_override = false;

    bool current_guarded() const { return current_el() == 0 ? guarded_el0 : guarded; }
    uint8_t hypercall_seen[512] = {};
    struct GxfSaved {
        uint64_t sctlr = 0;
        uint64_t tcr = 0;
        uint64_t ttbr0 = 0;
        uint64_t ttbr1 = 0;
        uint64_t vbar = 0;
        uint64_t sp_el1 = 0;
        uint64_t tpidr_el1 = 0;
        uint64_t pstate = 0;
        uint64_t pmask = 0;
        /* Un-guarded exception bookkeeping across a GENTER/GEXIT round trip (M1.31e). */
        bool in_exception = false;
    } gxf_saved;
    /* Same bookkeeping for the in-band (TCG hint-space) GENTER/GEXIT pair. */
    bool gxf_inband_saved_in_exception = false;

    /* M1.5c PSCI 0.2/1.0 and Apple HVC dispatch (implemented after the class helpers). */
    bool psci_call(uint64_t function);
    bool apple_hvc(uint32_t imm);
    bool gxf_genter_inband(uint32_t tag);
    bool gxf_gexit_inband();
    void gxf_enter(unsigned syndrome);
    void gxf_exit();
    /* Guest-driven exception return from the guarded world (GXF_ERET / IRQ_LOWER /
     * LOWER_ENTRY). Returns false when the guest handed over an impossible target. */
    bool gxf_eret(uint32_t imm, bool require_el0);
    void report_hypercall(uint32_t imm, const char *what);

    static uint64_t bloom_h1(uint64_t page)
    {
        const uint64_t x = page >> 12;
        return (x ^ (x >> 18) ^ (x >> 36)) & kCompiledBloomMask;
    }

    static uint64_t bloom_h2(uint64_t page)
    {
        const uint64_t x = (page >> 12) * 0x9e3779b97f4a7c15ULL;
        return (x >> 46) & kCompiledBloomMask;
    }

    static uint64_t region_bloom_h1(uint64_t region)
    {
        const uint64_t x = region * 0xbf58476d1ce4e5b9ULL;
        return (x ^ (x >> 29)) & kRegionBloomMask;
    }

    static uint64_t region_bloom_h2(uint64_t region)
    {
        const uint64_t x = region * 0x94d049bb133111ebULL;
        return (x ^ (x >> 31)) & kRegionBloomMask;
    }

    bool remote_region_bloom_range_hit(uint64_t base, uint64_t end) const
    {
        if (end <= base)
            return false;
        if ((end - base) > (128ULL << 20))
            return true;
        const uint64_t lo = base > 4096ULL ? base - 4096ULL : 0ULL;
        const uint64_t r0 = lo >> 18;
        const uint64_t r1 = (end - 1ULL) >> 18;
        for (uint64_t r = r0; r <= r1; ++r) {
            const uint64_t h1 = region_bloom_h1(r);
            if ((remote_region_bloom[h1 >> 6].load(std::memory_order_acquire) &
                 (1ULL << (h1 & 63ULL))) == 0)
                continue;
            const uint64_t h2 = region_bloom_h2(r);
            if ((remote_region_bloom[h2 >> 6].load(std::memory_order_acquire) &
                 (1ULL << (h2 & 63ULL))) != 0)
                return true;
            if (r == ~0ULL)
                break;
        }
        return false;
    }

    static uint64_t hash_code_page(const uint8_t *code)
    {
        uint64_t h0 = 0x9e3779b97f4a7c15ULL;
        uint64_t h1 = 0xbf58476d1ce4e5b9ULL;
        uint64_t h2 = 0x94d049bb133111ebULL;
        uint64_t h3 = 0x2545f4914f6cdd1dULL;
        for (unsigned i = 0; i < 4096u; i += 32u) {
            uint64_t w0, w1, w2, w3;
            std::memcpy(&w0, code + i + 0, 8);
            std::memcpy(&w1, code + i + 8, 8);
            std::memcpy(&w2, code + i + 16, 8);
            std::memcpy(&w3, code + i + 24, 8);
            h0 = (h0 ^ w0) * 0x100000001b3ULL;
            h1 = (h1 ^ w1) * 0x100000001b3ULL;
            h2 = (h2 ^ w2) * 0x100000001b3ULL;
            h3 = (h3 ^ w3) * 0x100000001b3ULL;
        }
        uint64_t h = h0 ^ (h1 * 0x9e3779b97f4a7c15ULL) ^ (h2 >> 17) ^ (h3 << 13);
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27;
        return h == 0 ? 1ULL : h;
    }

    bool hash_pa_page(uint64_t pa_page, uint64_t *out) const
    {
        const uint8_t *code = nullptr;
        if (!ram_window_ptr(pa_page & ~0xfffULL, 4096u, &code) || code == nullptr)
            return false;
        *out = hash_code_page(code);
        return true;
    }

    bool pa_content_unchanged(uint64_t pa_page) const
    {
        auto it = compiled_pa_hash.find(pa_page & ~0xfffULL);
        if (it == compiled_pa_hash.end() || it->second == 0ULL)
            return false;
        uint64_t h = 0;
        if (!hash_pa_page(pa_page, &h))
            return false;
        return h == it->second;
    }

    void register_compiled_page(uint64_t va_page, uint64_t pa_page)
    {
        va_page &= ~0xfffULL;
        pa_page &= ~0xfffULL;
        if (compiled_pa_hash.find(pa_page) == compiled_pa_hash.end()) {
            uint64_t h = 0;
            if (hash_pa_page(pa_page, &h))
                compiled_pa_hash[pa_page] = h;
        }
        const uint64_t vh1 = bloom_h1(va_page);
        const uint64_t vh2 = bloom_h2(va_page);
        const uint64_t ph1 = bloom_h1(pa_page);
        const uint64_t ph2 = bloom_h2(pa_page);
        compiled_va_bloom[vh1 >> 6] |= (1ULL << (vh1 & 63ULL));
        compiled_va_bloom[vh2 >> 6] |= (1ULL << (vh2 & 63ULL));
        compiled_pa_bloom[ph1 >> 6] |= (1ULL << (ph1 & 63ULL));
        compiled_pa_bloom[ph2 >> 6] |= (1ULL << (ph2 & 63ULL));
        remote_va_bloom[vh1 >> 6].fetch_or(1ULL << (vh1 & 63ULL), std::memory_order_release);
        remote_va_bloom[vh2 >> 6].fetch_or(1ULL << (vh2 & 63ULL), std::memory_order_release);
        const uint64_t reg = va_page >> 18;
        const uint64_t rh1 = region_bloom_h1(reg);
        const uint64_t rh2 = region_bloom_h2(reg);
        remote_region_bloom[rh1 >> 6].fetch_or(1ULL << (rh1 & 63ULL), std::memory_order_release);
        remote_region_bloom[rh2 >> 6].fetch_or(1ULL << (rh2 & 63ULL), std::memory_order_release);
        remote_pa_bloom[ph1 >> 6].fetch_or(1ULL << (ph1 & 63ULL), std::memory_order_release);
        remote_pa_bloom[ph2 >> 6].fetch_or(1ULL << (ph2 & 63ULL), std::memory_order_release);
        compiled_va_pages.insert(va_page);
        compiled_pa_pages.insert(pa_page);
        {
            const uint8_t md = mmu_mode();
            const uint32_t asid = static_cast<uint32_t>(asid_for_va(va_page) & 0xffffULL);
            auto &ivec = compiled_va_index[va_page];
            bool ifound = false;
            for (auto &rec : ivec) {
                if (rec.asid == asid) {
                    rec.pa_page = pa_page;
                    rec.mode = md;
                    ifound = true;
                    break;
                }
            }
            if (!ifound)
                ivec.push_back(CompiledAsidPage{va_page, pa_page, md, asid});
        }
        if (hwmmu_vcpu != nullptr) {
            const uint8_t md = mmu_mode();
            const uint32_t asid = static_cast<uint32_t>(asid_for_va(va_page) & 0xffffULL);
            uint64_t xpa = 0;
            uint32_t fsc = 0;
            const int el0 = md == 3 ? 1 : 0;
            if (translate(va_page, false, true, &xpa, &fsc, el0, nullptr, false) &&
                (xpa & ~0xfffULL) == pa_page) {
                auto &vec = compiled_asid_pages[asid];
                bool found = false;
                for (auto &rec : vec) {
                    if ((rec.va_page & ~0xfffULL) == va_page) {
                        rec.pa_page = pa_page;
                        rec.mode = md;
                        rec.asid = asid;
                        found = true;
                        break;
                    }
                }
                if (!found)
                    vec.push_back(CompiledAsidPage{va_page, pa_page, md, asid});
            }
        }
    }

    void clear_compiled_pages()
    {
        std::memset(compiled_va_bloom, 0, sizeof(compiled_va_bloom));
        std::memset(compiled_pa_bloom, 0, sizeof(compiled_pa_bloom));
        for (auto &w : remote_va_bloom)
            w.store(0, std::memory_order_release);
        for (auto &w : remote_region_bloom)
            w.store(0, std::memory_order_release);
        for (auto &w : remote_pa_bloom)
            w.store(0, std::memory_order_release);
        compiled_va_pages.clear();
        compiled_pa_pages.clear();
        compiled_asid_pages.clear();
        compiled_va_index.clear();
        compiled_pa_hash.clear();
        pending_invalid_pages.clear();
        pending_chain_inval_ranges.clear();
    }

    bool remote_bloom_test(uint64_t page) const
    {
        const uint64_t h1 = bloom_h1(page);
        if ((remote_va_bloom[h1 >> 6].load(std::memory_order_acquire) &
             (1ULL << (h1 & 63ULL))) == 0)
            return false;
        const uint64_t h2 = bloom_h2(page);
        return (remote_va_bloom[h2 >> 6].load(std::memory_order_acquire) &
                (1ULL << (h2 & 63ULL))) != 0;
    }

    bool remote_pa_bloom_test(uint64_t page) const
    {
        const uint64_t h1 = bloom_h1(page);
        if ((remote_pa_bloom[h1 >> 6].load(std::memory_order_acquire) &
             (1ULL << (h1 & 63ULL))) == 0)
            return false;
        const uint64_t h2 = bloom_h2(page);
        return (remote_pa_bloom[h2 >> 6].load(std::memory_order_acquire) &
                (1ULL << (h2 & 63ULL))) != 0;
    }

    bool va_bloom_test(uint64_t page) const
    {
        const uint64_t h1 = bloom_h1(page);
        if ((compiled_va_bloom[h1 >> 6] & (1ULL << (h1 & 63ULL))) == 0)
            return false;
        const uint64_t h2 = bloom_h2(page);
        return (compiled_va_bloom[h2 >> 6] & (1ULL << (h2 & 63ULL))) != 0;
    }

    bool pa_bloom_test(uint64_t page) const
    {
        const uint64_t h1 = bloom_h1(page);
        if ((compiled_pa_bloom[h1 >> 6] & (1ULL << (h1 & 63ULL))) == 0)
            return false;
        const uint64_t h2 = bloom_h2(page);
        return (compiled_pa_bloom[h2 >> 6] & (1ULL << (h2 & 63ULL))) != 0;
    }

    bool is_compiled_va_page(uint64_t va_page) const
    {
        if (compiled_va_pages.empty())
            return false;
        va_page &= ~0xfffULL;
        return va_bloom_test(va_page) &&
               compiled_va_pages.find(va_page) != compiled_va_pages.end();
    }

    bool ic_ivau(uint64_t va)
    {
        if (compiled_va_pages.empty() && compiled_pa_pages.empty())
            return false;
        const uint64_t va_page = va & ~0xfffULL;
        bool va_hit =
            va_bloom_test(va_page) && compiled_va_pages.find(va_page) != compiled_va_pages.end();
        uint64_t pa_page = kNoInvalidPage;
        bool pa_hit = false;
        if ((sctlr & 1ULL) != 0) {
            if (!compiled_pa_pages.empty()) {
                uint64_t pa = 0;
                uint32_t fsc = 0;
                if (translate(va_page, false, false, &pa, &fsc)) {
                    pa_page = pa & ~0xfffULL;
                    pa_hit = pa_bloom_test(pa_page) &&
                             compiled_pa_pages.find(pa_page) != compiled_pa_pages.end();
                }
            }
        } else {
            pa_page = va_page;
            pa_hit = va_hit;
        }
        if (!va_hit && !pa_hit)
            return false;
        /* IC IVAU is often issued conservatively (e.g. after data writes).  If the
         * 4 KiB code page bytes are identical to the content the blocks were compiled
         * from, no translated block needs to be retired. */
        if (pa_page != kNoInvalidPage && pa_content_unchanged(pa_page))
            return false;
        if (va_hit) {
            compiled_va_pages.erase(va_page);
            compiled_va_index.erase(va_page);
        }
        if (pa_hit && pa_page != kNoInvalidPage) {
            compiled_pa_pages.erase(pa_page);
            compiled_pa_hash.erase(pa_page);
        }
        pending_invalid_pages.push_back(
            {va_hit ? va_page : kNoInvalidPage, pa_hit ? pa_page : kNoInvalidPage});
        return true;
    }

    bool ic_ivau_broadcast(uint64_t va)
    {
        const bool hit = ic_ivau(va);
        if (g_isolated_engines) {
            const uint64_t va_page = va & ~0xfffULL;
            uint64_t pa_page = kNoInvalidPage;
            if ((sctlr & 1ULL) != 0) {
                uint64_t pa = 0;
                uint32_t fsc = 0;
                if (translate(va_page, false, false, &pa, &fsc))
                    pa_page = pa & ~0xfffULL;
            }
            broadcast_remote_ic_va_peers(va_page, pa_page);
        }
        return hit;
    }

    bool ic_ivau_pages(uint64_t va_page, uint64_t pa_page)
    {
        if (compiled_va_pages.empty() && compiled_pa_pages.empty())
            return false;
        const bool va_hit = va_page != kNoInvalidPage && va_bloom_test(va_page) &&
                            compiled_va_pages.find(va_page) != compiled_va_pages.end();
        const bool pa_hit = pa_page != kNoInvalidPage && pa_bloom_test(pa_page) &&
                            compiled_pa_pages.find(pa_page) != compiled_pa_pages.end();
        if (!va_hit && !pa_hit)
            return false;
        uint64_t eff_pa = (pa_page != kNoInvalidPage) ? pa_page : kNoInvalidPage;
        if (eff_pa == kNoInvalidPage && va_hit) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            if ((sctlr & 1ULL) != 0) {
                if (translate(va_page, false, false, &pa, &fsc))
                    eff_pa = pa & ~0xfffULL;
            } else {
                eff_pa = va_page;
            }
        }
        if (eff_pa != kNoInvalidPage && pa_content_unchanged(eff_pa))
            return false;
        if (va_hit) {
            compiled_va_pages.erase(va_page);
            compiled_va_index.erase(va_page);
        }
        if (pa_hit) {
            compiled_pa_pages.erase(pa_page);
            compiled_pa_hash.erase(pa_page);
        }
        pending_invalid_pages.push_back(
            {va_hit ? va_page : kNoInvalidPage, pa_hit ? pa_page : kNoInvalidPage});
        return true;
    }

    /* Local IC IVAU replay using the VA/PA captured in the guest context that
     * issued the invalidation.  Does not re-translate with the (possibly
     * switched) current context.  Peers are still notified conservatively. */
    bool ic_ivau_at(uint64_t va, uint64_t pa_page)
    {
        const uint64_t va_page = va & ~0xfffULL;
        pa_page &= ~0xfffULL;
        bool hit = false;
        if (!compiled_va_pages.empty() || !compiled_pa_pages.empty()) {
            const bool va_hit = va_bloom_test(va_page) &&
                                compiled_va_pages.find(va_page) != compiled_va_pages.end();
            const bool pa_hit = pa_bloom_test(pa_page) &&
                                compiled_pa_pages.find(pa_page) != compiled_pa_pages.end();
            if (va_hit || pa_hit) {
                if (pa_content_unchanged(pa_page)) {
                    hit = false;
                } else {
                    if (va_hit) {
                        compiled_va_pages.erase(va_page);
                        compiled_va_index.erase(va_page);
                    }
                    if (pa_hit) {
                        compiled_pa_pages.erase(pa_page);
                        compiled_pa_hash.erase(pa_page);
                    }
                    pending_invalid_pages.push_back(
                        {va_hit ? va_page : kNoInvalidPage, pa_hit ? pa_page : kNoInvalidPage});
                    hit = true;
                }
            }
        }
        if (g_isolated_engines) broadcast_remote_ic_va_peers(va_page, pa_page);
        return hit;
    }

    bool ic_iallu()
    {
        if (compiled_va_pages.empty() && compiled_pa_pages.empty())
            return false;
        /* Lazy full-page content verification: bump ic_verify_gen (breaks direct chains
         * and triggers per-page content verification on next L2 hit) without destroying
         * unchanged ORC JIT modules across all vCPUs. */
        ic_verify_gen++;
        return true;
    }

    /* Broadcast IC IALLU from host-side dirty replay: invalidate local compiled-page
     * verification and notify every peer engine so their lazy verification runs too. */
    void ic_iallu_broadcast()
    {
        if (!g_isolated_engines) {
            for_each_engine([](P2Engine *engine) { (void)engine->ic_iallu(); });
            return;
        }
        if (g_engine == nullptr)
            return;
        (void)g_engine->ic_iallu();
        std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
        for (P2Engine *peer : g_excl_engines) {
            if (peer != g_engine)
                peer->request_remote_ic();
            remote_bcast_pending.store(true, std::memory_order_release);
        }
    }

    /* P3.1 unified JIT-to-P2 exit/fault handoff state. Populated by slow paths without
     * mutating architectural exception registers mid-block; committed in LibXlt::run()
     * only after the region epilogue has flushed CpuRegs/SP/NZCV. */
    JitExitReason exit_reason = JitExitReason::kNormal;
    uint32_t pending_ec = 0;
    uint32_t pending_iss = 0;
    uint64_t pending_elr = 0;
    uint64_t pending_far = 0;
    bool pending_set_far = false;

    static uint64_t monotonic_ticks_raw()
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
                static_cast<uint64_t>(ts.tv_nsec)) /
               16ull;
    }

    uint64_t timer_hz() const
    {
        if (host != nullptr && host->cntfrq != nullptr) {
            const uint64_t hz = host->cntfrq(host->opaque);
            if (hz != 0)
                return hz;
        }
        return kStandaloneTimerHz;
    }

    /* The guest counter must start near zero: XNU derives wall-clock time and timer
     * deadlines from CNTVCT/CNTPCT, and handing it the host's absolute uptime (tens of
     * hours of 24 MHz ticks) put the kernel log at [394423] seconds instead of [8.6].
     * With a host counter the first sample becomes the guest's zero; without one the
     * baseline is process-wide so every vCPU shares one time base. */
    uint64_t monotonic_ticks() const
    {
        uint64_t ticks = 0;
        if (host != nullptr && host->cntvct != nullptr) {
            const uint64_t now = host->cntvct(host->opaque);
            if (!host_tick_base_set) {
                host_tick_base_set = true;
                host_tick_base = now;
            }
            ticks = now - host_tick_base;
        } else {
            static const uint64_t base = monotonic_ticks_raw();
            ticks = monotonic_ticks_raw() - base;
        }
        if (timer_trace()) {
            /* One sample per 1000 counter reads: ticks/second of guest time against the wall
             * clock. A bring-up run that stalls in a CNTVCT timeout loop (iBoot's
             * elapsed_at_least) shows up here as a rate far below timer_hz(). */
            static uint64_t samples = 0;
            static uint64_t first_wall = 0;
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            const uint64_t wall = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
                                  static_cast<uint64_t>(ts.tv_nsec);
            if (samples++ % 1000u == 0) {
                if (first_wall == 0)
                    first_wall = wall;
                const uint64_t wall_ns = wall - first_wall;
                std::fprintf(stderr,
                             "xlt: TIMER sample ticks=0x%llx wall_ms=%llu hz=%llu "
                             "ticks_per_s=%llu\n",
                             (unsigned long long)ticks, (unsigned long long)(wall_ns / 1000000ull),
                             (unsigned long long)timer_hz(),
                             (unsigned long long)(wall_ns != 0 ? ticks * 1000000000ull / wall_ns
                                                               : 0));
            }
        }
        return ticks;
    }

    /* The virtual counter is the physical counter minus CNTVOFF_EL2. Every CNTV_* consumer
     * (counter read, deadline comparison, TVAL delta, PPI27 line) goes through this one
     * helper; with CNTVOFF == 0 it is exactly monotonic_ticks().
     *
     * M1.5f note on time bases: when the host publishes timer_read/timer_write, none of this
     * runs. The guest then reads the host's counter directly (delegate_timer_read() runs
     * before this model) and a CVAL the guest writes is compared by the host against that
     * same counter, so a delegated engine never mixes its zero-based clock with the host's
     * absolute 24 MHz one. Do not add a local CVAL bias to make the two agree: that is the
     * constant offset this delegation exists to remove. */
    uint64_t virtual_ticks() const
    {
        return monotonic_ticks() - cntv_off;
    }

    void timer_update()
    {
        /* External GIC or delegated timer: the host's generic timer owns both the counter
         * and the interrupt (its gt_timer raises PPI27, which re-enters us as an external
         * line). Touching the local lines here would fight that model. */
        if (external_gic() || timer_delegated())
            return;
        const bool p_en = (cntp_ctl & 3u) == 1u;
        const bool v_en = (cntv_ctl & 3u) == 1u;
        if (!p_en && !v_en) {
            if (gic_line[30] != 0)
                gic_set_line(30, false);
            if (gic_line[27] != 0)
                gic_set_line(27, false);
            return;
        }
        gic_set_line(30, p_en && monotonic_ticks() >= cntp_cval);
        gic_set_line(27, v_en && virtual_ticks() >= cntv_cval);
    }

    /* A level source is deasserted when its deadline is moved into the future
     * or the timer is disabled/reprogrammed.  If the guest explicitly writes a
     * new deadline that has already elapsed (e.g. across a JIT compile pause),
     * clearing gic_line[intid] first guarantees timer_update() observes a fresh
     * 0->1 assertion instead of leaving gic_line_armed[intid] stuck at 0. */
    void timer_rearm(unsigned intid)
    {
        if (intid < kGicIntids) {
            gic_line[intid] = 0;
            gic_line_armed[intid] = 0;
            gic_line_pending_words[intid / 32] &= ~(1u << (intid % 32));
        }
        timer_update();
    }

    bool timer_line(unsigned intid) const
    {
        /* Delegated timers belong to the host: the local model has no line to report. */
        if (timer_delegated())
            return false;
        if (intid == 27) {
            const uint64_t now = virtual_ticks();
            return (cntv_ctl & 1u) != 0 && (cntv_ctl & 2u) == 0 && now >= cntv_cval;
        }
        if (intid == 30) {
            const uint64_t now = monotonic_ticks();
            return (cntp_ctl & 1u) != 0 && (cntp_ctl & 2u) == 0 && now >= cntp_cval;
        }
        return gic_pending(intid);
    }

    void log_irq_event(const char *event, uint32_t id, uint32_t before, uint32_t after) const
    {
        static const bool irq_life = getenv("XLT_IRQ_LIFE") != nullptr;
        if (!irq_life || irq_seq == 0 || irq_seq > 64)
            return;
        std::fprintf(stderr,
                     "P2IRQLIFE seq=%u event=%s id=%u before=%08x after=%08x active=%d "
                     "line=%d elr=%llx pstate=%x\n",
                     irq_seq, event, id, before, after, (id < kGicIntids && active[id]) ? 1 : 0,
                     (id < kGicIntids && timer_line(id)) ? 1 : 0, (unsigned long long)elr, pstate);
    }

    uint32_t gic_highest_pending(bool respect_pmr = true) const
    {
        uint32_t best = 1023;
        uint32_t best_prio = 0x100;
        for (unsigned w = 0; w < kGicWords; w++) {
            uint32_t pend = gic_pending_word(w);
            if (pend == 0)
                continue;
            const uint32_t en = w == 0 ? gicr_ienabler0 : gicd_ienabler[w];
            const uint32_t grp = w == 0 ? gicr_igroupr0 : gicd_igroupr[w];
            pend &= en & grp;
            while (pend != 0) {
                const unsigned bit = static_cast<unsigned>(__builtin_ctz(pend));
                pend &= pend - 1u;
                const unsigned id = w * 32u + bit;
                if (active[id])
                    continue;
                /* SPIs are routed by GICD_IROUTER affinity: a core must not take an
                 * interrupt that the distributor steers at another core.  PPIs/SGIs
                 * (id < 32) are inherently per-CPU. */
                if (cpu_count > 1 && id >= 32u &&
                    ((gicd_irouter[id] >> 8) & 0xffu) != (cpu_index & 0xffu))
                    continue;
                const uint32_t prio = gic_priority[id];
                if (respect_pmr && prio >= icc_pmr)
                    continue;
                if (prio < best_prio) {
                    best_prio = prio;
                    best = id;
                }
            }
        }
        return best;
    }

    bool gic_irq_pending(uint32_t *id) const
    {
        static const bool no_irq = getenv("XLT_NO_IRQ") != nullptr;
        if (no_irq || (gicd_ctlr & 0x10u) == 0 || (icc_igrpen1 & 1u) == 0)
            return false;
        const uint32_t best = gic_highest_pending();
        static const bool no_spi = getenv("XLT_NO_SPI") != nullptr;
        if (best == 1023 || (no_spi && best >= 32))
            return false;
        *id = best;
        return true;
    }

    uint32_t gic_ack() const
    {
        const uint32_t id = gic_highest_pending();
        if (id == 1023)
            return 1023;
        const uint32_t before = gic_pending_word(id / 32);
        gic_clear_pending(id);
        gic_line_armed[id] = 0;
        gic_line_pending_words[id / 32] &= ~(1u << (id % 32));
        const uint32_t after = gic_pending_word(id / 32);
        gic_set_active(id, true);
        active[id] = true;
        if (id == 30 || id == 27)
            timer_active = true;
        active_priority[id] = gic_priority[id];
        icc_rpr = gic_priority[id];
        log_irq_event("iar", id, before, after);
        return id;
    }

    void gic_eoi(uint32_t id)
    {
        if (id < kGicIntids) {
            const uint32_t before = gic_pending_word(id / 32);
            active[id] = false;
            if (id == 30 || id == 27)
                timer_active = false;
            gic_set_active(id, false);
            log_irq_event("eoi", id, before, gic_pending_word(id / 32));
        }
        uint32_t rpr = 0xff;
        for (unsigned i = 0; i < kGicIntids; i++) {
            if (active[i] && gic_priority[i] < rpr)
                rpr = gic_priority[i];
        }
        icc_rpr = rpr;
    }

    uint64_t redist_typer(unsigned frame) const
    {
        /* Affinity_Value in bits 63:32, Processor_Number valid, Last on the final frame. */
        /* GICR_TYPER layout: Affinity_Value in 63:32, Processor_Number in 31:8,
         * bit 4 Last (set only on the final redistributor frame), bit 0 always 1.
         * With a single vCPU the old encoding also set bit 32, which firmware reads
         * as Affinity_Value 1: its GICv3 driver then rejects its own redistributor,
         * never enables the timer PPI and the DXE core idles forever after the
         * TianoCore splash. */
        uint64_t typer = (static_cast<uint64_t>(frame) << 32) |
                         (static_cast<uint64_t>(frame) << 8) | 0x1ull;
        if (frame + 1 >= cpu_count)
            typer |= 1ull << 4;
        return typer;
    }

    void gic_send_sgi(uint64_t value)
    {
        const unsigned intid = (value >> 24) & 0xf;
        const bool irm = ((value >> 40) & 1) != 0;
        const uint16_t target_list = value & 0xffff;
        if (intid >= 16)
            return;
        if (irm) {
            gicr_ispendr0 |= 1u << intid;
            for (unsigned cpu = 0; cpu < cpu_count; cpu++) {
                if (cpu != cpu_index && g_sgi_router != nullptr)
                    g_sgi_router(cpu, intid, g_sgi_opaque);
            }
            return;
        }
        for (unsigned cpu = 0; cpu < cpu_count && cpu < 16; cpu++) {
            if ((target_list & (1u << cpu)) == 0)
                continue;
            if (cpu == cpu_index)
                gicr_ispendr0 |= 1u << intid;
            else if (g_sgi_router != nullptr)
                g_sgi_router(cpu, intid, g_sgi_opaque);
        }
    }

    bool gic_read(uint64_t addr, unsigned size, uint64_t *out) const
    {
        if (external_gic())
            return false;
        if (size != 1 && size != 2 && size != 4 && size != 8)
            return false;
        uint64_t value = 0;
        if (addr >= 0x08000000ull && addr < 0x08010000ull) {
            const uint64_t off = addr - 0x08000000ull;
            if (off == 0x0000) {
                value = gicd_ctlr;
            } else if (off == 0x0004) {
                /* Matches QEMU 8.2.2 GICv3 without security: ITLinesNumber=8, DS=1 and no
                 * CPUNumber field (QEMU leaves it zero regardless of the vCPU count). */
                value = 0x037a0008u;
            } else if (off == 0x0008) {
                value = 0x0000043bu;
            } else if (off >= 0x0080 && off < 0x00a0) {
                value = (off < 0x0084) ? 0u : gicd_igroupr[(off - 0x0080) / 4];
            } else if (off >= 0x0100 && off < 0x0120) {
                value = gicd_ienabler[(off - 0x0100) / 4];
            } else if (off >= 0x0180 && off < 0x01a0) {
                value = gicd_ienabler[(off - 0x0180) / 4];
            } else if (off >= 0x0200 && off < 0x0220) {
                value = gic_pending_word((off - 0x0200) / 4);
            } else if (off >= 0x0280 && off < 0x02a0) {
                value = gic_pending_word((off - 0x0280) / 4);
            } else if (off >= 0x0300 && off < 0x0320) {
                value = gicd_iactiver[(off - 0x0300) / 4];
            } else if (off >= 0x0380 && off < 0x03a0) {
                value = gicd_iactiver[(off - 0x0380) / 4];
            } else if (off >= 0x0400 && off < 0x0500) {
                for (unsigned i = 0; i < size && off + i < 0x0500; i++)
                    value |= static_cast<uint64_t>(gic_priority[off - 0x0400 + i]) << (8 * i);
            } else if (off >= 0x0c00 && off < 0x0c40) {
                value = gicd_icfgr[(off - 0x0c00) / 4];
            } else if (off >= 0x6000 && off < 0x6800) {
                const unsigned id = static_cast<unsigned>((off - 0x6000) / 8);
                if (id < kGicIntids)
                    value = (off & 4u) != 0 ? (gicd_irouter[id] >> 32) : gicd_irouter[id];
            } else {
                value = 0; /* RAZ/WI reserved offsets inside the 64 KiB frame */
            }
        } else if (addr >= kGicrBase && addr < kGicrBase + kGicrFrame * kGicrFrames) {
            const uint64_t frame_off = addr - kGicrBase;
            const unsigned frame = static_cast<unsigned>(frame_off / kGicrFrame);
            const uint64_t off = frame_off % kGicrFrame;
            if (frame != cpu_index) {
                /* Firmware discovers redistributor frames by walking TYPER from the BSP;
                 * other registers of a foreign frame read as zero here. */
                value = (off == 0x0008) ? redist_typer(frame) : 0;
                *out = value;
                return true;
            }
            if (off < 0x10000ull) {
                switch (off) {
                case 0x0000:
                    value = gicr_ctlr;
                    break;
                case 0x0004:
                    value = 0x0000043bu;
                    break;
                case 0x0008:
                    value = redist_typer(cpu_index);
                    break;
                case 0x0010:
                    value = 0;
                    break;
                case 0x0014:
                    value = gicr_waker;
                    break;
                default:
                    value = 0;
                    break;
                }
            } else {
                const uint64_t sgi = off - 0x10000ull;
                if (sgi == 0x0080) {
                    value = gicr_igroupr0;
                } else if (sgi == 0x0100 || sgi == 0x0180) {
                    value = gicr_ienabler0;
                } else if (sgi == 0x0200 || sgi == 0x0280) {
                    value = gic_pending_word(0);
                } else if (sgi == 0x0300 || sgi == 0x0380) {
                    value = gicr_iactiver0;
                } else if (sgi >= 0x0400 && sgi < 0x0420) {
                    const unsigned base = static_cast<unsigned>(sgi - 0x0400);
                    for (unsigned i = 0; i < size && base + i < 32; i++)
                        value |= static_cast<uint32_t>(gic_priority[base + i]) << (8 * i);
                } else if (sgi >= 0x0c00 && sgi < 0x0c08) {
                    value = 0; /* ICFGR0/1: two bits per interrupt, all level by default */
                } else {
                    value = 0;
                }
            }
        } else {
            return false;
        }
        if (size == 8 && addr >= 0x08000000ull && addr < 0x08010000ull &&
            (addr - 0x08000000ull) >= 0x6000 && (addr - 0x08000000ull) < 0x6800) {
            const unsigned id = static_cast<unsigned>((addr - 0x08000000ull - 0x6000) / 8);
            value = id < kGicIntids ? gicd_irouter[id] : 0;
        } else if (size == 8) {
            value |= (value & 0x8000000000000000ull)
                         ? 0
                         : 0; /* 32-bit banked registers are zero-extended */
        }
        *out = value;
        return true;
    }

    bool gic_write(uint64_t addr, unsigned size, uint64_t value)
    {
        if (external_gic())
            return false;
        if (size != 1 && size != 2 && size != 4 && size != 8)
            return false;
        const uint32_t v = static_cast<uint32_t>(value);
        if (addr >= 0x08000000ull && addr < 0x08010000ull) {
            if (g_gic_mirror != nullptr && !g_gic_mirror_active) {
                g_gic_mirror_active = true;
                g_gic_mirror(cpu_index, addr, size, v, g_gic_mirror_opaque);
                g_gic_mirror_active = false;
            }
            const uint64_t off = addr - 0x08000000ull;
            if (off == 0x0000) {
                gicd_ctlr = v;
                gic_active = (gicd_ctlr & 0x10u) != 0;
            } else if (off >= 0x0080 && off < 0x00a0) {
                if (off >= 0x0084)
                    gicd_igroupr[(off - 0x0080) / 4] = v;
            } else if (off >= 0x0100 && off < 0x0120) {
                gicd_ienabler[(off - 0x0100) / 4] |= v;
            } else if (off >= 0x0180 && off < 0x01a0) {
                gicd_ienabler[(off - 0x0180) / 4] &= ~v;
            } else if (off >= 0x0200 && off < 0x0220) {
                gicd_ispendr[(off - 0x0200) / 4] |= v;
            } else if (off >= 0x0280 && off < 0x02a0) {
                gicd_ispendr[(off - 0x0280) / 4] &= ~v;
            } else if (off >= 0x0300 && off < 0x0320) {
                gicd_iactiver[(off - 0x0300) / 4] |= v;
            } else if (off >= 0x0380 && off < 0x03a0) {
                gicd_iactiver[(off - 0x0380) / 4] &= ~v;
            } else if (off >= 0x0400 && off < 0x0500) {
                for (unsigned i = 0; i < size && off + i < 0x0500; i++)
                    gic_priority[off - 0x0400 + i] = static_cast<uint8_t>(value >> (8 * i));
            } else if (off >= 0x0c00 && off < 0x0c40) {
                gicd_icfgr[(off - 0x0c00) / 4] = v;
            } else if (off >= 0x6000 && off < 0x6800) {
                const unsigned id = static_cast<unsigned>((off - 0x6000) / 8);
                if (id < kGicIntids) {
                    if ((off & 4u) != 0)
                        gicd_irouter[id] = (gicd_irouter[id] & 0x00000000ffffffffull) |
                                           (static_cast<uint64_t>(v) << 32);
                    else
                        gicd_irouter[id] = (gicd_irouter[id] & 0xffffffff00000000ull) | v;
                }
            }
            return true;
        }
        if (addr >= kGicrBase && addr < kGicrBase + kGicrFrame * kGicrFrames) {
            const uint64_t frame_off = addr - kGicrBase;
            if (frame_off / kGicrFrame != cpu_index)
                return true; /* foreign redistributor frame: RAZ/WI here */
            const uint64_t off = frame_off % kGicrFrame;
            if (off < 0x10000ull) {
                switch (off) {
                case 0x0000:
                    gicr_ctlr = v;
                    break;
                case 0x0014:
                    /* QEMU 8.2.2 models ProcessorSleep at bit 1 (reset 0x6); the
                     * fixture clears both bits and polls ChildrenAsleep bit 2. */
                    gicr_waker = (v & 0x2u) != 0 ? 0x6u : 0x0u;
                    break;
                default:
                    break;
                }
            } else {
                const uint64_t sgi = off - 0x10000ull;
                if (sgi == 0x0080) {
                    gicr_igroupr0 = v;
                } else if (sgi == 0x0100) {
                    gicr_ienabler0 |= v;
                } else if (sgi == 0x0180) {
                    gicr_ienabler0 &= ~v;
                } else if (sgi == 0x0200) {
                    gicr_ispendr0 |= v;
                } else if (sgi == 0x0280) {
                    gicr_ispendr0 &= ~v;
                } else if (sgi == 0x0300) {
                    gicr_iactiver0 |= v;
                } else if (sgi == 0x0380) {
                    gicr_iactiver0 &= ~v;
                } else if (sgi >= 0x0400 && sgi < 0x0420) {
                    const unsigned base = static_cast<unsigned>(sgi - 0x0400);
                    for (unsigned i = 0; i < size && base + i < 32; i++)
                        gic_priority[base + i] = static_cast<uint8_t>(value >> (8 * i));
                }
            }
            return true;
        }
        return false;
    }

    bool mmio_read(uint64_t addr, unsigned size, uint64_t *value) const
    {
        return gic_read(addr, size, value);
    }

    bool set_irq(unsigned intid, bool level)
    {
        if (external_gic())
            return false;
        if (intid >= kGicIntids)
            return false;
        gic_set_line(intid, level);
        return true;
    }

    bool mmio_write(uint64_t addr, unsigned size, uint64_t value)
    {
        return gic_write(addr, size, value);
    }

    void flat_data_abort(uint64_t addr, unsigned size, uint64_t pc, bool write)
    {
        note_bad_phys(addr, size, write);
        const uint32_t ec = current_el() == 0 ? 0x24u : 0x25u;
        last_fault_write = write;
        last_fault_fsc = 0x06;
        record_sync_fault(ec, 0x40u | 0x06u, pc, addr, true);
    }

    bool has_pending_fault() const
    {
        return exit_reason == JitExitReason::kSyncFault;
    }

    uint64_t ram_base() const
    {
        return host != nullptr && host->ram_base != 0 ? host->ram_base : kRamBase;
    }

    uint64_t ram_size() const
    {
        return host != nullptr && host->ram_size != 0 ? host->ram_size : kRamSize;
    }

    /* M1.4a: guest RAM is a sparse table of regions (firmware, scratch, DRAM...). Resolve a
     * physical access to the host bytes backing it. The legacy single window is just a
     * one-entry table, so both configurations share one code path. `require_exec` rejects
     * data-only windows for instruction fetch. */
    bool ram_lookup(uint64_t addr, unsigned size, uint8_t **out, bool require_exec = false) const
    {
        if (host == nullptr)
            return false;
        if (host->ram_regions != nullptr) {
            if (ram_cache_tbl != static_cast<const void *>(host->ram_regions) ||
                ram_cache_count != host->ram_region_count) {
                ram_cache_tbl = host->ram_regions;
                ram_cache_count = host->ram_region_count;
                ram_cache_idx = -1;
            }
            const unsigned n = host->ram_region_count;
            if (ram_cache_idx >= 0 && static_cast<unsigned>(ram_cache_idx) < n) {
                const HostOps::RamRegion &r = host->ram_regions[ram_cache_idx];
                if (r.host != nullptr && (!require_exec || r.exec) &&
                    window_contains(addr, size, r.base, r.size)) {
                    if (out != nullptr)
                        *out = r.host + (addr - r.base);
                    return true;
                }
            }
            for (unsigned i = 0; i < n; i++) {
                const HostOps::RamRegion &r = host->ram_regions[i];
                if (r.host == nullptr || (require_exec && !r.exec))
                    continue;
                if (!window_contains(addr, size, r.base, r.size))
                    continue;
                ram_cache_idx = static_cast<int>(i);
                if (out != nullptr)
                    *out = r.host + (addr - r.base);
                return true;
            }
            return false;
        }
        if (host->ram == nullptr || !window_contains(addr, size, ram_base(), ram_size()))
            return false;
        if (out != nullptr)
            *out = host->ram + (addr - ram_base());
        return true;
    }

    bool ram_window(uint64_t addr, unsigned size) const
    {
        return ram_lookup(addr, size, nullptr);
    }

    bool ram_host_to_pa(const uint8_t *host_ptr, unsigned size, uint64_t *pa_out) const
    {
        if (host == nullptr || host_ptr == nullptr)
            return false;
        const uintptr_t p = reinterpret_cast<uintptr_t>(host_ptr);
        if (host->ram_regions != nullptr) {
            const unsigned n = host->ram_region_count;
            if (ram_cache_idx >= 0 && static_cast<unsigned>(ram_cache_idx) < n) {
                const HostOps::RamRegion &r = host->ram_regions[ram_cache_idx];
                if (r.host != nullptr) {
                    const uintptr_t base = reinterpret_cast<uintptr_t>(r.host);
                    if (p >= base && p - base <= r.size && size <= r.size - (p - base)) {
                        if (pa_out != nullptr)
                            *pa_out = r.base + static_cast<uint64_t>(p - base);
                        return true;
                    }
                }
            }
            for (unsigned i = 0; i < n; i++) {
                const HostOps::RamRegion &r = host->ram_regions[i];
                if (r.host == nullptr)
                    continue;
                const uintptr_t base = reinterpret_cast<uintptr_t>(r.host);
                if (p >= base && p - base <= r.size && size <= r.size - (p - base)) {
                    ram_cache_idx = static_cast<int>(i);
                    if (pa_out != nullptr)
                        *pa_out = r.base + static_cast<uint64_t>(p - base);
                    return true;
                }
            }
            return false;
        }
        if (host->ram == nullptr)
            return false;
        const uintptr_t base = reinterpret_cast<uintptr_t>(host->ram);
        const uint64_t rsz = ram_size();
        if (p >= base && p - base <= rsz && size <= rsz - (p - base)) {
            if (pa_out != nullptr)
                *pa_out = ram_base() + static_cast<uint64_t>(p - base);
            return true;
        }
        return false;
    }

    /* M1.17: is the RAM window backing [addr, addr+size) read-only?  ROM/pflash windows are
     * never written in place; their stores are forwarded to host->write_mem so the device
     * (pflash command interface) sees them. */
    bool ram_readonly(uint64_t addr, unsigned size) const
    {
        if (host == nullptr)
            return false;
        if (host->ram_regions != nullptr) {
            for (unsigned i = 0; i < host->ram_region_count; i++) {
                const HostOps::RamRegion &r = host->ram_regions[i];
                if (r.host == nullptr || !window_contains(addr, size, r.base, r.size))
                    continue;
                return r.readonly;
            }
            return false;
        }
        return false;
    }

    /* Region-aware helpers used by the JIT's slow paths and by the lift-time decoder, so a
     * guest can reach RAM outside the block's own region without a host callback. */
    bool ram_read(uint64_t addr, unsigned size, uint64_t *value) const
    {
        uint8_t *bytes = nullptr;
        if (!ram_lookup(addr, size, &bytes))
            return false;
        uint64_t result = 0;
        for (unsigned i = 0; i < size; i++)
            result |= static_cast<uint64_t>(bytes[i]) << (8 * i);
        *value = result;
        return true;
    }

    bool ram_write(uint64_t addr, unsigned size, uint64_t value)
    {
        uint8_t *bytes = nullptr;
        if (!ram_lookup(addr, size, &bytes))
            return false;
        if (ram_readonly(addr, size)) {
            if (host->write_mem == nullptr)
                return false;
            host->write_mem(host->opaque, addr, value, size);
            return true;
        }
        for (unsigned i = 0; i < size; i++)
            bytes[i] = static_cast<uint8_t>(value >> (8 * i));
        return true;
    }

    bool ram_window_ptr(uint64_t addr, unsigned size, const uint8_t **host_out) const
    {
        uint8_t *bytes = nullptr;
        if (!ram_lookup(addr, size, &bytes))
            return false;
        if (host_out != nullptr)
            *host_out = bytes;
        return true;
    }

    bool external_gic() const
    {
        return host != nullptr && host->external_gic;
    }

    /* M1.5f: hand a GICv3 CPU-interface access to the host before the local model. A host
     * that owns the controller owns ICC_* too (its cpreg handlers are what let gicv3 assert
     * the parent IRQ), so the local state must not shadow it. false = not handled. */
    bool delegate_icc_read(uint32_t reg, uint64_t *value) const
    {
        if (!is_icc_sysreg(reg))
            return false;
        if (host == nullptr || host->icc_read == nullptr) {
            if (icc_trace())
                std::fprintf(stderr, "xlt: ICC read reg=0x%04x delegated=0 (no host callback)\n",
                             reg);
            return false;
        }
        const bool handled = host->icc_read(host->opaque, reg, value);
        if (icc_trace())
            std::fprintf(stderr, "xlt: ICC read reg=0x%04x value=0x%llx delegated=%d\n", reg,
                         (unsigned long long)*value, handled ? 1 : 0);
        return handled;
    }

    bool delegate_icc_write(uint32_t reg, uint64_t value) const
    {
        if (!is_icc_sysreg(reg))
            return false;
        if (host == nullptr || host->icc_write == nullptr) {
            if (icc_trace())
                std::fprintf(stderr,
                             "xlt: ICC write reg=0x%04x value=0x%llx delegated=0 (no host callback)\n",
                             reg, (unsigned long long)value);
            return false;
        }
        const bool handled = host->icc_write(host->opaque, reg, value);
        if (icc_trace())
            std::fprintf(stderr, "xlt: ICC write reg=0x%04x value=0x%llx delegated=%d\n", reg,
                         (unsigned long long)value, handled ? 1 : 0);
        return handled;
    }

    /* M1.5f: architected-timer delegation, same shape as the ICC contract. A handled access
     * never reaches the local CNT* model, so the host's gt_timer is the only state and the
     * engine cannot double-write or shadow a deadline. TVAL is passed through as the raw
     * signed tick delta: the host converts it against its own counter (gt_virt_tval_write),
     * which is what keeps a delegated CVAL free of a constant bias. */
    bool delegate_timer_read(uint32_t reg, uint64_t *value) const
    {
        if (!is_timer_sysreg(reg))
            return false;
        if (host == nullptr || host->timer_read == nullptr) {
            if (timer_trace())
                std::fprintf(stderr,
                             "xlt: TIMER read reg=0x%04x delegated=0 (no host callback)\n", reg);
            return false;
        }
        const bool handled = host->timer_read(host->opaque, reg, value);
        if (timer_trace())
            std::fprintf(stderr, "xlt: TIMER read reg=0x%04x value=0x%llx delegated=%d\n", reg,
                         (unsigned long long)*value, handled ? 1 : 0);
        return handled;
    }

    bool delegate_timer_write(uint32_t reg, uint64_t value) const
    {
        if (!is_timer_sysreg(reg))
            return false;
        if (host == nullptr || host->timer_write == nullptr) {
            if (timer_trace())
                std::fprintf(stderr,
                             "xlt: TIMER write reg=0x%04x delegated=0 (no host callback)\n",
                             reg);
            return false;
        }
        const bool handled = host->timer_write(host->opaque, reg, value);
        if (handled) {
            if (reg == 0xdf19u)
                hw_timer_cache_ctl = value & 7u;
            else if (reg == 0xdf1au)
                hw_timer_cache_cval = value;
            else if (reg == 0xdf18u)
                hw_timer_cache_valid = false;
        }
        if (timer_trace())
            std::fprintf(stderr,
                         "xlt: TIMER write reg=0x%04x value=0x%llx delegated=%d pc=0x%llx\n",
                         reg, (unsigned long long)value, handled ? 1 : 0,
                         (unsigned long long)(cur_pc != 0 ? cur_pc : block_pc_hint));
        return handled;
    }

    /* True when a host owns the architected timer: the local CNT* model must stay out of the
     * way (counter reads, deadline comparisons and PPI27/30 lines). */
    bool timer_delegated() const
    {
        return host != nullptr &&
               (host->timer_read != nullptr || host->timer_write != nullptr);
    }

    bool is_device_window(uint64_t addr, unsigned size) const
    {
        if (host != nullptr && host->mmio_regions != nullptr) {
            if (mmio_cache_tbl != static_cast<const void *>(host->mmio_regions) ||
                mmio_cache_count != host->mmio_region_count) {
                mmio_cache_tbl = host->mmio_regions;
                mmio_cache_count = host->mmio_region_count;
                mmio_cache_idx = -1;
            }
            const unsigned n = host->mmio_region_count;
            if (mmio_cache_idx >= 0 && static_cast<unsigned>(mmio_cache_idx) < n) {
                const HostOps::MmioRegion &r = host->mmio_regions[mmio_cache_idx];
                if (window_contains(addr, size, r.base, r.size))
                    return true;
            }
            for (unsigned i = 0; i < n; i++) {
                const HostOps::MmioRegion &r = host->mmio_regions[i];
                if (window_contains(addr, size, r.base, r.size)) {
                    mmio_cache_idx = static_cast<int>(i);
                    return true;
                }
            }
            return false;
        }
        return xlt_device_window(addr, size);
    }

    /* True when a physical address may be touched at all: guest RAM, the machine's
     * device windows, or the in-tree GIC model. */
    bool phys_ok(uint64_t addr, unsigned size) const
    {
        if (ram_window(addr, size) || is_device_window(addr, size))
            return true;
        /* The GIC model owns the same windows as is_device_window(), so no extra range. */
        return false;
    }

    /* Rate-limited diagnostics: a broken PA must be visible without flooding the log. */
    void note_bad_phys(uint64_t addr, unsigned size, bool write) const
    {
        bad_phys_events++;
        const bool first = bad_phys_events <= 8 || (bad_phys_events & 0xffffu) == 0;
        static const bool phys_log = std::getenv("XLT_PHYS_LOG") != nullptr;
        if (!first && !phys_log)
            return;
        std::fprintf(stderr,
                     "xlt: BADPHYS cpu=%u %s addr=%016llx size=%u sp=%016llx elr=%016llx "
                     "sctlr=%016llx ttbr0=%016llx ttbr1=%016llx events=%llu\n",
                     cpu_index, write ? "write" : "read", (unsigned long long)addr, size,
                     (unsigned long long)regs->sp, (unsigned long long)elr,
                     (unsigned long long)sctlr, (unsigned long long)ttbr0,
                     (unsigned long long)ttbr1, (unsigned long long)bad_phys_events);
    }

    bool read_phys_u64_atomic(uint64_t addr, uint64_t *out) const
    {
        uint8_t *host_bytes = nullptr;
        if ((addr & 7ULL) == 0 && ram_lookup(addr, 8, &host_bytes)) {
            *out = __atomic_load_n(reinterpret_cast<const uint64_t *>(host_bytes),
                                   __ATOMIC_ACQUIRE);
            return true;
        }
        uint8_t raw[8];
        if (read_phys(addr, 8, raw) != 8)
            return false;
        uint64_t v = 0;
        for (unsigned i = 0; i < 8; i++)
            v |= static_cast<uint64_t>(raw[i]) << (8 * i);
        *out = v;
        return true;
    }

    uint64_t read_phys(uint64_t addr, unsigned size, uint8_t *out) const
    {
        uint64_t gic_value = 0;
        if (gic_read(addr, size, &gic_value)) {
            for (unsigned i = 0; i < size; i++)
                out[i] = static_cast<uint8_t>(gic_value >> (8 * i));
            return size;
        }
        uint8_t *host_bytes = nullptr;
        if (ram_lookup(addr, size, &host_bytes)) {
            std::memcpy(out, host_bytes, size);
            cas_shadow_on_read(addr, size, out);
            return size;
        }
        if (host != nullptr && host->read_mem != nullptr && is_device_window(addr, size)) {
            const uint64_t value = host->read_mem(host->opaque, addr, size);
            for (unsigned i = 0; i < size; i++)
                out[i] = static_cast<uint8_t>(value >> (8 * i));
            return size;
        }
        note_bad_phys(addr, size, false);
        return 0;
    }

    void write_phys(uint64_t addr, unsigned size, uint64_t value)
    {
        cas_shadow_on_write(addr, size, value);
        if (gic_write(addr, size, value))
            return;
        uint8_t *host_bytes = nullptr;
        if (ram_lookup(addr, size, &host_bytes)) {
            if (ram_readonly(addr, size)) {
                /* ROM: the store is a device access (pflash command/offset registers). */
                if (host != nullptr && host->write_mem != nullptr)
                    host->write_mem(host->opaque, addr, value, size);
                else
                    note_bad_phys(addr, size, true);
                return;
            }
            for (unsigned i = 0; i < size; i++)
                host_bytes[i] = static_cast<uint8_t>(value >> (8 * i));
            return;
        }
        if (host != nullptr && host->write_mem != nullptr && is_device_window(addr, size)) {
            host->write_mem(host->opaque, addr, value, size);
            return;
        }
        note_bad_phys(addr, size, true);
    }

    uint64_t read_reg(RegRef reg) const
    {
        if (!reg.valid() || reg.is_zero())
            return 0;
        uint64_t value;
        if (reg.is_sp()) {
            value = regs->sp;
        } else {
            const int index = static_cast<int>(reg.gpr);
            value = index >= 0 && index < 31 ? regs->x[index] : 0;
        }
        return reg.width == 32 ? static_cast<uint32_t>(value) : value;
    }

    void write_reg(RegRef reg, uint64_t value)
    {
        if (!reg.valid() || reg.is_zero())
            return;
        if (reg.width == 32)
            value = static_cast<uint32_t>(value);
        if (reg.is_sp()) {
            /* `mov sp, xN` only moves the *active* bank: SP_EL1 at EL1h, SP_GL1 while guarded
             * (GL1), SP_EL0 otherwise.  Writing sp_el1 unconditionally used to alias the
             * unguarded bank to the GL stack, so iBoot2's handler pushed its frame onto
             * SPRR-protected GL1 memory after the world switch. */
            regs->sp = value;
            save_active_sp();
        } else {
            const int index = static_cast<int>(reg.gpr);
            if (index >= 0 && index < 31)
                regs->x[index] = value;
        }
    }

    static uint32_t fp_prec(uint8_t width)
    {
        return width == 8 ? 1u : (width == 2 ? 2u : 0u);
    }

    uint64_t read_fp(const Operand &operand) const
    {
        if (operand.kind != OperandKind::kVec || operand.vec >= 32)
            return 0;
        /* vec_index 1 names the top lane (fmov xN, vD.d[1]). */
        const uint64_t lo = operand.vec_index > 0 ? regs->v[operand.vec].hi : regs->v[operand.vec].lo;
        if (operand.vec_width == 2)
            return static_cast<uint16_t>(lo);
        return operand.vec_width == 4 ? static_cast<uint32_t>(lo) : lo;
    }

    void write_fp(const Operand &operand, uint64_t value)
    {
        if (operand.kind != OperandKind::kVec || operand.vec >= 32)
            return;
        if (operand.vec_width == 2)
            regs->v[operand.vec].lo = static_cast<uint16_t>(value);
        else
            regs->v[operand.vec].lo = operand.vec_width == 4 ? static_cast<uint32_t>(value) : value;
        regs->v[operand.vec].hi = 0;
    }

    uint64_t apply_extend(uint64_t value, ExtendType ext) const
    {
        switch (ext) {
        case ExtendType::kUxtb:
            return value & 0xff;
        case ExtendType::kUxth:
            return value & 0xffff;
        case ExtendType::kUxtw:
            return value & 0xffffffffULL;
        case ExtendType::kUxtx:
            return value;
        case ExtendType::kSxtb:
            return sext(value, 8);
        case ExtendType::kSxth:
            return sext(value, 16);
        case ExtendType::kSxtw:
            return sext(value, 32);
        case ExtendType::kSxtx:
            return value;
        default:
            return value;
        }
    }

    uint64_t apply_shift(uint64_t value, ShiftType type, unsigned amount, bool w) const
    {
        const unsigned bits = w ? 32 : 64;
        const uint64_t mask = mask_width(bits);
        amount &= bits - 1;
        value &= mask;
        switch (type) {
        case ShiftType::kLsl:
            return (value << amount) & mask;
        case ShiftType::kLsr:
            return value >> amount;
        case ShiftType::kAsr:
            return static_cast<uint64_t>(static_cast<int64_t>(sext(value, bits)) >> amount) & mask;
        case ShiftType::kRor: {
            if (amount == 0)
                return value;
            return ((value >> amount) | (value << (bits - amount))) & mask;
        }
        default:
            return value;
        }
    }

    uint64_t eval(const Operand &operand, bool w) const
    {
        if (operand.kind == OperandKind::kImm) {
            uint64_t value = operand.imm;
            if (operand.shift != ShiftType::kNone)
                value = apply_shift(value, operand.shift, operand.shift_amount, w);
            return w ? static_cast<uint32_t>(value) : value;
        }
        if (operand.kind == OperandKind::kReg) {
            uint64_t value = read_reg(operand.reg);
            if (operand.extend != ExtendType::kNone) {
                value = apply_extend(value, operand.extend);
                if (operand.extend_amount != 0)
                    value = apply_shift(value, ShiftType::kLsl, operand.extend_amount, w);
            } else if (operand.shift != ShiftType::kNone) {
                value = apply_shift(value, operand.shift, operand.shift_amount, w);
            }
            return w ? static_cast<uint32_t>(value) : value;
        }
        return 0;
    }

    uint64_t mem_addr(const Operand &mem) const
    {
        uint64_t addr = read_reg(mem.base) + static_cast<uint64_t>(mem.disp);
        if (mem.index.valid()) {
            uint64_t index = read_reg(mem.index);
            if (mem.extend != ExtendType::kNone) {
                index = apply_extend(index, mem.extend);
                if (mem.extend_amount != 0)
                    index = apply_shift(index, ShiftType::kLsl, mem.extend_amount, false);
            } else if (mem.shift != ShiftType::kNone) {
                index = apply_shift(index, mem.shift, mem.shift_amount, false);
            }
            addr += index;
        }
        return addr;
    }

    unsigned current_el() const
    {
        return (pstate >> 2) & 3u;
    }

    bool uses_sp_elx() const
    {
        return (pstate & 1u) != 0;
    }

    uint32_t daif_bits() const
    {
        return pstate & 0x3c0u;
    }

    struct WalkExtra {
        uint32_t attrs = 0;
        uint32_t sh = 0;
        bool read_ok = false;
        bool write_ok = false;
    };

    /* Internal flag carried in translate() fsc above the 6-bit AArch64 IFSC/DFSC
     * field to tell deliver_fault() that an unguarded fetch hit a GL-executable page
     * (QEMU ARMFault_GXF_Abort -> EXCP_GXF_ABORT). */
    static constexpr uint32_t kFscGxfAbortFlag = 1u << 16;

    struct SprrProt {
        bool read_ok = false;
        bool write_ok = false;
        bool exec_ok = false;
    };

    /* apple-virt.c:1119/1124/1125: the enable flag is SPRR_CONFIG_EL1 (C1_0, our vreg 7;
     * unified_perms makes EL0 share it) and the two permission words are
     * SPRR_UPERM_BR0_EL0 (C1_5, vreg 0) for EL0 and SPRR_UPERM_BR1_EL0 (C1_6, vreg 6) for
     * EL1 -- ptw.c:1033 picks sprr_el_br_el1[el][el] by the *access* EL. */
    bool sprr_enabled() const
    {
        return (gxf_regs[kVregSprrConfigEl1] & 1ULL) != 0;
    }

    uint64_t sprr_perm_table(bool el0) const
    {
        return gxf_regs[el0 ? kVregSprrConfig : kVregSprrStatus];
    }

    /* Decode a 4-bit SPRR entry per QEMU target/arm/ptw.c:pte_to_sprr_prot_is_guarded(). */
    static SprrProt sprr_decode_prot(uint64_t sprr_perm, unsigned sprr_idx, bool is_guarded)
    {
        const unsigned attr =
            static_cast<unsigned>((sprr_perm >> ((sprr_idx & 0xfu) * 4u)) & 0xfu);
        SprrProt prot{};
        if (is_guarded) {
            switch (attr >> 2) {
            case 0:
                break;
            case 1:
                prot.read_ok = true;
                prot.exec_ok = true;
                break;
            case 2:
                prot.read_ok = true;
                break;
            case 3:
                prot.read_ok = true;
                prot.write_ok = true;
                break;
            }
        } else {
            switch (attr & 3u) {
            case 0:
                break;
            case 1:
                prot.read_ok = ((attr >> 2) != 2u);
                prot.exec_ok = true;
                break;
            case 2:
                prot.read_ok = true;
                break;
            case 3:
                if ((attr >> 2) != 1u) {
                    /* No R/W in unguarded EL if RX in GXF. */
                    prot.read_ok = true;
                    prot.write_ok = true;
                }
                break;
            }
        }
        return prot;
    }

    void eval_stage1_perms(bool af, bool ap_readonly, bool ap_user, bool uxn, bool pxn, bool el0,
                           bool *read_ok, bool *write_ok, bool *exec_ok,
                           bool *gxf_exec_abort = nullptr) const
    {
        if (gxf_exec_abort != nullptr)
            *gxf_exec_abort = false;
        /* Temporary discriminator: with XLT_GL0_PERMISSIVE set, guarded EL0 skips the
         * AP/SPRR permission test (the walk still runs) so a run can tell a permission
         * semantics bug from a register/data divergence. */
        if (el0 && current_guarded() && gl0_permissive_) {
            *read_ok = af;
            *write_ok = af;
            *exec_ok = af;
            return;
        }
        if (sprr_enabled()) {
            const unsigned ap = ((ap_readonly ? 1u : 0u) << 1) | (ap_user ? 1u : 0u);
            const unsigned sprr_idx =
                ((ap << 2) | ((uxn ? 1u : 0u) << 1) | (pxn ? 1u : 0u)) & 0xfu;
            const uint64_t sprr_perm = sprr_perm_table(el0);
            const SprrProt sp = sprr_decode_prot(sprr_perm, sprr_idx, current_guarded());
            *read_ok = af && sp.read_ok;
            *write_ok = af && sp.write_ok;
            *exec_ok = af && sp.exec_ok;
            if (gxf_exec_abort != nullptr && af && !current_guarded() && !sp.exec_ok) {
                const SprrProt gl = sprr_decode_prot(sprr_perm, sprr_idx, true);
                *gxf_exec_abort = gl.exec_ok;
            }
            return;
        }
        /* AP[1] gates all EL0 accesses; AP[2] removes EL0 write permission.
         * PSTATE.PAN blocks EL1 data accesses to mappings that are accessible at
         * EL0 (AP[1] == 1), producing a permission fault.
         * In the EL1&0 regime a user-RW mapping is execute-never at EL1;
         * EL1 execution also honours PXN and EL0 execution honours UXN. */
        const bool user_rw = ap_user && !ap_readonly;
        const bool pan_denied = !el0 && (pstate & kPstatePan) != 0 && ap_user;
        *read_ok = af && (!el0 || ap_user) && !pan_denied;
        *write_ok = af && !ap_readonly && (!el0 || ap_user) && !pan_denied;
        const bool xn = el0 ? uxn : (pxn || user_rw);
        *exec_ok = af && !xn;
    }

    bool tlb_lookup(uint64_t va, bool write, bool execute, uint64_t *pa,
                    WalkExtra *extra = nullptr) const
    {
        const unsigned page_shift = granule_shift_for(((va >> 55) & 1u) != 0);
        const uint64_t page_mask = mask_width(page_shift);
        const TlbEntry &entry = tlb[(va >> page_shift) & 511];
        if (!entry.valid || entry.page_shift != page_shift ||
            entry.generation != generation || entry.va_page != (va & ~page_mask) ||
            entry.asid != asid_for_va(va))
            return false;
        const bool el0 = current_el() == 0;
        bool read_ok = false;
        bool write_ok = false;
        bool exec_ok = false;
        eval_stage1_perms(entry.af, entry.ap_readonly, entry.ap_user, entry.uxn, entry.pxn, el0,
                          &read_ok, &write_ok, &exec_ok);
        if (write && !write_ok)
            return false;
        if (execute && !exec_ok)
            return false;
        if (!write && !execute && !read_ok)
            return false;
        *pa = entry.pa_page | (va & page_mask);
        if (extra != nullptr) {
            extra->read_ok = read_ok;
            extra->write_ok = write_ok;
        }
        return true;
    }

    void tlb_store(uint64_t va, uint64_t pa, bool af, bool ap_readonly, bool ap_user, bool uxn,
                   bool pxn, unsigned page_shift)
    {
        const uint64_t page_mask = mask_width(page_shift);
        TlbEntry &entry = tlb[(va >> page_shift) & 511];
        entry.va_page = va & ~page_mask;
        entry.pa_page = pa & ~page_mask;
        entry.page_shift = static_cast<uint8_t>(page_shift);
        entry.af = af;
        entry.ap_readonly = ap_readonly;
        entry.ap_user = ap_user;
        entry.uxn = uxn;
        entry.pxn = pxn;
        entry.generation = generation;
        entry.asid = static_cast<uint16_t>(asid_for_va(entry.va_page));
        entry.valid = true;
    }

    /* The shared JitTlbState is referenced by an absolute symbol baked into every translated
     * block, so it cannot be swapped per vCPU. Instead every vCPU owns a private epoch namespace
     * (index << 40 | counter) and make_current() publishes the running vCPU's value: entries
     * filled by another vCPU can never match. */
    /* Low-half VAs use TTBR0's ASID (TCR.A1=0; A1=1 would use TTBR1's), high-half VAs
     * always use TTBR1's ASID. Kernel entries therefore survive a process switch: only
     * the low-half slots carry the user ASID. */
    uint64_t asid_for_va(uint64_t va) const
    {
        if (((va >> 55) & 1u) != 0)
            return (ttbr1 >> 48) & 0xffffULL;
        const uint64_t ttbr = (tcr & (1ULL << 22)) != 0 ? ttbr1 : ttbr0;
        return (ttbr >> 48) & 0xffffULL;
    }

    static uint64_t advance_soft_tlb_epoch_atomic(JitTlbState *stlb, unsigned cpu_idx)
    {
        const uint64_t prefix = static_cast<uint64_t>(cpu_idx & 0xffu) << 40;
        const uint64_t fresh_base = next_tlb_epoch() & kTlbBaseMask;
        const uint64_t fresh = prefix | (fresh_base << 4) | kSprrSlotRemote;
        auto bump_one = [&](uint64_t &field) -> uint64_t {
            uint64_t cur = __atomic_load_n(&field, __ATOMIC_ACQUIRE);
            for (;;) {
                if ((cur & (0xffULL << 40)) == prefix && ((cur >> 4) & kTlbBaseMask) >= fresh_base)
                    return cur;
                if (__atomic_compare_exchange_n(&field, &cur, fresh, false,
                                                __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
                    return fresh;
            }
        };
        const uint64_t lo = bump_one(stlb->tlb_epoch);
        (void)bump_one(stlb->tlb_epoch_hi);
        (void)bump_one(stlb->tlb_epoch_el0);
        (void)bump_one(stlb->tlb_epoch_el0_hi);
        return lo;
    }

    void reset_sprr_slots(bool for_el0)
    {
        SprrEpochSlot *slots = for_el0 ? sprr_slots_el0 : sprr_slots_el1;
        unsigned &count = for_el0 ? sprr_slots_el0_count : sprr_slots_el1_count;
        unsigned &cur_slot = for_el0 ? sprr_slot_el0 : sprr_slot_el1;
        const uint8_t flags = (sprr_enabled() ? 1u : 0u) |
                              ((for_el0 ? guarded_el0 : guarded) ? 2u : 0u);
        slots[0] = {sprr_perm_table(for_el0), flags};
        count = 1;
        cur_slot = 0;
    }

    void sync_sprr_slot(bool for_el0)
    {
        SprrEpochSlot *slots = for_el0 ? sprr_slots_el0 : sprr_slots_el1;
        unsigned &count = for_el0 ? sprr_slots_el0_count : sprr_slots_el1_count;
        unsigned &cur_slot = for_el0 ? sprr_slot_el0 : sprr_slot_el1;
        const uint64_t perm = sprr_perm_table(for_el0);
        const uint8_t flags = (sprr_enabled() ? 1u : 0u) |
                              ((for_el0 ? guarded_el0 : guarded) ? 2u : 0u);
        for (unsigned i = 0; i < count; ++i) {
            if (slots[i].perm == perm && slots[i].flags == flags) {
                if (cur_slot != i) {
                    cur_slot = i;
                    if (hwmmu_audit_enabled())
                        hwmmu_audit_sprr_switch(cpu_index >= 8u, for_el0);
                    publish_tlb_epoch();
                }
                return;
            }
        }
        if (count < kSprrSlotCap) {
            const unsigned idx = count++;
            slots[idx] = {perm, flags};
            cur_slot = idx;
            if (hwmmu_audit_enabled())
                hwmmu_audit_sprr_switch(cpu_index >= 8u, for_el0);
            publish_tlb_epoch();
            return;
        }
        /* >15 distinct SPRR views since last real TLBI: advance this EL's base epochs. */
        const uint64_t ep = next_tlb_epoch() & kTlbBaseMask;
        if (for_el0) {
            tlb_epoch_el0_local = ep;
            tlb_epoch_el0_hi_local = ep;
        } else {
            tlb_epoch_local = ep;
            tlb_epoch_hi_local = ep;
        }
        reset_sprr_slots(for_el0);
        publish_tlb_epoch();
        if (soft_tlb != nullptr)
            soft_tlb->tlb_flushes++;
    }

    void publish_tlb_epoch()
    {
        if (soft_tlb == nullptr)
            return;
        sync_active_sp_slot();
        const uint64_t prefix = static_cast<uint64_t>(cpu_index & 0xffu) << 40;
        if (tlb_epoch_local == 0)
            tlb_epoch_local = next_tlb_epoch() & kTlbBaseMask;
        if (tlb_epoch_hi_local == 0)
            tlb_epoch_hi_local = tlb_epoch_local;
        if (tlb_epoch_el0_local == 0)
            tlb_epoch_el0_local = tlb_epoch_local;
        if (tlb_epoch_el0_hi_local == 0)
            tlb_epoch_el0_hi_local = tlb_epoch_el0_local;
        if (sprr_slots_el1_count == 0)
            reset_sprr_slots(false);
        if (sprr_slots_el0_count == 0)
            reset_sprr_slots(true);
        auto pub_one = [&](uint64_t &field, uint64_t &local, unsigned slot) {
            const uint64_t slot_bits = static_cast<uint64_t>(slot) & 0xfULL;
            const uint64_t desired = prefix | ((local & kTlbBaseMask) << 4) | slot_bits;
            if (g_isolated_engines) {
                uint64_t cur = __atomic_load_n(&field, __ATOMIC_ACQUIRE);
                for (;;) {
                    if ((cur & (0xffULL << 40)) == prefix) {
                        const uint64_t cur_base = (cur >> 4) & kTlbBaseMask;
                        if (cur_base > (local & kTlbBaseMask)) {
                            local = cur_base;
                            const uint64_t adopted = prefix | (cur_base << 4) | slot_bits;
                            if (__atomic_compare_exchange_n(&field, &cur, adopted, false,
                                                            __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
                                break;
                            continue;
                        }
                    }
                    if (__atomic_compare_exchange_n(&field, &cur, desired, false,
                                                    __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
                        break;
                }
            } else {
                __atomic_store_n(&field, desired, __ATOMIC_RELEASE);
            }
        };
        pub_one(soft_tlb->tlb_epoch, tlb_epoch_local, sprr_slot_el1);
        pub_one(soft_tlb->tlb_epoch_hi, tlb_epoch_hi_local, sprr_slot_el1);
        pub_one(soft_tlb->tlb_epoch_el0, tlb_epoch_el0_local, sprr_slot_el0);
        pub_one(soft_tlb->tlb_epoch_el0_hi, tlb_epoch_el0_hi_local, sprr_slot_el0);
        /* Entries are tagged with their ASID so an address-space switch only has to
         * change this word instead of flushing the whole table. */
        soft_tlb->asid_shift = ((asid_for_va(0) & 0xffffULL) << kSoftTlbAsidShift);
        soft_tlb->asid_shift_hi = ((asid_for_va(~0ULL) & 0xffffULL) << kSoftTlbAsidShift);
    }

    void bump_tlb_epoch_lo()
    {
        const uint64_t ep = next_tlb_epoch() & kTlbBaseMask;
        tlb_epoch_local = ep;
        tlb_epoch_el0_local = ep;
        publish_tlb_epoch();
        if (soft_tlb != nullptr)
            soft_tlb->tlb_flushes++;
    }

    void bump_tlb_epoch_hi()
    {
        const uint64_t ep = next_tlb_epoch() & kTlbBaseMask;
        tlb_epoch_hi_local = ep;
        tlb_epoch_el0_hi_local = ep;
        publish_tlb_epoch();
        if (soft_tlb != nullptr)
            soft_tlb->tlb_flushes++;
    }

    void bump_tlb_epoch()
    {
        const uint64_t ep = next_tlb_epoch() & kTlbBaseMask;
        tlb_epoch_local = ep;
        tlb_epoch_hi_local = ep;
        tlb_epoch_el0_local = ep;
        tlb_epoch_el0_hi_local = ep;
        reset_sprr_slots(false);
        reset_sprr_slots(true);
        publish_tlb_epoch();
        if (soft_tlb != nullptr)
            soft_tlb->tlb_flushes++;
    }

    void enqueue_remote_tlbi_op(const RemoteTlbiOp &op)
    {
        std::lock_guard<std::mutex> lock(remote_tlbi_mu);
        if (op.kind == RemoteTlbiKind::kFull || remote_tlbi_overflow ||
            remote_tlbi_count >= kRemoteTlbiQueueCap) {
            remote_tlbi_overflow = true;
            remote_tlbi_count = 0;
        } else {
            remote_tlbi_q[remote_tlbi_count++] = op;
        }
        remote_tlbi_seq.fetch_add(1, std::memory_order_release);
        kick_remote_shadow();
    }

    /* Wake the owning vCPU out of KVM Ring-3 so its host loop drains the remote
     * TLBI/IC queue into shadow-invalidation commands before the guest continues. */
    void kick_remote_shadow()
    {
        if (hwmmu_vcpu != nullptr) {
            KvmVcpuCtrl *kc = hwmmu_vcpu->ctrl();
            __atomic_add_fetch(&kc->remote_kick_gen, 1u, __ATOMIC_SEQ_CST);
        }
    }

    void invalidate_remote_code_chain()
    {
        bump_chain_epoch();
        if (soft_tlb != nullptr)
            __atomic_fetch_add(&soft_tlb->code_gen, 1ULL, __ATOMIC_RELEASE);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void request_remote_tlbi()
    {
        RemoteTlbiOp op{};
        op.kind = RemoteTlbiKind::kFull;
        P2DBG(rpush_full);
        enqueue_remote_tlbi_op(op);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (soft_tlb != nullptr) {
            const unsigned cidx = cpu_index_atomic.load(std::memory_order_acquire);
            (void)advance_soft_tlb_epoch_atomic(soft_tlb, cidx);
            /* A data TLBI only retires translations; guest code bytes are invalidated by
             * IC (request_remote_ic sets ForceInvalidEpoch).  Keep the conservative code
             * digest bump but do not retire chained blocks across all vCPUs. */
            __atomic_fetch_add(&soft_tlb->code_gen, 1ULL, __ATOMIC_RELEASE);
        }
    }

    void request_remote_tlbi_va(uint64_t va, uint64_t asid, bool all_asids, unsigned page_shift)
    {
        if (page_shift < 12u || page_shift > 16u)
            page_shift = 12u;
        const uint64_t va_base = va & ~mask_width(page_shift);
        RemoteTlbiOp op{};
        op.kind = RemoteTlbiKind::kVa;
        op.all_asids = all_asids;
        op.page_shift = static_cast<uint8_t>(page_shift);
        op.a = va_base;
        op.b = asid;
        P2DBG(rpush_va);
        enqueue_remote_tlbi_op(op);
        /* Dekker pair with soft_tlb_fill(): publish remote_tlbi_seq before clearing slots. */
        std::atomic_thread_fence(std::memory_order_seq_cst);

        const unsigned subpages = 1u << (page_shift - 12u);
        for (unsigned sub = 0; sub < subpages; ++sub) {
            const uint64_t sub_va = va_base + (static_cast<uint64_t>(sub) << 12);
            if (soft_tlb != nullptr) {
                const uint64_t slot = (sub_va >> 12) & kSoftTlbMask;
                const uint64_t va_mask = sub_va & kSoftTlbVaMask;
                for (unsigned m = 0; m < 3u; ++m) {
                    JitTlbEntry &e = soft_tlb->tables[m][slot];
                    if ((__atomic_load_n(&e.tag_r, __ATOMIC_RELAXED) & kSoftTlbVaMask) == va_mask)
                        __atomic_store_n(&e.tag_r, kSoftTlbInvalid, __ATOMIC_RELEASE);
                    if ((__atomic_load_n(&e.tag_w, __ATOMIC_RELAXED) & kSoftTlbVaMask) == va_mask)
                        __atomic_store_n(&e.tag_w, kSoftTlbInvalid, __ATOMIC_RELEASE);
                }
            }
        }
        /* Code/chain invalidation happens on the owner vCPU in drop_p2_tlb_va() so that
         * pending_invalid_pages / pending_chain_inval_ranges and the chain registry are
         * only mutated by their owning thread. */
    }

    void request_remote_tlbi_asid(uint64_t asid)
    {
        RemoteTlbiOp op{};
        op.kind = RemoteTlbiKind::kAsid;
        op.all_asids = false;
        op.b = asid;
        P2DBG(rpush_asid);
        enqueue_remote_tlbi_op(op);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (soft_tlb != nullptr) {
            const unsigned cidx = cpu_index_atomic.load(std::memory_order_acquire);
            (void)advance_soft_tlb_epoch_atomic(soft_tlb, cidx);
        }
        if (soft_tlb != nullptr)
            __atomic_fetch_add(&soft_tlb->code_gen, 1ULL, __ATOMIC_RELEASE);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void request_remote_tlbi_range(uint64_t range_descriptor, uint64_t asid, bool all_asids)
    {
        const unsigned tg = static_cast<unsigned>((range_descriptor >> 46) & 3u);
        const unsigned shift = tg == 1u ? 12u : tg == 2u ? 14u : tg == 3u ? 16u : 0u;
        if (shift == 0u) {
            request_remote_tlbi();
            return;
        }
        const bool high_half = ((range_descriptor >> 36) & 1u) != 0u;
        const unsigned num = static_cast<unsigned>((range_descriptor >> 39) & 0x1fu);
        const unsigned scale = static_cast<unsigned>((range_descriptor >> 44) & 3u);
        uint64_t base = range_descriptor & 0x1fffffffffULL;
        if (high_half)
            base = static_cast<uint64_t>(static_cast<int64_t>(base << 27) >> 27);
        base <<= shift;
        const uint64_t length = static_cast<uint64_t>(num + 1u) << (5u * scale + 1u + shift);
        const uint64_t end = length > ~base ? ~0ULL : base + length;

        /* Ranges up to 256 KiB (64 4K subpages) invalidate selectively in place so peer
         * data SoftTLB entries and non-code JIT chains stay hot; larger ranges fall back
         * to an O(1) SoftTLB epoch bump. */
        if (length <= (64ULL << 12) && end > base) {
            RemoteTlbiOp op{};
            op.kind = RemoteTlbiKind::kRange;
            op.all_asids = all_asids;
            op.a = range_descriptor;
            op.b = asid;
            P2DBG(rpush_range);
            enqueue_remote_tlbi_op(op);
            std::atomic_thread_fence(std::memory_order_seq_cst);

            for (uint64_t sub_va = base; sub_va < end; sub_va += 4096ULL) {
                if (soft_tlb != nullptr) {
                    const uint64_t slot = (sub_va >> 12) & kSoftTlbMask;
                    const uint64_t va_mask = sub_va & kSoftTlbVaMask;
                    for (unsigned m = 0; m < 3u; ++m) {
                        JitTlbEntry &e = soft_tlb->tables[m][slot];
                        if ((__atomic_load_n(&e.tag_r, __ATOMIC_RELAXED) & kSoftTlbVaMask) == va_mask)
                            __atomic_store_n(&e.tag_r, kSoftTlbInvalid, __ATOMIC_RELEASE);
                        if ((__atomic_load_n(&e.tag_w, __ATOMIC_RELAXED) & kSoftTlbVaMask) == va_mask)
                            __atomic_store_n(&e.tag_w, kSoftTlbInvalid, __ATOMIC_RELEASE);
                    }
                }
                if (end - sub_va <= 4096ULL)
                    break;
            }
            /* Owner-side drop_p2_tlb_range() handles code/chain invalidation. */
            return;
        }
        /* Large range: keep the same eager code_gen/chain retirement as the local path
         * instead of falling back to a full chain-epoch broadcast.  The peer bumps its
         * SoftTLB epoch in drain_remote_tlbi(). */
        {
            RemoteTlbiOp op{};
            op.kind = RemoteTlbiKind::kRangeBig;
            op.all_asids = all_asids;
            op.a = range_descriptor;
            op.b = asid;
            P2DBG(rpush_range);
            enqueue_remote_tlbi_op(op);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (soft_tlb != nullptr) {
                const unsigned cidx = cpu_index_atomic.load(std::memory_order_acquire);
                (void)advance_soft_tlb_epoch_atomic(soft_tlb, cidx);
            }
            /* Owner-side drop_p2_tlb_range() performs the code/chain invalidation
             * once the target vCPU drains kRangeBig. */
        }
    }

    void request_remote_ic()
    {
        remote_ic_seq.fetch_add(1, std::memory_order_release);
        kick_remote_shadow();
        if (soft_tlb != nullptr)
            __atomic_fetch_add(&soft_tlb->code_gen, 1ULL, __ATOMIC_RELEASE);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void request_remote_ic_va(uint64_t va_page, uint64_t pa_page)
    {
        {
            std::lock_guard<std::mutex> lock(remote_ic_va_mu);
            if (!remote_ic_va_overflow) {
                if (remote_ic_va_count < kRemoteIcVaQueueCap) {
                    remote_ic_va_q[remote_ic_va_count++] = RemoteIcVaOp{va_page, pa_page};
                } else {
                    remote_ic_va_overflow = true;
                }
            }
        }
        remote_ic_va_seq.fetch_add(1, std::memory_order_release);
        kick_remote_shadow();
        if (soft_tlb != nullptr)
            __atomic_fetch_add(&soft_tlb->code_gen, 1ULL, __ATOMIC_RELEASE);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void drop_p2_tlb_va(uint64_t va_base, uint64_t asid, bool all_asids, unsigned page_shift)
    {
        P2DBG(drop_va);
        for (auto &entry : tlb) {
            if (!entry.valid)
                continue;
            if (!all_asids && entry.asid != static_cast<uint16_t>(asid))
                continue;
            const unsigned match_shift =
                entry.page_shift > page_shift ? entry.page_shift : page_shift;
            const uint64_t align_mask = ~mask_width(match_shift);
            if ((entry.va_page & align_mask) == (va_base & align_mask))
                entry.valid = false;
        }
        /* Validate the affected compiled pages against the current translation: only
         * pages whose VA->PA mapping actually changed need code/chain invalidation. */
        const unsigned pshift = (page_shift >= 12u && page_shift <= 16u) ? page_shift : 12u;
        std::vector<uint64_t> changed_pages;
        collect_changed_va_pages(va_base, va_base + (1ULL << pshift), asid, all_asids,
                                 changed_pages);
        if (!changed_pages.empty()) {
            bump_code_gen();
            P2DBG(codehit_chain);
            for (const uint64_t page : changed_pages) {
                invalidate_chain_va_range(page, page + 0x1000ULL);
                note_code_inval_page(page);
            }
        }
    }

    void drop_p2_tlb_asid(uint64_t asid)
    {
        P2DBG(drop_asid);
        if (!validate_asid_code_pages(asid))
            bump_asid_space(asid);
        drop_ttbr0_asid_base(asid);
        for (auto &entry : tlb) {
            if (entry.valid && entry.asid == static_cast<uint16_t>(asid))
                entry.valid = false;
        }
    }

    void drop_p2_tlb_range(uint64_t range_descriptor, uint64_t asid, bool all_asids)
    {
        P2DBG(drop_range);
        const unsigned tg = static_cast<unsigned>((range_descriptor >> 46) & 3u);
        const unsigned shift = tg == 1u ? 12u : tg == 2u ? 14u : tg == 3u ? 16u : 0u;
        if (shift == 0u) {
            generation++;
            clear_ttbr0_asid_base();
            return;
        }
        const bool high_half = ((range_descriptor >> 36) & 1u) != 0u;
        const unsigned num = static_cast<unsigned>((range_descriptor >> 39) & 0x1fu);
        const unsigned scale = static_cast<unsigned>((range_descriptor >> 44) & 3u);
        uint64_t base = range_descriptor & 0x1fffffffffULL;
        if (high_half)
            base = static_cast<uint64_t>(static_cast<int64_t>(base << 27) >> 27);
        base <<= shift;
        const uint64_t length = static_cast<uint64_t>(num + 1u) << (5u * scale + 1u + shift);
        const uint64_t end = length > ~base ? ~0ULL : base + length;
        for (auto &entry : tlb) {
            if (!entry.valid)
                continue;
            if (!all_asids && entry.asid != static_cast<uint16_t>(asid))
                continue;
            const uint64_t page = 1ULL << entry.page_shift;
            if (entry.va_page < end && base < entry.va_page + page)
                entry.valid = false;
        }
        if (end > base && (length <= (64ULL << 12) || remote_region_bloom_range_hit(base, end))) {
            std::vector<uint64_t> changed_pages;
            collect_changed_va_pages(base, end, asid, all_asids, changed_pages);
            if (!changed_pages.empty()) {
                bump_code_gen();
                P2DBG(codehit_chain);
                for (const uint64_t page : changed_pages) {
                    invalidate_chain_va_range(page, page + 0x1000ULL);
                    note_code_inval_page(page);
                }
            }
        }
    }

    void drain_remote_tlbi()
    {
        if (remote_tlbi_seq.load(std::memory_order_acquire) == applied_tlbi_seq)
            return;
        RemoteTlbiOp ops[kRemoteTlbiQueueCap];
        unsigned count = 0;
        bool overflow = false;
        uint64_t new_seq = applied_tlbi_seq;
        {
            std::lock_guard<std::mutex> lock(remote_tlbi_mu);
            count = remote_tlbi_count;
            overflow = remote_tlbi_overflow;
            for (unsigned i = 0; i < count; ++i)
                ops[i] = remote_tlbi_q[i];
            remote_tlbi_count = 0;
            remote_tlbi_overflow = false;
            new_seq = remote_tlbi_seq.load(std::memory_order_acquire);
        }
        applied_tlbi_seq = new_seq;
        P2DBG_ADD(rdrain_ops, count);
        if (overflow) {
            P2DBG(remote_ovf);
            if (hwmmu_vcpu != nullptr)
                hwmmu_vcpu->queue_tlbi_full();
            generation++;
            bump_all_space();
            clear_ttbr0_asid_base();
            if (soft_tlb != nullptr) {
                const unsigned cidx = cpu_index_atomic.load(std::memory_order_relaxed);
                const uint64_t ep = advance_soft_tlb_epoch_atomic(soft_tlb, cidx);
                const uint64_t base = (ep >> 4) & kTlbBaseMask;
                tlb_epoch_local = base;
                tlb_epoch_hi_local = base;
                tlb_epoch_el0_local = base;
                tlb_epoch_el0_hi_local = base;
                reset_sprr_slots(false);
                reset_sprr_slots(true);
                publish_tlb_epoch();
                soft_tlb->tlb_flushes++;
            }
            return;
        }
        for (unsigned i = 0; i < count; ++i) {
            const RemoteTlbiOp &op = ops[i];
            switch (op.kind) {
            case RemoteTlbiKind::kVa:
                drop_p2_tlb_va(op.a, op.b, op.all_asids, op.page_shift);
                if (hwmmu_vcpu != nullptr) {
                    const unsigned ps =
                        op.page_shift != 0u ? op.page_shift
                                            : granule_shift_for(((op.a >> 55) & 1ULL) != 0);
                    hwmmu_vcpu->queue_tlbi_va(op.a, ps, static_cast<uint16_t>(op.b & 0xffffu),
                                              op.all_asids);
                }
                if (soft_tlb != nullptr)
                    soft_tlb->tlb_selective++;
                break;
            case RemoteTlbiKind::kAsid:
                drop_p2_tlb_asid(op.b);
                if (hwmmu_vcpu != nullptr)
                    hwmmu_vcpu->queue_tlbi_asid(static_cast<uint16_t>(op.b & 0xffffu));
                if (soft_tlb != nullptr)
                    soft_tlb->tlb_selective++;
                break;
            case RemoteTlbiKind::kRange:
                drop_p2_tlb_range(op.a, op.b, op.all_asids);
                if (hwmmu_vcpu != nullptr) {
                    const unsigned tg = static_cast<unsigned>((op.a >> 46) & 3u);
                    const unsigned sh = tg == 1u ? 12u : tg == 2u ? 14u : tg == 3u ? 16u : 0u;
                    if (sh == 0u) {
                        hwmmu_vcpu->queue_tlbi_full();
                    } else {
                        const bool hh = ((op.a >> 36) & 1u) != 0u;
                        const unsigned num = static_cast<unsigned>((op.a >> 39) & 0x1fu);
                        const unsigned sc = static_cast<unsigned>((op.a >> 44) & 3u);
                        uint64_t bva = op.a & 0x1fffffffffULL;
                        if (hh)
                            bva = static_cast<uint64_t>(static_cast<int64_t>(bva << 27) >> 27);
                        bva <<= sh;
                        const uint64_t cnt = static_cast<uint64_t>(num + 1u) << (5u * sc + 1u);
                        if (cnt > 512u)
                            hwmmu_vcpu->queue_tlbi_full();
                        else
                            hwmmu_vcpu->queue_tlbi_range(bva, sh, static_cast<uint32_t>(cnt),
                                                         static_cast<uint16_t>(op.b & 0xffffu),
                                                         op.all_asids);
                    }
                }
                if (soft_tlb != nullptr)
                    soft_tlb->tlb_selective++;
                break;
            case RemoteTlbiKind::kRangeBig:
                drop_p2_tlb_range(op.a, op.b, op.all_asids);
                if (hwmmu_vcpu != nullptr)
                    hwmmu_vcpu->queue_tlbi_full();
                if (soft_tlb != nullptr)
                    bump_tlb_epoch();
                break;
            case RemoteTlbiKind::kFull:
            default:
                if (hwmmu_vcpu != nullptr)
                    hwmmu_vcpu->queue_tlbi_full();
                generation++;
                bump_all_space();
                clear_ttbr0_asid_base();
                if (soft_tlb != nullptr) {
                    const unsigned cidx = cpu_index_atomic.load(std::memory_order_relaxed);
                    const uint64_t ep = advance_soft_tlb_epoch_atomic(soft_tlb, cidx);
                    const uint64_t base = (ep >> 4) & kTlbBaseMask;
                    tlb_epoch_local = base;
                    tlb_epoch_hi_local = base;
                    tlb_epoch_el0_local = base;
                    tlb_epoch_el0_hi_local = base;
                    reset_sprr_slots(false);
                    reset_sprr_slots(true);
                    publish_tlb_epoch();
                    soft_tlb->tlb_flushes++;
                }
                break;
            }
        }
    }

    void drain_remote_ic()
    {
        if (remote_ic_va_seq.load(std::memory_order_acquire) != applied_ic_va_seq) {
            RemoteIcVaOp ops[kRemoteIcVaQueueCap];
            unsigned count = 0;
            bool overflow = false;
            uint64_t new_va_seq = applied_ic_va_seq;
            {
                std::lock_guard<std::mutex> lock(remote_ic_va_mu);
                count = remote_ic_va_count;
                overflow = remote_ic_va_overflow;
                for (unsigned i = 0; i < count; ++i)
                    ops[i] = remote_ic_va_q[i];
                remote_ic_va_count = 0;
                remote_ic_va_overflow = false;
                new_va_seq = remote_ic_va_seq.load(std::memory_order_acquire);
            }
            applied_ic_va_seq = new_va_seq;
            if (overflow) {
                (void)ic_iallu();
            } else {
                for (unsigned i = 0; i < count; ++i)
                    (void)ic_ivau_pages(ops[i].va_page, ops[i].pa_page);
            }
        }
        const uint64_t seq = remote_ic_seq.load(std::memory_order_acquire);
        if (seq == applied_ic_seq)
            return;
        applied_ic_seq = seq;
        (void)ic_iallu();
    }

    void sync_remote_invalidations()
    {
        const uint32_t kick_before =
            hwmmu_vcpu != nullptr
                ? __atomic_load_n(&hwmmu_vcpu->ctrl()->remote_kick_gen, __ATOMIC_SEQ_CST)
                : 0u;
        drain_remote_tlbi();
        drain_remote_ic();
        if (hwmmu_vcpu != nullptr)
            __atomic_store_n(&hwmmu_vcpu->ctrl()->remote_kick_ack, kick_before,
                             __ATOMIC_SEQ_CST);
    }

    /* Wait until every peer that is currently active in guest execution has drained
     * all broadcast TLB/IC invalidations queued before this call.  Peers acknowledge
     * inside sync_remote_invalidations(); inactive peers sync before their next KVM
     * entry, so they need not be waited on here. */
    void wait_remote_shadow_acks()
    {
        if (!g_isolated_engines || hwmmu_vcpu == nullptr)
            return;
        for (;;) {
            sync_remote_invalidations();
            bool pending = false;
            {
                std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
                for (P2Engine *peer : g_excl_engines) {
                    if (peer == g_engine)
                        continue;
                    hwmmu::KvmVcpu *pv = peer->hwmmu_vcpu();
                    if (pv == nullptr)
                        continue;
                    KvmVcpuCtrl *pc = pv->ctrl();
                    const uint32_t act =
                        __atomic_load_n(&pc->remote_active, __ATOMIC_SEQ_CST);
                    if (!act)
                        continue;
                    const uint32_t gen =
                        __atomic_load_n(&pc->remote_kick_gen, __ATOMIC_SEQ_CST);
                    const uint32_t ack =
                        __atomic_load_n(&pc->remote_kick_ack, __ATOMIC_SEQ_CST);
                    if (gen != ack) {
                        pending = true;
                        break;
                    }
                }
            }
            if (!pending)
                return;
            std::this_thread::yield();
        }
    }

    /* Drop every entry of one VA half (TTBR0 low / TTBR1 high). Used when a TTBR base
     * changes: the other half's translations (kernel text/data) stay cached. */
    void invalidate_tlb_half(bool high_half, bool all_asids, uint64_t asid)
    {
        P2DBG(drop_half);
        /* Chain epochs include the TTBR base (chain_space_token), so a base switch
         * already selects a distinct epoch without retiring the previous base's
         * cached blocks.  Only explicit TLB invalidations bump the space gens. */
        if (!high_half) {
            if (all_asids)
                clear_ttbr0_asid_base();
            else
                drop_ttbr0_asid_base(asid);
        }
        for (auto &entry : tlb) {
            if (!entry.valid || ((entry.va_page >> 63) != 0) != high_half)
                continue;
            if (all_asids || entry.asid == static_cast<uint16_t>(asid))
                entry.valid = false;
        }
        /* O(1) invalidation: only bump the affected half's epoch so TTBR0 churn keeps
         * TTBR1 kernel SoftTLB entries hot. */
        if (soft_tlb != nullptr) {
            if (high_half)
                bump_tlb_epoch_hi();
            else
                bump_tlb_epoch_lo();
        }
    }

    /* Decode a TLBI VA operand per Arm ARM / QEMU tlb-insns.c:
     * VA = sign_extend(operand[43:0]) << 12 (i.e. sextract64(operand << 12, 0, 56)). */
    static uint64_t decode_tlbi_va(uint64_t operand)
    {
        const uint64_t shifted = (operand & 0x00000fffffffffffULL) << 12;
        return (shifted & (1ULL << 55)) != 0 ? (shifted | 0xff00000000000000ULL) : shifted;
    }

    /* Stage 2A-1: drop only the slots whose (VA granule, ASID) matches. The SoftTLB epoch
     * is left alone so unrelated data entries survive, while chain_ep and code_gen only
     * advance when an affected VA subpage actually holds compiled code (exact set check). */
    void invalidate_tlb_va(uint64_t va, uint64_t asid, bool all_asids)
    {
        P2DBG(drop_va);
        if (hwmmu_audit_enabled())
            hwmmu_audit_tlbi(cpu_index >= 8u, 1u);
        if (hwmmu_vcpu != nullptr && !suppress_hwmmu_shadow_cmd)
            hwmmu_vcpu->queue_tlbi_va(va, granule_shift_for(((va >> 55) & 1ULL) != 0),
                                      static_cast<uint16_t>(asid & 0xffffu), all_asids);
        epoch.fetch_add(1, std::memory_order_release);
        const bool use_ttbr1 = ((va >> 55) & 1ULL) != 0;
        const unsigned page_shift = granule_shift_for(use_ttbr1);
        const uint64_t granule_mask = mask_width(page_shift);
        const uint64_t va_base = va & ~granule_mask;
        for (auto &entry : tlb) {
            if (!entry.valid)
                continue;
            if (!all_asids && entry.asid != static_cast<uint16_t>(asid))
                continue;
            const unsigned match_shift =
                entry.page_shift > page_shift ? entry.page_shift : page_shift;
            const uint64_t align_mask = ~mask_width(match_shift);
            if ((entry.va_page & align_mask) == (va_base & align_mask))
                entry.valid = false;
        }
        /* Clear every 4 KiB SoftTLB sub-slot covered by the granule (4 slots for 16 KiB,
         * 16 slots for 64 KiB, 1 slot for 4 KiB) and detect if any subpage holds compiled code. */
        const unsigned subpages = 1u << (page_shift - 12u);
        bool code_hit = false;
        for (unsigned sub = 0; sub < subpages; sub++) {
            const uint64_t sub_va = va_base + (static_cast<uint64_t>(sub) << 12);
            if (is_compiled_va_page(sub_va) && hwmmu_vcpu == nullptr)
                code_hit = true;
            if (soft_tlb == nullptr)
                continue;
            const uint64_t slot = (sub_va >> 12) & kSoftTlbMask;
            const uint64_t expect_va = sub_va & ~0xfffULL;
            for (unsigned m = 0; m < 3; m++) {
                JitTlbEntry &e = soft_tlb->tables[m][slot];
                auto drop = [&](uint64_t &tag) {
                    const uint64_t cur = __atomic_load_n(&tag, __ATOMIC_ACQUIRE);
                    if (cur == kSoftTlbInvalid)
                        return;
                    const uint64_t gen = __atomic_load_n(&e.gen, __ATOMIC_ACQUIRE);
                    if (cur != expect_va)
                        return;
                    if (!all_asids &&
                        (gen >> kSoftTlbAsidShift) != (asid & 0xffffULL))
                        return;
                    __atomic_store_n(&tag, kSoftTlbInvalid, __ATOMIC_RELEASE);
                    soft_tlb->tlb_selective++;
                };
                drop(e.tag_r);
                drop(e.tag_w);
            }
        }
        std::vector<uint64_t> changed_pages;
        if (hwmmu_vcpu != nullptr) {
            collect_changed_va_pages(va_base, va_base + (1ULL << page_shift), asid, all_asids,
                                     changed_pages);
            code_hit = !changed_pages.empty();
        }
        if (code_hit) {
            bump_code_gen();
            P2DBG(codehit_chain);
            if (!changed_pages.empty()) {
                for (const uint64_t page : changed_pages) {
                    invalidate_chain_va_range(page, page + 0x1000ULL);
                    note_code_inval_page(page);
                }
            } else {
                invalidate_chain_va_range(va_base, va_base + (1ULL << page_shift));
                note_code_inval_range(va_base, va_base + (1ULL << page_shift));
            }
        }
    }

    void invalidate_tlb_asid(uint64_t asid)
    {
        P2DBG(drop_asid);
        if (hwmmu_audit_enabled())
            hwmmu_audit_tlbi(cpu_index >= 8u, 2u);
        if (hwmmu_vcpu != nullptr && !suppress_hwmmu_shadow_cmd)
            hwmmu_vcpu->queue_tlbi_asid(static_cast<uint16_t>(asid & 0xffffu));
        if (!validate_asid_code_pages(asid))
            bump_asid_space(asid);
        drop_ttbr0_asid_base(asid);
        bool hit_hi = false;
        for (auto &entry : tlb) {
            if (entry.valid && entry.asid == static_cast<uint16_t>(asid)) {
                if ((entry.va_page >> 63) != 0)
                    hit_hi = true;
                entry.valid = false;
            }
        }
        if (soft_tlb != nullptr) {
            bump_tlb_epoch_lo();
            if (hit_hi || (asid_for_va(~0ULL) & 0xffffULL) == (asid & 0xffffULL))
                bump_tlb_epoch_hi();
        }
    }

    /* FEAT_TLBIRANGE: invalidate the window carried by a TLBI range descriptor.
     * TG[47:46] is 1/2/3 for 4K/16K/64K (0 reserved), SCALE[45:44] and NUM[43:39]
     * encode a length of (NUM+1) << (5*SCALE+1) granules, base[36:0] is shifted by
     * the encoded granule, and bit 36 says the base is a TTBR1 (negative) VA.  A
     * reserved granule has no architectural window, so fall back to the full flush
     * (a safe upper bound, like the other unrecognised TLBI forms). */
    void invalidate_tlb_range(uint64_t range_descriptor, uint64_t asid, bool all_asids)
    {
        P2DBG(drop_range);
        if (hwmmu_audit_enabled())
            hwmmu_audit_tlbi(cpu_index >= 8u, 3u);
        const unsigned tg = static_cast<unsigned>((range_descriptor >> 46) & 3u);
        const unsigned shift = tg == 1u ? 12u : tg == 2u ? 14u : tg == 3u ? 16u : 0u;
        if (shift == 0u) {
            invalidate_tlb();
            return;
        }
        const bool high_half = ((range_descriptor >> 36) & 1u) != 0u;
        const unsigned num = static_cast<unsigned>((range_descriptor >> 39) & 0x1fu);
        const unsigned scale = static_cast<unsigned>((range_descriptor >> 44) & 3u);
        uint64_t base = range_descriptor & 0x1fffffffffULL; /* bits 36:0 */
        if (high_half)
            base = static_cast<uint64_t>(static_cast<int64_t>(base << 27) >> 27); /* sext 36 */
        base <<= shift;
        if (hwmmu_vcpu != nullptr && !suppress_hwmmu_shadow_cmd) {
            const uint64_t cnt = static_cast<uint64_t>(num + 1u) << (5u * scale + 1u);
            if (cnt > 512u)
                hwmmu_vcpu->queue_tlbi_full();
            else
                hwmmu_vcpu->queue_tlbi_range(base, shift, static_cast<uint32_t>(cnt),
                                             static_cast<uint16_t>(asid & 0xffffu), all_asids);
        }
        epoch.fetch_add(1, std::memory_order_release);
        const uint64_t length = static_cast<uint64_t>(num + 1u) << (5u * scale + 1u + shift);
        const uint64_t end = length > ~base ? ~0ULL : base + length; /* saturate */
        for (auto &entry : tlb) {
            if (!entry.valid)
                continue;
            if (!all_asids && entry.asid != static_cast<uint16_t>(asid))
                continue;
            const uint64_t page = 1ULL << entry.page_shift;
            if (entry.va_page < end && base < entry.va_page + page)
                entry.valid = false;
        }
        /* Ranges up to 256 KiB (64 4K subpages) drop SoftTLB slots by direct index in O(pages)
         * and gate code_gen/chain_ep on compiled_va_pages so data-page RVAE1 never flushes
         * JIT chains or SHA-256 page digests. */
        if (length <= (64ULL << 12) && end > base) {
            bool code_hit = false;
            for (uint64_t sub_va = base; sub_va < end; sub_va += 4096ULL) {
                if (is_compiled_va_page(sub_va) && hwmmu_vcpu == nullptr)
                    code_hit = true;
                if (soft_tlb != nullptr) {
                    const uint64_t slot = (sub_va >> 12) & kSoftTlbMask;
                    const uint64_t expect_va = sub_va & ~0xfffULL;
                    for (unsigned m = 0; m < 3; m++) {
                        JitTlbEntry &e = soft_tlb->tables[m][slot];
                        auto drop = [&](uint64_t &tag) {
                            const uint64_t cur = __atomic_load_n(&tag, __ATOMIC_ACQUIRE);
                            if (cur == kSoftTlbInvalid)
                                return;
                            const uint64_t gen = __atomic_load_n(&e.gen, __ATOMIC_ACQUIRE);
                            if (cur != expect_va)
                                return;
                            if (!all_asids &&
                                (gen >> kSoftTlbAsidShift) != (asid & 0xffffULL))
                                return;
                            __atomic_store_n(&tag, kSoftTlbInvalid, __ATOMIC_RELEASE);
                            soft_tlb->tlb_selective++;
                        };
                        drop(e.tag_r);
                        drop(e.tag_w);
                    }
                }
                if (end - sub_va <= 4096ULL)
                    break;
            }
            std::vector<uint64_t> changed_pages;
            if (hwmmu_vcpu != nullptr) {
                collect_changed_va_pages(base, end, asid, all_asids, changed_pages);
                code_hit = !changed_pages.empty();
            }
            if (code_hit) {
                bump_code_gen();
                P2DBG(codehit_chain);
                if (!changed_pages.empty()) {
                    for (const uint64_t page : changed_pages) {
                        invalidate_chain_va_range(page, page + 0x1000ULL);
                        note_code_inval_page(page);
                    }
                } else {
                    invalidate_chain_va_range(base, end);
                    note_code_inval_range(base, end);
                }
            }
            return;
        }
        bool big_code_hit = false;
        std::vector<uint64_t> big_changed_pages;
        if (hwmmu_vcpu != nullptr) {
            if (remote_region_bloom_range_hit(base, end))
                collect_changed_va_pages(base, end, asid, all_asids, big_changed_pages);
            big_code_hit = !big_changed_pages.empty();
        } else {
            big_code_hit = remote_region_bloom_range_hit(base, end);
        }
        if (big_code_hit) {
            bump_code_gen();
            P2DBG(codehit_chain);
            if (!big_changed_pages.empty()) {
                for (const uint64_t page : big_changed_pages) {
                    invalidate_chain_va_range(page, page + 0x1000ULL);
                    note_code_inval_page(page);
                }
            } else {
                invalidate_chain_va_range(base, end);
                note_code_inval_range(base, end);
            }
        }
        if (soft_tlb != nullptr)
            bump_tlb_epoch();
    }

    /* Cross-vCPU TLBI-IS broadcast: in cooperative mode every vCPU lives in g_engines on
     * one host thread; in isolated multi-threaded mode (QEMU -smp N) every peer in
     * g_excl_engines receives a lock-free atomic remote TLBI invalidation so stale SoftTLB,
     * P2 TLB, and direct-chain entries can never survive a peer's pmap_remove/madvise/CoW. */
    void broadcast_remote_tlbi_peers()
    {
        std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
        for (P2Engine *peer : g_excl_engines) {
            if (peer != owner) {
                peer->request_remote_tlbi();
                remote_bcast_pending.store(true, std::memory_order_release);
            }
        }
    }

    void broadcast_remote_tlbi_va_peers(uint64_t va, uint64_t asid, bool all_asids,
                                        unsigned page_shift)
    {
        std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
        for (P2Engine *peer : g_excl_engines) {
            if (peer != owner) {
                peer->request_remote_tlbi_va(va, asid, all_asids, page_shift);
                remote_bcast_pending.store(true, std::memory_order_release);
            }
        }
    }

    void broadcast_remote_tlbi_asid_peers(uint64_t asid)
    {
        std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
        for (P2Engine *peer : g_excl_engines) {
            if (peer != owner) {
                peer->request_remote_tlbi_asid(asid);
                remote_bcast_pending.store(true, std::memory_order_release);
            }
        }
    }

    void broadcast_remote_tlbi_range_peers(uint64_t range_descriptor, uint64_t asid,
                                           bool all_asids)
    {
        std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
        for (P2Engine *peer : g_excl_engines) {
            if (peer != owner) {
                peer->request_remote_tlbi_range(range_descriptor, asid, all_asids);
                remote_bcast_pending.store(true, std::memory_order_release);
            }
        }
    }

    void broadcast_remote_ic_peers()
    {
        std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
        for (P2Engine *peer : g_excl_engines) {
            if (peer != owner) {
                peer->request_remote_ic();
                remote_bcast_pending.store(true, std::memory_order_release);
            }
        }
    }

    void broadcast_remote_ic_va_peers(uint64_t va_page, uint64_t pa_page)
    {
        std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
        for (P2Engine *peer : g_excl_engines) {
            if (peer == owner)
                continue;
            if (peer->remote_bloom_test(va_page) ||
                (pa_page != kNoInvalidPage && peer->remote_pa_bloom_test(pa_page))) {
                peer->request_remote_ic_va(va_page, pa_page);
                remote_bcast_pending.store(true, std::memory_order_release);
            }
        }
    }

    /* Decode a TLBI instruction. Only the single-VA/single-ASID/range forms are selective;
     * anything else (VMALLE1/ALLE1/OS variants, unknown encodings) keeps the conservative
     * full flush. */
    void tlbi_op(uint32_t raw)
    {
        const unsigned rt = raw & 0x1fu;
        const uint64_t operand = rt == 31u ? 0 : regs->x[rt];
        tlbi_op_operand(raw, operand);
    }

    void tlbi_op_operand(uint32_t raw, uint64_t operand)
    {
        const uint32_t op = raw & 0xffffffe0u;
        const uint64_t va = decode_tlbi_va(operand);
        const uint64_t asid = (operand >> 48) & 0xffffULL;
        switch (op) {
        case 0xd5088720: /* tlbi vae1, Xt */
        case 0xd50887a0: /* tlbi vale1, Xt */
            P2DBG(tlbi_va);
            invalidate_tlb_va(va, asid, false);
            return;
        case 0xd5088760: /* tlbi vaae1, Xt: every ASID */
        case 0xd50887e0: /* tlbi vaale1, Xt: every ASID */
            P2DBG(tlbi_va);
            invalidate_tlb_va(va, 0, true);
            return;
        case 0xd5088740: /* tlbi aside1, Xt: ASID = Xt<63:48> */
            P2DBG(tlbi_asid);
            invalidate_tlb_asid(asid);
            return;
        case 0xd5088320: /* tlbi vae1is */
        case 0xd50883a0: /* tlbi vale1is */
            P2DBG(tlbi_va);
            if (g_isolated_engines) {
                const unsigned ps = granule_shift_for(((va >> 55) & 1ULL) != 0);
                invalidate_tlb_va(va, asid, false);
                broadcast_remote_tlbi_va_peers(va, asid, false, ps);
            } else {
                for_each_engine([&](P2Engine *e) { e->tlbi_va(va, asid, false); });
            }
            return;
        case 0xd5088360: /* tlbi vaae1is */
        case 0xd50883e0: /* tlbi vaale1is */
            P2DBG(tlbi_va);
            if (g_isolated_engines) {
                const unsigned ps = granule_shift_for(((va >> 55) & 1ULL) != 0);
                invalidate_tlb_va(va, 0, true);
                broadcast_remote_tlbi_va_peers(va, 0, true, ps);
            } else {
                for_each_engine([&](P2Engine *e) { e->tlbi_va(va, 0, true); });
            }
            return;
        case 0xd5088340: /* tlbi aside1is */
            P2DBG(tlbi_asid);
            if (g_isolated_engines) {
                invalidate_tlb_asid(asid);
                broadcast_remote_tlbi_asid_peers(asid);
            } else {
                for_each_engine([&](P2Engine *e) { e->tlbi_asid(asid); });
            }
            return;
        /* FEAT_TLBIRANGE: range by VA.  The register holds a range descriptor, not
         * an address.  QEMU handles RVAE1/RVAAE1/RVALE1/RVAALE1 identically ("we
         * don't support flush-for-specific-ASID-only or flush-last-level-only"),
         * so all four use the ASID-agnostic window. */
        case 0xd5088620: /* tlbi rvae1, Xt */
        case 0xd5088660: /* tlbi rvaae1, Xt */
        case 0xd50886a0: /* tlbi rvale1, Xt */
        case 0xd50886e0: /* tlbi rvaale1, Xt */
            P2DBG(tlbi_range);
            invalidate_tlb_range(operand, 0, true);
            return;
        case 0xd5088220: /* tlbi rvae1is, Xt */
        case 0xd5088260: /* tlbi rvaae1is, Xt */
        case 0xd50882a0: /* tlbi rvale1is, Xt */
        case 0xd50882e0: /* tlbi rvaale1is, Xt */
            P2DBG(tlbi_range);
            if (g_isolated_engines) {
                invalidate_tlb_range(operand, 0, true);
                broadcast_remote_tlbi_range_peers(operand, 0, true);
            } else {
                for_each_engine([&](P2Engine *e) { e->tlbi_range(operand, 0, true); });
            }
            return;
        case 0xd5088700: /* tlbi vmalle1 */
            P2DBG(tlbi_vmalle1);
            invalidate_tlb();
            return;
        case 0xd5088300: /* tlbi vmalle1is */
            P2DBG(tlbi_vmalle1is);
            if (g_isolated_engines) {
                invalidate_tlb();
                broadcast_remote_tlbi_peers();
            } else {
                for_each_engine([](P2Engine *e) { e->tlbi(); });
            }
            return;
        default:
            /* ALLE1/VAMALLE1/OS variants and anything the decoder cannot classify. */
            P2DBG(tlbi_default);
            if (g_isolated_engines) {
                invalidate_tlb();
                broadcast_remote_tlbi_peers();
            } else {
                for_each_engine([](P2Engine *e) { e->tlbi(); });
            }
            return;
        }
    }

    /* M1.22b: a TLBI is the guest's statement that translations (and therefore possibly the
     * code bytes those translations pointed at) changed.  Bumping code_gen makes the JIT
     * dispatcher flush its direct-chain table and persistent-cache page digests; the block
     * cache itself is re-keyed by the code fingerprint computed from the translated PA. */
    void bump_code_gen()
    {
        if (soft_tlb != nullptr)
            __atomic_fetch_add(&soft_tlb->code_gen, 1ULL, __ATOMIC_RELEASE);
    }

    /* SPRR permission words only change the permission view of existing translations.
     * P2's internal 512-entry tlb[] stores raw PTE bits and re-evaluates eval_stage1_perms()
     * dynamically on every lookup, so it stays completely valid. For SoftTLB, select the
     * per-EL SPRR slot (0..14) so ping-ponging between the 3 XNU SPRR permission tables
     * keeps all cached SoftTLB entries hot without epoch flushes or PTWs. */
    void invalidate_tlb_perms(int vreg = -1)
    {
        if (vreg == kVregSprrConfig) {
            sync_sprr_slot(true);
        } else if (vreg == kVregSprrStatus) {
            sync_sprr_slot(false);
        } else {
            sync_sprr_slot(false);
            sync_sprr_slot(true);
        }
    }

    void invalidate_tlb()
    {
        if (hwmmu_audit_enabled())
            hwmmu_audit_tlbi(cpu_index >= 8u, 0u);
        if (hwmmu_vcpu != nullptr && !suppress_hwmmu_shadow_cmd)
            hwmmu_vcpu->queue_tlbi_full();
        bump_code_gen();
        generation++;
        /* Full local TLBI: retire every chain space token as well.  Remote kFull
         * drains already call bump_all_space(); the issuer must do the same so host
         * chain entries for this vCPU are not kept across a full shootdown. */
        bump_all_space();
        /* Data-only TLBI: shadow/SoftTLB translations are retired above; chained code
         * blocks stay valid unless the guest also invalidates instruction caches. */
        clear_ttbr0_asid_base();
        for (auto &entry : tlb)
            entry.valid = false;
        if (soft_tlb != nullptr) {
            /* O(1) flush of this vCPU's Inline SoftTLB: only its epoch namespace advances. */
            bump_tlb_epoch();
        }
    }

    void soft_tlb_fill(uint64_t va, uint64_t pa, bool can_r, bool can_w)
    {
        /* RAM may be described by the region table alone (ram == nullptr). */
        if (soft_tlb == nullptr || host == nullptr)
            return;
        const uint8_t mode = mmu_mode();
        if (mode < 1 || mode > 3)
            return;
        const uint64_t pa_page = pa & ~0xfffULL;
        /* Only cache pages that live in a host-backed RAM region; MMIO/GIC/pflash always
         * take the slow path so device side-effects are preserved.  The region table (M1.4a)
         * must be consulted, not just the legacy single window: an accel embedding typically
         * boots from a small firmware region while DRAM sits elsewhere, and the legacy window
         * then only covers firmware addresses. */
        const uint8_t *pa_host = nullptr;
        if (!ram_window_ptr(pa_page, static_cast<unsigned>(kPageSize), &pa_host))
            return;
        const uint64_t canon_va = untag_va(va, false);
        const uint64_t sext48 = static_cast<uint64_t>(static_cast<int64_t>(canon_va << 16) >> 16);
        if (canon_va != sext48)
            return;
        const uint64_t va_page = canon_va & ~0xfffULL;
        /* A 52-bit-VA (LVA) guest leaves no room for the ASID above the page number. */
        if (va_bits_for(((canon_va >> 55) & 1u) != 0) > kSoftTlbVaBits)
            return;
        const uint64_t asid_bits = (asid_for_va(va_page) & 0xffffULL) << kSoftTlbAsidShift;
        const intptr_t addend = reinterpret_cast<intptr_t>(pa_host) -
                                static_cast<intptr_t>(va_page);
        JitTlbEntry &e = soft_tlb->tables[mode - 1][(va_page >> 12) & kSoftTlbMask];
        const uint64_t va_tag = va_page;
        /* M1.17: a read-only window must never publish a writable SoftTLB entry, otherwise
         * the JIT's fast path would store straight into ROM bytes and bypass the device. */
        /* If a peer sent a remote TLBI while we were translating, drain and skip caching
         * so a walk that observed a pre-TLBI PTE can never be published into SoftTLB. */
        const uint64_t fill_seq = applied_tlbi_seq;
        if (remote_tlbi_seq.load(std::memory_order_acquire) != fill_seq) {
            drain_remote_tlbi();
            return;
        }
        const bool use_ttbr1 = ((canon_va >> 55) & 1u) != 0;
        const uint64_t *ep_field =
            (mode == 3) ? (use_ttbr1 ? &soft_tlb->tlb_epoch_el0_hi : &soft_tlb->tlb_epoch_el0)
                        : (use_ttbr1 ? &soft_tlb->tlb_epoch_hi : &soft_tlb->tlb_epoch);
        const uint64_t ep = __atomic_load_n(ep_field, __ATOMIC_ACQUIRE);
        const bool writable = can_w && !ram_readonly(pa_page, static_cast<unsigned>(kPageSize));
        const uint64_t tr = can_r ? va_tag : kSoftTlbInvalid;
        const uint64_t tw = writable ? va_tag : kSoftTlbInvalid;
        const uint64_t new_gen = ep | asid_bits;
        if (e.tag_r == tr && e.tag_w == tw &&
            e.addend == static_cast<int64_t>(addend) && e.gen == new_gen)
            return;
        __atomic_store_n(&e.tag_r, kSoftTlbInvalid, __ATOMIC_RELEASE);
        __atomic_store_n(&e.tag_w, kSoftTlbInvalid, __ATOMIC_RELEASE);
        e.addend = static_cast<int64_t>(addend);
        e.gen = new_gen;
        __atomic_store_n(&e.tag_r, tr, __ATOMIC_RELEASE);
        __atomic_store_n(&e.tag_w, tw, __ATOMIC_RELEASE);
        /* Dekker pair with request_remote_tlbi_*: if a peer broadcast arrived after
         * fill_seq and before our tag store, drop the entry immediately. */
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (remote_tlbi_seq.load(std::memory_order_acquire) != fill_seq) {
            __atomic_store_n(&e.tag_r, kSoftTlbInvalid, __ATOMIC_RELEASE);
            __atomic_store_n(&e.tag_w, kSoftTlbInvalid, __ATOMIC_RELEASE);
            drain_remote_tlbi();
            return;
        }
        soft_tlb->tlb_fills++;
        if (hwmmu_audit_enabled())
            hwmmu_audit_soft_tlb_fill(cpu_index >= 8u);
    }

    unsigned va_bits_for(bool use_ttbr1) const
    {
        const unsigned tsz = static_cast<unsigned>((tcr >> (use_ttbr1 ? 16 : 0)) & 0x3f);
        return 64 - tsz;
    }

    /* TCR_EL1.TG0 selects the granule for TTBR0 walks and TG1 for TTBR1 walks.  The two
     * fields are encoded differently (see kGranule4KShift): TG0 is 0=4K, 1=64K, 2=16K and
     * TG1 is 1=16K, 2=4K, 3=64K, so a `tg == 2` test is only correct for the low half.
     * Reserved encodings keep the legacy 4 KiB behaviour. */
    unsigned granule_shift_for(bool use_ttbr1) const
    {
        const unsigned tg = static_cast<unsigned>((tcr >> (use_ttbr1 ? 30 : 14)) & 3u);
        if (use_ttbr1) {
            if (tg == 1u)
                return kGranule16KShift;
            if (tg == 3u)
                return kGranule64KShift;
            return kGranule4KShift; /* 0b10 = 4 KiB, 0b00 reserved */
        }
        if (tg == 2u)
            return kGranule16KShift;
        if (tg == 1u)
            return kGranule64KShift;
        return kGranule4KShift;
    }

    static unsigned index_bits_for(unsigned page_shift)
    {
        return page_shift - 3u;
    }

    /* VA bits consumed by the index of `level` when the walk covers up to `index_bits`
     * per level and level 3 maps one granule page: L3 covers [page_shift + index_bits),
     * each earlier level adds index_bits. */
    static unsigned level_shift(unsigned page_shift, unsigned index_bits, int level)
    {
        return page_shift + index_bits * static_cast<unsigned>(3 - level);
    }

    /* The starting level is the first level whose span covers the VA. In the Arm ARM this
     * is level = 4 - RoundUp((va_bits - grainsize) / index_bits), which simplifies to
     * 4 - (va_bits - 4) / index_bits for both granules (QEMU's ptw.c uses the same form). */
    static int start_level(unsigned va_bits, unsigned index_bits)
    {
        if (va_bits <= 4u)
            return 3;
        const unsigned levels = (va_bits - 4u) / index_bits;
        return levels >= 4u ? 0 : static_cast<int>(4u - levels);
    }

    /* Alignment of the *root* translation table.  The table only has enough
     * entries to cover va_bits at the starting level, so it can be smaller
     * than one granule page and the TTBR base is only aligned to the table
     * size.  XNU's __ARM64_PMAP_SUBPAGE_L1__ 4K/38-bit geometry has 256 root
     * entries (2 KiB), which is regularly placed at page offset 0x800; the
     * hardware (and TCG's ptw.c) masks the TTBR base with the table size,
     * not with the 4 KiB granule.  Rounding down to 4 KiB picks up the other
     * half of the page and walks the wrong table.  For the same reason a
     * full 48-bit 16 KiB root only has two entries and is 16-byte aligned. */
    static uint64_t root_table_base(unsigned va_bits, int first, unsigned index_bits)
    {
        /* 8 bytes per entry: the table occupies index_bits * (4 - first) fewer VA bits
         * than a full page table, so masking that many low address bits gives the
         * table-size alignment (the same `va_bits - stride * (4 - level)` mask QEMU
         * applies in get_phys_addr_lpae()). */
        const unsigned first_bits = index_bits * static_cast<unsigned>(4 - first);
        const unsigned bits = va_bits > first_bits ? va_bits - first_bits : 0;
        /* TTBR only holds a 48-bit base; clear the ASID and other high bits
         * before rounding down to the table alignment. */
        const uint64_t base_mask = 0x0000ffffffffffffULL;
        if (bits >= 48u)
            return base_mask;
        return base_mask & ~((1ULL << bits) - 1ULL);
    }

    /* A single device/MMIO access must not cross the translation granule of the VA it
     * starts in: the wide path keeps a register access as one transaction, and a crossing
     * access is split into per-byte translations. The granule is per VA half, so this
     * cannot be a compile-time page size. */
    /* ARMv8 Top Byte Ignored (TBI0/TBI1, TCR_EL1 bits 37/38) and Data-only TBI
     * (TBID0/TBID1, TCR_EL1 bits 51/52).  When active, VA bits [63:56] are ignored
     * during translation and sign-extended from bit 55 (FAR_EL1 still preserves the
     * original tagged VA on a fault). */
    bool tbi_enabled(bool use_ttbr1, bool execute) const
    {
        const bool tbi = ((tcr >> (use_ttbr1 ? 38 : 37)) & 1u) != 0;
        if (!tbi)
            return false;
        const bool tbid = ((tcr >> (use_ttbr1 ? 52 : 51)) & 1u) != 0;
        return !(execute && tbid);
    }

    uint64_t untag_va(uint64_t va, bool execute) const
    {
        const bool use_ttbr1 = ((va >> 55) & 1u) != 0;
        if (!tbi_enabled(use_ttbr1, execute))
            return va;
        return use_ttbr1 ? (va | 0xff00000000000000ULL) : (va & 0x00ffffffffffffffULL);
    }

    bool access_span_ok(uint64_t address, unsigned size) const
    {
        const uint64_t page_mask = mask_width(granule_shift_for(((address >> 55) & 1u) != 0));
        /* 16 covers the 16-byte CASP pair; single-copy atomicity is then enforced by the
         * host atomic itself, and a 16-byte span still must not cross the granule. */
        return size <= 16 && (address & page_mask) + size <= page_mask + 1;
    }

    bool translate(uint64_t va, bool write, bool execute, uint64_t *pa, uint32_t *fsc,
                   int el0_override = -1, WalkExtra *extra = nullptr, bool allow_tlb = true)
    {
        if ((sctlr & 1) == 0) {
            *pa = va;
            *fsc = 0;
            if (extra != nullptr) {
                extra->attrs = 0;
                extra->sh = 0;
                extra->read_ok = true;
                extra->write_ok = true;
            }
            return true;
        }
        /* QEMU get_phys_addr_lpae() / aa64_va_parameters() validate the TCR before it
         * reads any descriptor (target/arm/ptw.c, helper.c):
         *  - the range is selected with VA bit 55 (not bit 63);
         *  - TxSZ is clamped to the implemented range for the granule and out-of-range
         *    values (tsz_oob) are a level 0 translation fault;
         *  - the bits above the VA size must sign-extend the select bit (gap);
         *  - EPD0/EPD1 disable the walk (and E0PD0/E0PD1 do so for EL0): level 0 fault;
         *  - a TTBR base above the output address size is an address size fault.
         * The SEP's SEPOS TCR (T0SZ=28, TG0=16K, EPD0=1; T1SZ=32, TG1=16K, E0PD1=1)
         * hits the EPD0 case: QEMU reports ESR 0x86000004 for VA 0x6004830 while xlt
         * used to ignore EPD and walk TTBR0=0, faulting at level 2. */
        const bool use_ttbr1 = ((va >> 55) & 1u) != 0;
        const uint64_t tva = untag_va(va, execute);
        const unsigned page_shift = granule_shift_for(use_ttbr1);
        const unsigned raw_tsz = static_cast<unsigned>((tcr >> (use_ttbr1 ? 16 : 0)) & 0x3f);
        /* apple-gxf (max) has FEAT_TTST and FEAT_LVA but no stage-1 LPA2: 16K/4K
         * clamp TxSZ to 16..48, 64K to 12..47. */
        const unsigned min_tsz = page_shift == kGranule64KShift ? 12u : 16u;
        const unsigned max_tsz = page_shift == kGranule64KShift ? 47u : 48u;
        const bool tsz_oob = raw_tsz < min_tsz || raw_tsz > max_tsz;
        const unsigned tsz = raw_tsz < min_tsz ? min_tsz : (raw_tsz > max_tsz ? max_tsz : raw_tsz);
        const bool epd = ((tcr >> (use_ttbr1 ? 23 : 7)) & 1u) != 0;
        const bool e0pd = ((tcr >> (use_ttbr1 ? 56 : 55)) & 1u) != 0;
        const bool el0_tcr = el0_override >= 0 ? el0_override != 0 : current_el() == 0;
        /* E0PD is evaluated per EL in QEMU (aa64_va_parameters takes the caller's EL and
         * an EL1-filled TLB entry is never reused by EL0, which has its own mmu_idx), so
         * the EL0 gate has to run before the single shared TLB lookup below. */
        if (e0pd && el0_tcr) {
            *fsc = 0x04; /* translation fault, level 0 */
            return false;
        }
        drain_remote_tlbi();
        const uint64_t walk_seq = applied_tlbi_seq;
        if (allow_tlb && tlb_lookup(tva, write, execute, pa, extra))
            return true;

        ptw_walk_count++;
        if (soft_tlb != nullptr)
            soft_tlb->ptw_walks++;

        if (tsz_oob || epd) {
            *fsc = 0x04; /* translation fault, level 0; no descriptor is read */
            return false;
        }
        const unsigned va_bits = 64u - tsz;
        /* QEMU: top_bits = sextract64(va, inputsize, addrsize - inputsize); -top_bits
         * must equal select.  tva already sign-extends bits [63:56] from bit 55 when
         * TBI is enabled (addrsize=56), so checking (tva >> va_bits) covers both TBI
         * and non-TBI uniformly. */
        if (va_bits < 64u && (tva >> va_bits) != (use_ttbr1 ? mask_width(64u - va_bits) : 0ULL)) {
            *fsc = 0x04; /* translation fault, level 0 (VA in the gap) */
            return false;
        }
        /* Effective output size: min(PARANGE=6, TCR.IPS) through pamax_map, capped at
         * 48 unless the granule is 64K (TCR.DS is RES0 without stage-1 LPA2). */
        static const unsigned kPamax[7] = {32, 36, 40, 42, 44, 48, 52};
        const unsigned ips = static_cast<unsigned>((tcr >> 32) & 7u);
        unsigned outputsize = kPamax[ips > 6u ? 6u : ips];
        if (page_shift != kGranule64KShift && outputsize > 48u)
            outputsize = 48u;
        uint64_t table = (use_ttbr1 ? ttbr1 : ttbr0) & 0x0000ffffffffffffULL;
        if (outputsize < 48u && (table >> outputsize) != 0u) {
            *fsc = 0x00; /* address size fault, level 0 */
            return false;
        }
        const unsigned index_bits = index_bits_for(page_shift);
        const uint64_t page_mask = mask_width(page_shift);
        const int first = start_level(va_bits, index_bits);
        table &= root_table_base(va_bits, first, index_bits);
        uint32_t fault = 0;
        bool valid = false;
        int valid_level = 3;
        bool valid_is_block = false;
        uint64_t result = 0;
        bool read_ok = true;
        bool write_ok = true;
        bool exec_ok = true;

        for (int level = first; level <= 3; level++) {
            const unsigned shift = level_shift(page_shift, index_bits, level);
            unsigned walk_index_bits = index_bits;
            if (level == first && va_bits < shift + index_bits)
                walk_index_bits = va_bits > shift ? va_bits - shift : 0;
            const uint64_t index = (tva >> shift) & mask_width(walk_index_bits);
            uint64_t desc = 0;
            if (!read_phys_u64_atomic(table + index * 8, &desc)) {
                fault = 0x04 + static_cast<uint32_t>(level);
                break;
            }

            if ((desc & 1) == 0) {
                fault = 0x04 + static_cast<uint32_t>(level);
                break;
            }
            const bool is_block = (desc & 3) == 1;
            const bool is_table = (desc & 3) == 3;
            /* Blocks: 4 KiB allows L1 (1 GiB) and L2 (2 MiB); 16 KiB and 64 KiB allow only
             * L2 (32 MiB / 512 MiB) unless TCR_EL1.DS widens the output address to 52
             * bits, which is what makes an L1 block legal.  Reserved block levels are a
             * translation fault, like QEMU's lpae_block_desc_valid(). */
            const bool block_allowed =
                page_shift == kGranule4KShift
                    ? (level == 1 || level == 2)
                    : (level == 2 || (level == 1 && (tcr & kTcrDs) != 0));
            if (level == 3) {
                if (!is_table) {
                    fault = 0x04 + static_cast<uint32_t>(level);
                    break;
                }
                result = (desc & 0x0000ffffffffffffULL & ~page_mask) | (tva & page_mask);
                valid = true;
                valid_level = level;
                valid_is_block = false;
            } else if (is_block && block_allowed) {
                const unsigned block_bits = shift;
                const uint64_t block_mask = mask_width(block_bits);
                result = (desc & 0x0000ffffffffffffULL & ~block_mask) | (tva & block_mask);
                valid = true;
                valid_level = level;
                valid_is_block = true;
            } else if (!is_table) {
                fault = 0x04 + static_cast<uint32_t>(level);
                break;
            }

            if (valid) {
                const bool af = (desc & (1ULL << 10)) != 0;
                const bool ap_readonly = (desc & (1ULL << 7)) != 0;
                const bool ap_user = (desc & (1ULL << 6)) != 0;
                const bool uxn = (desc & (1ULL << 54)) != 0;
                const bool pxn = (desc & (1ULL << 53)) != 0;
                const bool el0 = el0_override >= 0 ? el0_override != 0 : current_el() == 0;
                /* SPRR (when enabled) replaces the AP/XN-derived permissions, so the raw
                 * PTE bits go into the TLB and tlb_lookup() re-evaluates them. */
                bool gxf_exec_abort = false;
                eval_stage1_perms(af, ap_readonly, ap_user, uxn, pxn, el0,
                                  &read_ok, &write_ok, &exec_ok, &gxf_exec_abort);
                if (!af) {
                    /* Access Flag fault (Arm ARM D8.2.3): L1=0x09, L2=0x0a, L3=0x0b. */
                    fault = 0x08 + static_cast<uint32_t>(level);
                    valid = false;
                } else if (execute && !exec_ok) {
                    fault = (gxf_exec_abort ? kFscGxfAbortFlag : 0u) |
                            (0x0cu + static_cast<uint32_t>(level));
                    valid = false;
                } else if (write && !write_ok) {
                    fault = 0x0c + static_cast<uint32_t>(level);
                    valid = false;
                } else if (!write && !execute && !read_ok) {
                    fault = 0x0c + static_cast<uint32_t>(level);
                    valid = false;
                }
                if (valid) {
                    if (remote_tlbi_seq.load(std::memory_order_acquire) == walk_seq)
                        tlb_store(tva, result, af, ap_readonly, ap_user, uxn, pxn, page_shift);
                    if (extra != nullptr) {
                        const unsigned attrindx = static_cast<unsigned>((desc >> 2) & 7u);
                        extra->attrs = static_cast<uint32_t>((mair >> (8u * attrindx)) & 0xffu);
                        extra->sh = static_cast<uint32_t>((desc >> 8) & 3u);
                        extra->read_ok = read_ok;
                        extra->write_ok = write_ok;
                    }
                }
                break;
            }
            /* Table descriptors carry the next level's base; low output-address
             * bits below the granule are RES0 for the selected granule. */
            table = desc & 0x0000ffffffffffffULL & ~page_mask;
        }

        if (!valid) {
            *fsc = fault != 0 ? fault : 0x04;
            return false;
        }
        if (hwmmu_audit_enabled()) {
            hwmmu_audit_translate_ok(cpu_index, cpu_index >= 8u, va, tva, page_shift, valid_level,
                                     valid_is_block, execute, write, va_bits, sprr_enabled(),
                                     current_guarded());
        }
        *pa = result;
        *fsc = 0;
        return true;
    }

    uint32_t pack_spsr() const
    {
        return (regs->nzcv & 0xf0000000u) | (pstate & kPstateMask);
    }

    /* QEMU take_aarch64_exception / gxf_genter_fast(): entering an exception (or the
     * guarded world) masks DAIF, switches to the target mode (base = 0x3c5 for EL1h),
     * inherits PSTATE.PAN and sets it when SCTLR_EL1.SPAN == 0, and derives
     * PSTATE.SSBS from SCTLR_EL1.DSSBS (bit 44, FEAT_SSBS).  The pstate_write of the
     * exception entry has no NZCV bits, so the interrupted NZCV lives only in the
     * saved SPSR and the handler starts with NZCV == 0. */
    void enter_exception_pstate(uint32_t base, uint64_t entry_sctlr)
    {
        const uint32_t old = pstate;
        pstate = base;
        pstate |= old & kPstatePan;
        if ((entry_sctlr & (1ULL << 23)) == 0) /* SCTLR_EL1.SPAN */
            pstate |= kPstatePan;
        pstate &= ~kPstateSsbs;
        if (entry_sctlr & (1ULL << 44)) /* SCTLR_EL1.DSSBS */
            pstate |= kPstateSsbs;
        regs->nzcv = 0;
    }

    void save_active_sp()
    {
        if (uses_sp_elx()) {
            if (guarded)
                gxf_regs[kVregSpGl11] = regs->sp;
            else
                sp_el1 = regs->sp;
        } else {
            sp_el0 = regs->sp;
        }
    }

    void sync_active_sp_slot()
    {
        if (soft_tlb != nullptr) {
            soft_tlb->active_sp_slot =
                uses_sp_elx() ? (guarded ? &gxf_regs[kVregSpGl11] : &sp_el1) : &sp_el0;
        }
    }

    void load_active_sp()
    {
        if (uses_sp_elx() && guarded)
            regs->sp = gxf_regs[kVregSpGl11];
        else
            regs->sp = uses_sp_elx() ? sp_el1 : sp_el0;
        sync_active_sp_slot();
    }

    /* Fault-site forensics: replay the page-table walk for a faulting VA and print
     * every level so a stale per-vCPU TTBR, an un-broadcast table update and a PTE
     * that was never written can be told apart from a log. */
    void dump_fault_walk(uint64_t va)
    {
        const bool use_ttbr1 = ((va >> 55) & 1u) != 0;
        const unsigned page_shift = granule_shift_for(use_ttbr1);
        const unsigned index_bits = index_bits_for(page_shift);
        const uint64_t page_mask = mask_width(page_shift);
        const unsigned raw_tsz =
            static_cast<unsigned>((tcr >> (use_ttbr1 ? 16 : 0)) & 0x3f);
        const unsigned min_tsz = page_shift == kGranule64KShift ? 12u : 16u;
        const unsigned max_tsz = page_shift == kGranule64KShift ? 47u : 48u;
        const unsigned va_bits =
            64u - (raw_tsz < min_tsz ? min_tsz : raw_tsz > max_tsz ? max_tsz : raw_tsz);
        const int first = start_level(va_bits, index_bits);
        uint64_t table = (use_ttbr1 ? ttbr1 : ttbr0) & root_table_base(va_bits, first, index_bits);
        std::fprintf(stderr,
                     "xlt: walk cpu=%u va=%016llx ttbr0=%016llx ttbr1=%016llx tcr=%016llx "
                     "sctlr=%016llx el=%u level=%d table=%016llx\n",
                     cpu_index, (unsigned long long)va, (unsigned long long)ttbr0,
                     (unsigned long long)ttbr1, (unsigned long long)tcr,
                     (unsigned long long)sctlr, current_el(), first, (unsigned long long)table);
        uint64_t leaf_desc = 0;
        bool leaf_valid = false;
        for (int level = first; level <= 3; level++) {
            const unsigned shift = level_shift(page_shift, index_bits, level);
            unsigned walk_index_bits = index_bits;
            if (level == first && va_bits < shift + index_bits)
                walk_index_bits = va_bits > shift ? va_bits - shift : 0;
            const uint64_t index = (va >> shift) & mask_width(walk_index_bits);
            uint8_t raw[8];
            const size_t got = read_phys(table + index * 8, 8, raw);
            uint64_t desc = 0;
            for (unsigned i = 0; i < 8 && i < got; i++)
                desc |= static_cast<uint64_t>(raw[i]) << (8 * i);
            std::fprintf(stderr, "xlt:   L%d pa=%016llx index=%03llx desc=%016llx%s\n", level,
                         (unsigned long long)(table + index * 8), (unsigned long long)index,
                         (unsigned long long)desc, got != 8 ? " (unreadable)" : "");
            if (got != 8 || (desc & 1u) == 0)
                break;
            leaf_desc = desc;
            leaf_valid = true;
            if (level == 3 || (desc & 3u) == 1u)
                break;
            table = desc & 0x0000ffffffffffffULL & ~page_mask;
        }
        /* M1.22: the SPRR/guarded permission view of the same leaf.  A permission fault on a
         * leaf whose AP bits say EL1-RW is an SPRR-table or world-bank divergence, so print
         * the tables and both decodes (guarded and unguarded) next to the walk. */
        if (leaf_valid) {
            const bool ro = ((leaf_desc >> 7) & 1u) != 0;
            const bool user = ((leaf_desc >> 6) & 1u) != 0;
            const bool uxn = ((leaf_desc >> 54) & 1u) != 0;
            const bool pxn = ((leaf_desc >> 53) & 1u) != 0;
            const bool af = ((leaf_desc >> 10) & 1u) != 0;
            const unsigned ap = ((ro ? 1u : 0u) << 1) | (user ? 1u : 0u);
            const unsigned idx = ((ap << 2) | ((uxn ? 1u : 0u) << 1) | (pxn ? 1u : 0u)) & 0xfu;
            const uint64_t t_el1 = gxf_regs[kVregSprrStatus];
            const uint64_t t_el0 = gxf_regs[kVregSprrConfig];
            const unsigned attr_el1 = static_cast<unsigned>((t_el1 >> (idx * 4u)) & 0xfu);
            const unsigned attr_el0 = static_cast<unsigned>((t_el0 >> (idx * 4u)) & 0xfu);
            std::fprintf(stderr,
                         "xlt:   perms el=%u guarded=%d sprr_en=%d ap=%u idx=%u attr_el1=%x "
                         "attr_el0=%x c1_0=%016llx c1_5=%016llx c1_6=%016llx\n",
                         current_el(), guarded ? 1 : 0, sprr_enabled() ? 1 : 0, ap, idx,
                         attr_el1, attr_el0, (unsigned long long)gxf_regs[kVregSprrConfigEl1],
                         (unsigned long long)t_el0, (unsigned long long)t_el1);
            const SprrProt gl = sprr_decode_prot(t_el1, idx, true);
            const SprrProt un = sprr_decode_prot(t_el1, idx, false);
            std::fprintf(stderr,
                         "xlt:   sprr_el1 guarded(r=%d w=%d x=%d) unguarded(r=%d w=%d x=%d)\n",
                         gl.read_ok, gl.write_ok, gl.exec_ok, un.read_ok, un.write_ok,
                         un.exec_ok);
        }
        const unsigned slot = (va >> page_shift) & 511u;
        const TlbEntry &te = tlb[slot];
        std::fprintf(stderr,
                     "xlt:   tlb slot=%u valid=%d gen=%u/%u ps=%u va=%016llx pa=%016llx "
                     "af=%d ro=%d user=%d uxn=%d pxn=%d asid=%u\n",
                     slot, te.valid ? 1 : 0, te.generation, generation, te.page_shift,
                     (unsigned long long)te.va_page, (unsigned long long)te.pa_page, te.af ? 1 : 0,
                     te.ap_readonly ? 1 : 0, te.ap_user ? 1 : 0, te.uxn ? 1 : 0, te.pxn ? 1 : 0,
                     te.asid);
    }

    /* Ring of recent guest PCs: an instruction abort at PC 0 is otherwise untraceable once
     * the guest vector parks (the vector records its own state, not the faulting path). */
    uint64_t pc_ring[16] = {};
    uint32_t pc_ring_pos = 0;

    void dump_pc_ring(const char *why, uint32_t ec, uint64_t trap_pc) const
    {
        std::fprintf(stderr, "xlt: PCRING %s ec=%x pc=%llx n=%u:", why, ec,
                     (unsigned long long)trap_pc, pc_ring_pos & 15u);
        for (unsigned i = 0; i < 16; i++) {
            const unsigned idx = (pc_ring_pos - 1u - i) & 15u;
            std::fprintf(stderr, " %llx", (unsigned long long)pc_ring[idx]);
        }
        std::fprintf(stderr, "\n");
    }

    /* Instruction word at a guest VA (0 when the fetch translation fails). */
    uint32_t fetch_word(uint64_t va, uint64_t *pa_out = nullptr)
    {
        uint64_t pa = 0;
        uint32_t fsc = 0;
        if (!translate(va, false, true, &pa, &fsc))
            return 0;
        if (pa_out != nullptr)
            *pa_out = pa;
        uint8_t bytes[4] = {};
        if (read_phys(pa, 4, bytes) != 4)
            return 0;
        return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
               (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
    }

    /* Compact 16-word window from `va`: lets an ELR write dump be read without a second
     * run (is the MSR inside this block, or is regs->pc stale?). */
    void dump_word_window(uint64_t va)
    {
        std::fprintf(stderr, "xlt:   win %016llx:", (unsigned long long)va);
        for (unsigned i = 0; i < 16; i++)
            std::fprintf(stderr, " %08x", fetch_word(va + 4ULL * i));
        std::fprintf(stderr, "\n");
    }

    /* One line per ERET-to-0 event.  `from=jit|interp` tells which engine produced the
     * ERET, elr_src names the last writer of ELR_EL1 (pc + value), and with
     * XLT_ERET0_TRACE=1 the recent-PC ring is decoded to instruction words, so a stale
     * translation can be told apart from a guest that legitimately clears ELR. */
    void dump_eret0_trace()
    {
        uint64_t src_pa = 0;
        const uint32_t src_word = fetch_word(elr_src_pc, &src_pa);
        std::fprintf(stderr,
                     "xlt: ERET0 from=%s eret_pc=%016llx elr_src=%s src_pc=%016llx "
                     "src_val=%016llx spsr=%016llx esr=%016llx el=%u in_exc=%d gen=%u "
                     "interp_insns=%u p2_forced=%d src_insn=%08x src_pa=%llx "
                     "x29=%llx x30=%llx x0=%llx x1=%llx x2=%llx\n",
                     eret_from_jit ? "jit" : "interp", (unsigned long long)regs->pc, elr_src_why,
                     (unsigned long long)elr_src_pc, (unsigned long long)elr_src_val,
                     (unsigned long long)spsr, (unsigned long long)esr, current_el(),
                     in_exception ? 1 : 0, generation, pc_ring_pos, p2_forced() ? 1 : 0,
                     src_word, (unsigned long long)src_pa, (unsigned long long)regs->x[29],
                     (unsigned long long)regs->x[30], (unsigned long long)regs->x[0],
                     (unsigned long long)regs->x[1], (unsigned long long)regs->x[2]);
        if (std::getenv("XLT_ERET0_TRACE") == nullptr)
            return;
        std::fprintf(stderr, "xlt: ERET0 ring:");
        for (unsigned i = 0; i < 16; i++) {
            const unsigned idx = (pc_ring_pos - 1u - i) & 15u;
            const uint64_t p = pc_ring[idx];
            if (p == 0)
                break;
            std::fprintf(stderr, " %llx:%08x", (unsigned long long)p, fetch_word(p));
        }
        std::fprintf(stderr, "\n");
        std::fprintf(stderr, "xlt: ERET0 exc-ring (oldest first):");
        for (unsigned i = 0; i < 8; i++) {
            const unsigned idx = (exc_pos + i) & 7u;
            const ExcRec &r = exc_ring[idx];
            if (r.trap_pc == 0 && r.elr == 0 && r.ec == 0)
                continue;
            std::fprintf(stderr, " [ec=%x el=%u pc=%llx elr=%llx spsr=%llx]", r.ec, r.from_el,
                         (unsigned long long)r.trap_pc, (unsigned long long)r.elr,
                         (unsigned long long)r.spsr);
        }
        std::fprintf(stderr, "\n");
        std::fprintf(stderr, "xlt: ERET0 disp-ring (oldest first):");
        for (unsigned i = 0; i < 64; i++) {
            const unsigned idx = (disp_pos + i) & 63u;
            const DispRec &r = disp_ring[idx];
            if (r.pc == 0)
                continue;
            if (r.next == 0)
                std::fprintf(stderr, " [%llx->?]", (unsigned long long)r.pc);
            else
                std::fprintf(stderr, " [%llx->%llx r=%u elr=%llx]", (unsigned long long)r.pc,
                             (unsigned long long)r.next, (unsigned)r.reason,
                             (unsigned long long)r.elr);
        }
        std::fprintf(stderr, "\n");
    }

    /* XLT_INSN_TRACE_LINK=<link_lo>:<link_hi>: exact kernel-text window in the kernelcache's
     * link space (__TEXT vm 0xfffffe0007004000 == link 0).  The runtime address is
     * link + slide, with slide = kernel_anchor_ - kKernelEntryLink; kernel_anchor_ is the
     * first pc >= 0xfffffe0000000000 (the kernel entry).  Unlike the low-14-bit window this
     * cannot collide with unrelated kernel functions. */
    static constexpr uint64_t kKernelEntryLink = 0xfffffe000951c000ull;
    void parse_dump_knob()
    {
        if (dump_parsed_) {
            return;
        }
        dump_parsed_ = true;
        const char *pc_s = std::getenv("XLT_DUMP_AT_PC");
        if (pc_s == nullptr) {
            return;
        }
        dump_at_pc_ = std::strtoull(pc_s, nullptr, 0);
        if (const char *va_s = std::getenv("XLT_DUMP_VA")) {
            const char *p = va_s;
            while (*p != '\0') {
                while (*p == ' ' || *p == ',') {
                    ++p;
                }
                if (*p == '\0') {
                    break;
                }
                DumpVa e;
                if (*p == '[') {
                    ++p;
                    const char *start = p;
                    while (*p != '\0' && *p != ']') {
                        ++p;
                    }
                    if (*p != ']') {
                        break;
                    }
                    const std::string reg(start, static_cast<size_t>(p - start));
                    ++p;
                    e.indirect = true;
                    if (reg == "sp" || reg == "SP") {
                        e.reg = 31;
                    } else if (reg.size() >= 2 && (reg[0] == 'x' || reg[0] == 'X')) {
                        e.reg = static_cast<int>(std::strtol(reg.c_str() + 1, nullptr, 10));
                    }
                    if (*p == '+' || *p == '-') {
                        e.off = static_cast<long long>(std::strtoll(p, nullptr, 0));
                    }
                } else {
                    char *end = nullptr;
                    e.va = std::strtoull(p, &end, 0);
                    if (end == p) {
                        break;
                    }
                    p = end;
                }
                if (!e.indirect || (e.reg >= 0 && e.reg <= 31)) {
                    dump_vas_.push_back(e);
                }
                while (*p != '\0' && *p != ',') {
                    ++p;
                }
            }
        }
        if (const char *reg_s = std::getenv("XLT_DUMP_REG")) {
            const char *p = reg_s;
            while (*p != '\0') {
                while (*p == ' ' || *p == ',') {
                    ++p;
                }
                if (*p == '\0') {
                    break;
                }
                const char *start = p;
                while (*p != '\0' && *p != ',') {
                    ++p;
                }
                const std::string name(start, static_cast<size_t>(p - start));
                /* `reg` or `reg+offset` (decimal or 0x..): dump the VA (reg + offset). */
                const size_t plus = name.find('+');
                const std::string base = (plus == std::string::npos) ? name : name.substr(0, plus);
                long offset = 0;
                if (plus != std::string::npos) {
                    const std::string off = name.substr(plus + 1);
                    char *end = nullptr;
                    offset = std::strtol(off.c_str(), &end, 0);
                    if (end == nullptr || *end != '\0') {
                        continue;
                    }
                }
                int idx = -1;
                if (base == "sp") {
                    idx = 31;
                } else if (base == "pc") {
                    idx = 32;
                } else if (base.size() >= 2 && base[0] == 'x') {
                    char *end = nullptr;
                    const long n = std::strtol(base.c_str() + 1, &end, 10);
                    if (end != nullptr && *end == '\0' && n >= 0 && n <= 30) {
                        idx = static_cast<int>(n);
                    }
                }
                if (idx >= 0) {
                    dump_regs_.push_back(idx);
                    dump_reg_offsets_.push_back(offset);
                }
            }
        }
        if (const char *ptr_s = std::getenv("XLT_DUMP_PTR")) {
            const char *p = ptr_s;
            while (*p != '\0') {
                while (*p == ' ' || *p == ',') {
                    ++p;
                }
                if (*p == '\0') {
                    break;
                }
                if (*p == 'x' || *p == 'X') {
                    ++p;
                }
                int idx = -1;
                if (*p == 's' && (p[1] == 'p' || p[1] == 'P')) {
                    idx = 31;
                    p += 2;
                } else if (*p >= '0' && *p <= '9') {
                    idx = static_cast<int>(std::strtol(p, const_cast<char **>(&p), 10));
                }
                if (idx >= 0 && idx <= 31) {
                    dump_ptr_regs_.push_back(idx);
                }
                while (*p != '\0' && *p != ',') {
                    ++p;
                }
            }
        }
        if (const char *len_s = std::getenv("XLT_DUMP_LEN")) {
            const unsigned n = static_cast<unsigned>(std::strtoul(len_s, nullptr, 0));
            if (n > 0 && n <= 4096) {
                dump_len_ = n;
            }
        }
    }

    /* --- M1.30: XLT_DUMP_VA channel (see dump_va_cfg) --- */
    const DumpVaCfg &dump_va_config() const
    {
        return dump_va_state_;
    }

    /* One line per armed channel every time the anchor becomes known: the resolved runtime
     * pc is what the stop/dump checks compare against, so a link-space typo, a wrong anchor
     * constant or an unset anchor is visible in the log immediately. */
    void announce_dump_resolution(const char *why)
    {
        if (!dump_channel_active())
            return;
        const ForceRet &fr = fr_cfg_;
        for (const ForceRet::Entry &en : fr.entries) {
            if (!en.stop_dump || en.pc == 0)
                continue;
            const uint64_t rt = force_ret_va(en.pc, kernel_anchor_);
            std::fprintf(stderr,
                         "xlt: STOP-DUMP resolved pc=%llx -> %016llx anchor=%016llx (%s)\n",
                         (unsigned long long)en.pc, (unsigned long long)rt,
                         (unsigned long long)kernel_anchor_, why);
        }
        const DumpVaCfg &c = dump_va_config();
        if (c.on && c.at_pc != 0) {
            const uint64_t rt = force_ret_va(c.at_pc, kernel_anchor_);
            std::fprintf(stderr,
                         "xlt: DUMP-VA-AT resolved pc=%llx -> %016llx anchor=%016llx (%s)\n",
                         (unsigned long long)c.at_pc, (unsigned long long)rt,
                         (unsigned long long)kernel_anchor_, why);
        }
    }

    bool dump_channel_active()
    {
        return stop_dump_env_ || dump_at_pc_env_ ||
               (dump_va_state_.on && dump_va_state_.at_pc != 0);
    }

    void dump_guest_range(const DumpVaRange &r, uint64_t va)
    {
        std::vector<uint8_t> buf(static_cast<size_t>(r.len), 0);
        bool ok = true;
        for (uint64_t i = 0; i < r.len;) {
            const unsigned chunk = (r.len - i < 8u) ? static_cast<unsigned>(r.len - i) : 8u;
            if (!read_guest_bytes(va + i, buf.data() + static_cast<size_t>(i), chunk)) {
                ok = false;
                break;
            }
            i += chunk;
        }
        std::fprintf(stderr, "XLTM va=%016llx len=%llu ", (unsigned long long)va,
                     (unsigned long long)r.len);
        if (!ok) {
            std::fprintf(stderr, "<unmapped>\n");
            return;
        }
        Sha256 h;
        h.update(buf.data(), buf.size());
        const Sha256Digest d = h.finish();
        std::fprintf(stderr, "sha256=");
        for (unsigned i = 0; i < d.bytes.size(); ++i)
            std::fprintf(stderr, "%02x", static_cast<unsigned>(d.bytes[i]));
        std::fputc('\n', stderr);
        const size_t show = buf.size() < 256u ? buf.size() : 256u;
        for (size_t off = 0; off < show; off += 16u) {
            std::fprintf(stderr, "XLTM hex %08llx ", (unsigned long long)off);
            for (size_t k = 0; k < 16u; ++k) {
                if (off + k < show)
                    std::fprintf(stderr, "%02x", static_cast<unsigned>(buf[off + k]));
                else
                    std::fprintf(stderr, "  ");
            }
            std::fputc('\n', stderr);
        }
        if (!r.file.empty()) {
            FILE *f = std::fopen(r.file.c_str(), "wb");
            if (f == nullptr) {
                std::fprintf(stderr, "XLTM file=%s <open-failed>\n", r.file.c_str());
            } else {
                const size_t n = std::fwrite(buf.data(), 1, buf.size(), f);
                std::fclose(f);
                std::fprintf(stderr, "XLTM file=%s wrote=%llu\n", r.file.c_str(),
                             (unsigned long long)n);
            }
        }
    }

    void dump_configured_vas(const CpuRegs *r)
    {
        const DumpVaCfg &c = dump_va_config();
        if (!c.on)
            return;
        for (const DumpVaRange &e : c.ranges) {
            if (e.reg < 0) {
                dump_guest_range(e, e.va);
                continue;
            }
            if (r == nullptr)
                continue;
            const uint64_t base = (e.reg == 31) ? r->sp : r->x[e.reg];
            const uint64_t va = base + static_cast<uint64_t>(e.off);
            dump_guest_range(e, va);
        }
    }

    bool dump_va_at_matches(uint64_t pc)
    {
        const DumpVaCfg &c = dump_va_state_;
        if (!c.on || c.at_pc == 0 || kernel_anchor_ == 0)
            return false;
        return force_ret_va(c.at_pc, kernel_anchor_) == pc;
    }

    /* Same link/file -> runtime conversion as XLT_FORCE_RET_PC (force_ret_va), so a dump pc
     * written in kernelcache link/file space matches the JIT's runtime pcs too. */
    bool dump_pc_matches(uint64_t pc) const
    {
        if (dump_at_pc_ == 0 || kernel_anchor_ == 0) {
            return false;
        }
        return force_ret_va(dump_at_pc_, kernel_anchor_) == pc;
    }

    /* XLT_DUMP_AT_PC as a runtime VA, so the JIT splits a block at the dump pc (making it a
     * block boundary the dispatch hook can see).  ~0 when unset or the anchor is unknown. */
    uint64_t dump_split_va() const
    {
        if (kernel_anchor_ == 0) {
            return ~0ULL;
        }
        if (dump_at_pc_ != 0) {
            return force_ret_va(dump_at_pc_, kernel_anchor_);
        }
        const DumpVaCfg &dvc = dump_va_config();
        if (dvc.on && dvc.at_pc != 0) {
            return force_ret_va(dvc.at_pc, kernel_anchor_);
        }
        /* A stop-dump pc must also become a block boundary, otherwise the JIT main loop's
         * per-block force-ret check never sees a pc in the middle of a block. */
        const ForceRet &fr = fr_cfg_;
        for (const ForceRet::Entry &en : fr.entries) {
            if (en.stop_dump) {
                return force_ret_va(en.pc, kernel_anchor_);
            }
        }
        return ~0ULL;
    }

    /* XLT_REGS_TRACE window bounds as runtime VAs (~0 when unset/anchor unknown). */
    uint64_t regs_split_va(bool hi) const
    {
        const RegsTrace &c = regs_trace_cfg_;
        if (!c.on || kernel_anchor_ == 0) {
            return ~0ULL;
        }
        return force_ret_va(hi ? c.hi : c.lo, kernel_anchor_);
    }

    /* Guest data read (not a fetch: no execute permission needed), so stack/buffer VAs
     * dump correctly.  Returns false when any page is unmapped. */
    bool read_guest_bytes(uint64_t va, uint8_t *buf, unsigned n)
    {
        for (unsigned i = 0; i < n;) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            if (!translate(va + i, false, false, &pa, &fsc)) {
                return false;
            }
            const unsigned chunk = (n - i < 8u) ? (n - i) : 8u;
            if (read_phys(pa, chunk, buf + i) != chunk) {
                return false;
            }
            i += chunk;
        }
        return true;
    }

    /* M1.32aa: XLT_REGS_TRACE_STR=1 — extend an XR line with the guest string at x0
     * (up to 128 bytes, NUL-terminated, printable-ASCII or '.').  The panic entry points
     * carry the reason/fmt pointer in x0, so this captures the message at the trace window. */
    void print_regs_trace_str(CpuRegs *regs)
    {
        const char *e = std::getenv("XLT_REGS_TRACE_STR");
        if (e == nullptr || e[0] == '\0' || std::strcmp(e, "0") == 0)
            return;
        char buf[129];
        unsigned n = 0;
        for (; n < 128; ++n) {
            uint8_t c = 0;
            if (!read_guest_bytes(regs->x[0] + n, &c, 1))
                break;
            if (c == 0)
                break;
            buf[n] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '.';
        }
        buf[n] = '\0';
        std::fprintf(stderr, "XRS x0=%016llx n=%u str=\"%s\"\n",
                     static_cast<unsigned long long>(regs->x[0]), n, buf);
    }

    /* M1.22: the stop-dump's pointers are guest VAs (e.g. the KAT's key/tag buffers), so
     * the bytes must come from read_guest_bytes (VA -> PA walk), never host->read_mem (PA). */
    void print_stop_dump(CpuRegs *r)
    {
        const char *ptrs = std::getenv("XLT_DUMP_PTR");
        std::string list = (ptrs == nullptr || *ptrs == '\0') ? std::string("x0,x1")
                                                              : std::string(ptrs);
        size_t pos = 0;
        while (pos <= list.size()) {
            size_t comma = list.find(',', pos);
            const std::string tok = list.substr(pos, comma == std::string::npos
                                                         ? std::string::npos
                                                         : comma - pos);
            if (!tok.empty()) {
                int idx = 0;
                if (tok == "sp") {
                    idx = 32;
                } else if (tok.size() >= 2 && tok[0] == 'x') {
                    idx = std::atoi(tok.c_str() + 1);
                    if (idx < 0 || idx > 31)
                        idx = 0;
                }
                const uint64_t va = (idx == 32) ? r->sp : r->x[idx];
                uint8_t buf[16] = {};
                const bool ok = read_guest_bytes(va, buf, 16);
                std::fprintf(stderr, "XLTD pc=%016llx reg=x%d val=%016llx bytes=",
                             (unsigned long long)r->pc, idx, (unsigned long long)va);
                if (ok) {
                    for (unsigned i = 0; i < 16; ++i)
                        std::fprintf(stderr, "%02x", static_cast<unsigned>(buf[i]));
                } else {
                    std::fprintf(stderr, "<unmapped>");
                }
                std::fprintf(stderr, "\n");
            }
            if (comma == std::string::npos)
                break;
            pos = comma + 1;
        }
        if (!dump_va_config().at_pc)
            dump_configured_vas(r);
    }

    static void stop_dump_thunk(CpuRegs *r)
    {
        if (g_dump_impl_void != nullptr)
            static_cast<Impl *>(g_dump_impl_void)->print_stop_dump(r);
    }

    void dump_bytes(uint64_t va, const char *reg_name)
    {
        std::fprintf(stderr, "XLTD vcpu=%u pc=%#llx", cpu_index,
                     static_cast<unsigned long long>(regs != nullptr ? regs->pc : 0));
        if (reg_name != nullptr) {
            std::fprintf(stderr, " reg=%s", reg_name);
        }
        std::fprintf(stderr, " va=%#llx bytes=", (unsigned long long)va);
        uint8_t bytes[4096] = {};
        if (!read_guest_bytes(va, bytes, dump_len_)) {
            std::fprintf(stderr, "<unmapped>");
        } else {
            for (unsigned i = 0; i < dump_len_; ++i) {
                std::fprintf(stderr, "%02x", static_cast<unsigned>(bytes[i]));
            }
        }
        std::fprintf(stderr, "\n");
    }

    void maybe_dump(uint64_t pc)
    {
        if (__builtin_expect(dump_parsed_ && dump_at_pc_ == 0 && !dump_va_config().on, 1))
            return;
        parse_dump_knob();
        const bool va_at = dump_va_at_matches(pc);
        if (va_at)
            dump_configured_vas(regs);
        if ((dump_vas_.empty() && dump_regs_.empty() && dump_ptr_regs_.empty()) ||
            !dump_pc_matches(pc)) {
            return;
        }
        for (const DumpVa &e : dump_vas_) {
            uint64_t va = e.va;
            if (e.indirect) {
                const uint64_t base = (e.reg == 31) ? regs->sp : regs->x[e.reg];
                va = base + static_cast<uint64_t>(e.off);
            }
            dump_bytes(va, nullptr);
        }
        if (regs == nullptr) {
            return;
        }
        for (size_t k = 0; k < dump_regs_.size(); ++k) {
            const int idx = dump_regs_[k];
            const long offset = (k < dump_reg_offsets_.size()) ? dump_reg_offsets_[k] : 0;
            uint64_t value = 0;
            const char *name = "pc";
            if (idx == 31) {
                value = regs->sp;
                name = "sp";
            } else if (idx == 32) {
                value = regs->pc;
                name = "pc";
            } else {
                value = regs->x[idx];
                static thread_local char names[31][8];
                std::snprintf(names[idx], sizeof(names[idx]), "x%d", idx);
                name = names[idx];
            }
            dump_bytes(value + static_cast<uint64_t>(offset), name);
        }
        for (int idx : dump_ptr_regs_) {
            const uint64_t value = (idx == 31) ? regs->sp : regs->x[idx];
            static thread_local char pnames[32][12];
            std::snprintf(pnames[idx], sizeof(pnames[idx]), "x%d->", idx);
            dump_bytes(value, pnames[idx]);
        }
    }

    /* The kernel entry (kernelcache link 0xfffffe000951c000) starts with
     * `mov x8, #4; cmp x0, x8` (0xd2800088, 0xeb08001f).  Anchoring on that exact pair lets
     * the trace windows be expressed as kernelcache link addresses without a host-provided
     * slide; the SEP's own high mapping (0xfffffe0029xxxxxx) never matches. */
    /* XNU's _start (__TEXT_BOOT_EXEC) opens with four fixed words:
     *   mov x8, #4; cmp x8, x8; b.ne +0xa8; adrp x8, ...
     * The first two words alone also occur in patched pages *before* the entry (which made the
     * anchor land 16 KiB early and shifted every link window), so the full signature is
     * required.  A host that knows the entry (HostOps::kernel_entry_pc, filled by the
     * accelerator with the first pc it executes in the kernel) always wins. */
    bool is_kernel_entry_pc(uint64_t pc)
    {
        if (pc < 0xfffffe0000000000ull) {
            return false;
        }
        return fetch_word(pc) == 0xd2800088u && fetch_word(pc + 4) == 0xeb08001fu &&
               fetch_word(pc + 8) == 0x540000c1u && fetch_word(pc + 12) == 0xf0000ea8u;
    }

    uint64_t kernel_anchor_for_host() const
    {
        return kernel_anchor_;
    }

    /* The kernel programs VBAR_EL1 early with a high-VA vector base.  KASLRVBAR derives the
     * slide from it (vbar = 0xfffffe0008cab000 + slide), so a kernel VA written to VBAR_EL1
     * gives the anchor exactly, where the in-guest entry pattern can also match a patched
     * lookalike.  The last high-VBAR write wins (iBoot hands over to XNU, whose write is the
     * final one before the image runs). */
    void note_kernel_vbar(uint64_t value)
    {
        if (value < 0xfffffe0000000000ull)
            return;
        /* VBAR_EL1 = 0xfffffe0007004000 (__TEXT_EXEC) + 0x1ca7000 + slide = 0xfffffe0008cab000
         * + slide; verified against the guest kernelcache vector table (file 0x1ca7000 ->
         * 0x14000400, b +0x1000) and a panic's "KernelCache slide".  0x8ca7000 was 0x4000
         * low and 0x8cae000 0x3000 high. */
        const uint64_t slide = value - 0xfffffe0008cab000ull;
        const uint64_t anchor = 0xfffffe000951c000ull + slide;
        if (anchor < 0xfffffe0000000000ull || anchor == kernel_anchor_)
            return;
        kernel_anchor_ = anchor;
        if (owner != nullptr && dump_channel_active())
            owner->bump_code_epoch();
        announce_dump_resolution("vbar");
        if (std::getenv("XLT_PRINT_VBAR") != nullptr) {
            std::fprintf(stderr, "XVBAR vbar=%016llx slide=%016llx anchor=%016llx\n",
                         (unsigned long long)value, (unsigned long long)slide,
                         (unsigned long long)anchor);
        }
    }

    bool in_regs_trace(uint64_t pc) const
    {
        return in_regs_trace_window(regs_trace_cfg_, pc, kernel_anchor_);
    }

    bool in_insn_trace_window(uint64_t pc) const
    {
        static const bool any_insn_trace = [] {
            const char *a = std::getenv("XLT_INSN_TRACE_LINK");
            const char *b = std::getenv("XLT_INSN_TRACE_RELVBAR");
            const char *c = std::getenv("XLT_INSN_TRACE_PC_OFF");
            return (a != nullptr && a[0] != '\0') || (b != nullptr && b[0] != '\0') ||
                   (c != nullptr && c[0] != '\0');
        }();
        if (__builtin_expect(!any_insn_trace, 1))
            return false;
        static const uint64_t link_lo = [] {
            const char *e = std::getenv("XLT_INSN_TRACE_LINK");
            if (e == nullptr) return 0ull;
            return std::strtoull(e, nullptr, 0);
        }();
        static const uint64_t link_hi = [] {
            const char *e = std::getenv("XLT_INSN_TRACE_LINK");
            if (e == nullptr) return 0ull;
            const char *c = std::strchr(e, ':');
            return c != nullptr ? std::strtoull(c + 1, nullptr, 0) : 0ull;
        }();
        if (link_hi > link_lo) {
            if (kernel_anchor_ == 0) {
                return false;
            }
            const uint64_t slide = kernel_anchor_ - kKernelEntryLink;
            const uint64_t vm = pc - slide;
            /* The kernelcache link space: link = (vm - 0xfffffe0000000000) - 0x7004000
             * (__TEXT vm 0xfffffe0007004000 == link 0).  A window may also be given as a
             * full vm address (>= 0xfffffe0000000000), which is compared directly. */
            if (link_lo >= 0xfffffe0000000000ull || link_hi >= 0xfffffe0000000000ull) {
                return vm >= link_lo && vm < link_hi;
            }
            if (vm < 0xfffffe0000000000ull) {
                return false;
            }
            const uint64_t link = vm - 0xfffffe0000000000ull - 0x7004000ull;
            return link >= link_lo && link < link_hi;
        }
        /* XLT_INSN_TRACE_RELVBAR=<lo>:<hi>[,<lo>:<hi>...]: windows relative to the
         * guarded-world vector base (VBAR_GL11) so a trace can target SPTM code whose
         * runtime base is KASLR'd but whose offsets from the guarded vector are fixed.
         * t121: several disjoint windows let one run watch both the map_page casl and the
         * batch-perms CAS/callback at once. */
        static const char *const relvb_env = std::getenv("XLT_INSN_TRACE_RELVBAR");
        if (relvb_env != nullptr && relvb_env[0] != '\0') {
            const uint64_t vb = gxf_regs[kVregVbarGl11];
            if (vb != 0 && pc >= vb) {
                const uint64_t rel = pc - vb;
                const char *s = relvb_env;
                while (*s != '\0') {
                    char *end = nullptr;
                    const uint64_t lo = std::strtoull(s, &end, 0);
                    if (end == s || *end != ':')
                        break;
                    const char *hs = end + 1;
                    const uint64_t hi = std::strtoull(hs, &end, 0);
                    if (rel >= lo && rel < hi)
                        return true;
                    if (*end == ',') {
                        s = end + 1;
                        continue;
                    }
                    break;
                }
            }
        }
        /* XLT_SPTM_WALK_LOG: diagnostic hooks at the SPTM page-table walker entry, its
         * per-world config/root load and the map_page entry (t121).  Offsets are relative
         * to VBAR_GL11: link walker 0x270b7d48, guarded vector 0x270a0000.  Also arms the
         * interpreter for those block starts so the hooks in step_one can see them. */
        static const bool sptm_walk_log = [] {
            const char *e = std::getenv("XLT_SPTM_WALK_LOG");
            return e != nullptr && e[0] != '\0';
        }();
        if (sptm_walk_log) {
            const uint64_t vb = gxf_regs[kVregVbarGl11];
            if (vb != 0 && pc >= vb) {
                const uint64_t rel = pc - vb;
                if (rel == 0x17d48 || rel == 0x17db4 || rel == 0x17dc4 || rel == 0x29af4)
                    return true;
            }
        }
        static const uint64_t off_lo = [] {
            const char *e = std::getenv("XLT_INSN_TRACE_PC_OFF");
            return e != nullptr ? (std::strtoull(e, nullptr, 0) & 0x3fffull) : 0ull;
        }();
        static const uint64_t off_hi = [] {
            const char *e = std::getenv("XLT_INSN_TRACE_PC_OFF");
            if (e == nullptr) return 0ull;
            const char *c = std::strchr(e, ':');
            return c != nullptr ? (std::strtoull(c + 1, nullptr, 0) & 0x3fffull) : 0ull;
        }();
        if (off_hi == 0) {
            return false;
        }
        const uint64_t page_off = pc & 0x3fffull;
        return page_off >= off_lo && page_off < off_hi;
    }

    void note_dispatch(uint64_t pc, uint64_t next)
    {
        if (next != 0 && (next >= 0xfffffe0000000000ULL || pc == 0xaca000e4ULL) &&
            tramp_trace_) {
            std::fprintf(stderr, "xlt: TRAMP pc=%llx next=%llx x29=%llx x30=%llx sp=%llx win:",
                         (unsigned long long)pc, (unsigned long long)next,
                         (unsigned long long)regs->x[29], (unsigned long long)regs->x[30],
                         (unsigned long long)regs->sp);
            for (unsigned i = 0; i < 8; i++)
                std::fprintf(stderr, " %08x", fetch_word(next + 4 * i));
            std::fprintf(stderr, "\n");
        }
        DispRec &r = disp_ring[disp_pos++ & 63u];
        r.pc = pc;
        r.next = next;
        r.elr = elr;
        r.spsr = spsr;
        r.gen = generation;
        r.reason = static_cast<uint8_t>(exit_reason);
    }

    void take_exception(uint32_t ec, uint32_t iss, uint64_t trap_pc, uint64_t fault_addr,
                        bool set_far)
    {
        /* Architectural exceptions clear the local exclusive monitor; the JIT sync-fault path
         * (commit_pending_fault) already does this, and the interpreter path had been missing
         * it, leaving a reservation armed across an exception. */
        excl.clear();
        log_bad_fault_diag(ec, iss, trap_pc, fault_addr);
        if (exc_trace_enabled()) {
            const bool gl = current_guarded();
            const uint64_t vec = gl ? gxf_regs[kVregVbarGl11] : vbar;
            std::fprintf(stderr,
                         "xlt: EXC cpu=%u ec=%x iss=%x pc=%llx far=%llx el=%u guarded=%d "
                         "vec=%llx entry=%llx spsel=%d sp=%llx sp_el0=%llx sp_el1=%llx "
                         "sp_gl1=%llx elr=%llx spsr=%llx "
                         "x0=%llx x1=%llx x2=%llx x3=%llx x16=%llx x30=%llx\n",
                         cpu_index, ec, iss, (unsigned long long)trap_pc,
                         (unsigned long long)fault_addr, current_el(), gl ? 1 : 0,
                         (unsigned long long)vec,
                         (unsigned long long)((vec & ~0x7ffull) +
                                              (current_el() == 0 ? 0x400ull
                                                                 : (uses_sp_elx() ? 0x200ull : 0ull))),
                         uses_sp_elx() ? 1 : 0, (unsigned long long)regs->sp,
                         (unsigned long long)sp_el0, (unsigned long long)sp_el1,
                         (unsigned long long)gxf_regs[kVregSpGl11],
                         (unsigned long long)elr, (unsigned long long)spsr,
                         (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                         (unsigned long long)regs->x[2], (unsigned long long)regs->x[3],
                         (unsigned long long)regs->x[16], (unsigned long long)regs->x[30]);
        }
        {
            ExcRec &r = exc_ring[exc_pos++ & 7u];
            r.ec = ec;
            r.elr = elr;
            r.spsr = spsr;
            r.trap_pc = trap_pc;
            r.from_el = current_el();
        }
        /* The PC ring is debug instrumentation: a normal EL0 page fault (EC=0x20) used to
         * print 16 lines per exception, flooding stderr (111k lines in a single iOS boot).
         * Off by default; set XLT_PC_RING=1 to bring it back. */
        static const bool pc_ring_log = std::getenv("XLT_PC_RING") != nullptr;
        if (pc_ring_log)
            dump_pc_ring("exc", ec, trap_pc);
        if (exc_trace())
            std::fprintf(stderr,
                         "xlt: EXC cpu=%u ec=%x iss=%x pc=%llx from_el=%u spsr=%llx elr=%llx "
                         "in_exc=%d sp=%llx\n",
                         cpu_index, ec, iss, (unsigned long long)trap_pc, current_el(),
                         (unsigned long long)spsr, (unsigned long long)elr, in_exception ? 1 : 0,
                         (unsigned long long)regs->sp);
        /* XLT_EXC_REGS=1: full register file on every exception (default off).  Optionally
         * restricted with XLT_EXC_REGS_PC=<pc> to the exceptions taken at/for that PC, so a
         * 76k-exception boot does not flood stderr. */
        if (getenv("XLT_EXC_REGS") != nullptr) {
            const char *pc_env = getenv("XLT_EXC_REGS_PC");
            const bool want = pc_env == nullptr || std::strtoull(pc_env, nullptr, 0) == trap_pc ||
                              std::strtoull(pc_env, nullptr, 0) == elr;
            if (want) {
                std::fprintf(stderr,
                             "xlt: EXCREGS cpu=%u ec=%x iss=%x trap_pc=%llx far=%llx from_el=%u "
                             "pstate=%08x elr=%llx spsr=%llx vbar=%llx tcr=%llx ttbr0=%llx "
                             "ttbr1=%llx sctlr=%llx sp=%llx in_exc=%d\n",
                             cpu_index, ec, iss, (unsigned long long)trap_pc,
                             (unsigned long long)fault_addr, current_el(), pstate,
                             (unsigned long long)elr, (unsigned long long)spsr,
                             (unsigned long long)vbar, (unsigned long long)tcr,
                             (unsigned long long)ttbr0, (unsigned long long)ttbr1,
                             (unsigned long long)sctlr, (unsigned long long)regs->sp,
                             in_exception ? 1 : 0);
                std::fprintf(stderr,
                             "xlt: EXCREGS   x0=%016llx x1=%016llx x2=%016llx x3=%016llx "
                             "x4=%016llx x5=%016llx x6=%016llx x7=%016llx\n",
                             (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                             (unsigned long long)regs->x[2], (unsigned long long)regs->x[3],
                             (unsigned long long)regs->x[4], (unsigned long long)regs->x[5],
                             (unsigned long long)regs->x[6], (unsigned long long)regs->x[7]);
                std::fprintf(stderr,
                             "xlt: EXCREGS   x8=%016llx x9=%016llx x10=%016llx x11=%016llx "
                             "x12=%016llx x13=%016llx x14=%016llx x15=%016llx\n",
                             (unsigned long long)regs->x[8], (unsigned long long)regs->x[9],
                             (unsigned long long)regs->x[10], (unsigned long long)regs->x[11],
                             (unsigned long long)regs->x[12], (unsigned long long)regs->x[13],
                             (unsigned long long)regs->x[14], (unsigned long long)regs->x[15]);
                std::fprintf(stderr,
                             "xlt: EXCREGS   x16=%016llx x17=%016llx x18=%016llx x19=%016llx "
                             "x20=%016llx x21=%016llx x22=%016llx x23=%016llx\n",
                             (unsigned long long)regs->x[16], (unsigned long long)regs->x[17],
                             (unsigned long long)regs->x[18], (unsigned long long)regs->x[19],
                             (unsigned long long)regs->x[20], (unsigned long long)regs->x[21],
                             (unsigned long long)regs->x[22], (unsigned long long)regs->x[23]);
                std::fprintf(stderr,
                             "xlt: EXCREGS   x24=%016llx x25=%016llx x26=%016llx x27=%016llx "
                             "x28=%016llx x29=%016llx x30=%016llx\n",
                             (unsigned long long)regs->x[24], (unsigned long long)regs->x[25],
                             (unsigned long long)regs->x[26], (unsigned long long)regs->x[27],
                             (unsigned long long)regs->x[28], (unsigned long long)regs->x[29],
                             (unsigned long long)regs->x[30]);
            }
        }
        if (in_exception) {
            /* A second exception while the first one is still being handled is the
             * signature of a faulting vector entry: re-entering the vector is what
             * produces XNU's "Nested panic ... entry count: 111" cascade and buries
             * the first fault site.  It is not by itself fatal, though: firmware
             * handlers legitimately leave the exception state through a plain RET
             * into their own exit sequence (the bootROM SVC #3 handler jumps into
             * iBoot and only ERETs much later), so a fault taken before the guest's
             * own ERET is expected there.  Record every delivery and only park the
             * vCPU once the cascade exceeds kNestedExceptionLimit. */
            ++nested_exceptions;
            static const bool nested_log = std::getenv("XLT_NESTED_LOG") != nullptr;
            if (nested_log || nested_exceptions >= 4u) {
                std::fprintf(stderr,
                             "xlt: nested exception cpu=%u ec=%x iss=%x pc=%llx far=%llx "
                             "vbar=%llx sctlr=%llx elr=%llx sp=%llx kind=%u count=%u\n",
                             cpu_index, ec, iss, (unsigned long long)trap_pc,
                             (unsigned long long)fault_addr, (unsigned long long)vbar,
                             (unsigned long long)sctlr, (unsigned long long)elr,
                             (unsigned long long)regs->sp, in_exc_kind, nested_exceptions);
                std::fprintf(stderr,
                             "xlt:   banks el=%u guarded=%d spsel=%d sp_el0=%016llx sp_el1=%016llx "
                             "sp_gl1=%016llx gxf_status=%016llx ttbr0=%016llx ttbr1=%016llx "
                             "tcr=%016llx pstate=%08x\n",
                             current_el(), guarded ? 1 : 0, uses_sp_elx() ? 1 : 0,
                             (unsigned long long)sp_el0, (unsigned long long)sp_el1,
                             (unsigned long long)gxf_regs[kVregSpGl11],
                             (unsigned long long)gxf_regs[kVregGxfStatus],
                             (unsigned long long)ttbr0, (unsigned long long)ttbr1,
                             (unsigned long long)tcr, pstate);
                for (unsigned i = 0; i < 8 && i < irq_ring_pos; i++) {
                    const IrqRec &r = irq_ring[(irq_ring_pos - 1 - i) % 8];
                    std::fprintf(stderr,
                                 "xlt:   irq[-%u] intid=%u el=%u elr=%llx spsr=%llx\n", i, r.intid,
                                 r.el, (unsigned long long)r.elr, (unsigned long long)r.spsr);
                }
                dump_fault_walk(fault_addr);
                {
                    uint64_t ipa = 0;
                    uint32_t ifsc = 0;
                    if (translate(trap_pc, false, false, &ipa, &ifsc) && host->read_mem) {
                        const uint64_t w0 = host->read_mem(host->opaque, ipa, 4);
                        const uint64_t w1 = host->read_mem(host->opaque, ipa + 4, 4);
                        std::fprintf(stderr,
                                     "xlt:   nested insn pc=%016llx pa=%016llx w0=%08llx w1=%08llx\n",
                                     (unsigned long long)trap_pc, (unsigned long long)ipa,
                                     (unsigned long long)w0, (unsigned long long)w1);
                    }
                }
            }
            if (nested_exceptions >= kNestedExceptionLimit) {
                regs->halted = 1;
                if (halt_diag())
                    std::fprintf(stderr, "xlt: HALT-SET-P2-NESTED pc=%016llx\n",
                                 (unsigned long long)regs->pc);
                regs->exit_code = 70;
                exit_reason = JitExitReason::kNormal;
                return;
            }
        }
        const unsigned from_el = current_el();
        const bool from_spx = uses_sp_elx();
        /* First-exception record: keep the very first synchronous/IRQ entries
         * per vCPU so the entry that starts a nested cascade is distinguishable
         * from the suppressed secondaries. */
        if (exc_prints < 2) {
            const uint64_t spsr_now = pack_spsr();
            const uint64_t sp_now = regs->sp;
            const uint64_t sp0 = from_spx ? sp_el0 : sp_now;
            const uint64_t sp1 = from_spx ? sp_now : sp_el1;
            std::fprintf(stderr,
                         "xlt: FIRST-EXC cpu=%u ec=%x iss=%x elr=%llx spsr=%llx far=%llx "
                         "sp_el0=%llx sp_el1=%llx vec=%03llx el=%u in_exc=%u\n",
                         cpu_index, ec, iss, (unsigned long long)trap_pc,
                         (unsigned long long)spsr_now,
                         (unsigned long long)(set_far ? fault_addr : far),
                         (unsigned long long)sp0, (unsigned long long)sp1,
                         (unsigned long long)(from_el == 0 ? 0x400 : (from_spx ? 0x200 : 0x000)),
                         from_el, 0u);
            exc_prints++;
            if (!from_spx ? sp_now == 0 : false) {
                if (getenv("XLT_PARK_SP0") != nullptr) {
                    std::fprintf(stderr, "xlt: park cpu=%u null SP_EL0 at ec=%x pc=%llx\n",
                                 cpu_index, ec, (unsigned long long)trap_pc);
                    regs->halted = 1;
                    if (halt_diag())
                        std::fprintf(stderr, "xlt: HALT-SET-P2-SP0 pc=%016llx\n",
                                     (unsigned long long)regs->pc);
                    regs->exit_code = 70;
                    exit_reason = JitExitReason::kNormal;
                    return;
                }
            }
        }
        /* M1.22: an exception taken in the guarded world (GL1 or GL0) is delivered through
         * VBAR_GL1 with the GL register bank, and it enters GL1 (TCG helper.c
         * arm_is_guarded path).  The unguarded EL1 bank must not be touched. */
        const bool to_guarded = current_guarded();
        save_active_sp();
        elr_src_why = "exc";
        elr_src_pc = trap_pc;
        elr_src_val = trap_pc;
        const uint32_t packed_spsr = pack_spsr();
        const uint64_t packed_esr = (static_cast<uint64_t>(ec) << 26) | (1ULL << 25) |
                                    (static_cast<uint64_t>(iss) & 0x1ffffffu);
        if (to_guarded) {
            gxf_regs[kVregElrGl11] = trap_pc;
            gxf_regs[kVregSpsrGl11] = packed_spsr;
            gxf_regs[kVregEsrGl11] = packed_esr;
            if (set_far)
                gxf_regs[kVregFarGl11] = fault_addr;
            guarded = true;
            gxf_regs[kVregGxfStatus] |= 1ull;
        } else {
            elr = trap_pc;
            spsr = packed_spsr;
            esr = packed_esr;
            if (set_far)
                far = fault_addr;
            guarded = false;
            gxf_regs[kVregGxfStatus] &= ~1ull;
        }
        sync_sprr_slot(false);
        const uint64_t offset = from_el == 0 ? 0x400 : (from_spx ? 0x200 : 0x000);
        static const bool p2_exc_log = std::getenv("XLT_P2_EXC") != nullptr;
        if (p2_exc_log)
            fprintf(
                stderr,
                "P2EXC ec=%x pc=%llx el=%u spx=%u sp=%llx sp1=%llx sp0=%llx pstate=%x far=%llx\n",
                ec, (unsigned long long)trap_pc, from_el, (unsigned)from_spx,
                (unsigned long long)regs->sp, (unsigned long long)sp_el1,
                (unsigned long long)sp_el0, (unsigned)pstate, (unsigned long long)fault_addr);
        /* EL1h, DAIF masked, IL clear; PAN preserved/set per SPAN; SSBS per DSSBS;
         * NZCV cleared (QEMU take_aarch64_exception). */
        enter_exception_pstate(0x3c0u | 0x5u, sctlr);
        load_active_sp();
        const uint64_t vec = to_guarded ? gxf_regs[kVregVbarGl11] : vbar;
        /* Same story as the PC ring above: once a nested exception had happened this printed
         * one synchronous stderr line for every later exception (83k lines in t178as). */
        static const bool vec_trace_log = std::getenv("XLT_VEC_TRACE") != nullptr;
        if (vec_trace_log)
            std::fprintf(stderr,
                         "xlt: vec pc=%016llx base=%016llx off=%03llx guarded=%d gl=%d "
                         "vbar=%016llx vbar_gl1=%016llx\n",
                         (unsigned long long)((vec & ~0x7ffULL) + offset),
                         (unsigned long long)(vec & ~0x7ffULL), (unsigned long long)offset,
                         to_guarded ? 1 : 0, guarded ? 1 : 0, (unsigned long long)vbar,
                         (unsigned long long)gxf_regs[kVregVbarGl11]);
        regs->pc = (vec & ~0x7ffULL) + offset;
        has_exception = true;
        in_exception = true;
    }

    /* QEMU EXCP_GXF_ABORT entry (target/arm/helper.c:arm_cpu_do_interrupt_aarch64):
     * unguarded fetch of a GL-executable page enters the guarded world at GXF_ABORT_EL1
     * with IFSC = (level & 3) | (0x3 << 2) (ARMFault_GXF_Abort). */
    void deliver_gxf_abort(uint64_t fault_pc, uint64_t address, uint32_t fsc)
    {
        const bool from_el0 = current_el() == 0;
        const uint32_t ec = from_el0 ? 0x20u : 0x21u;
        const uint32_t iss = fsc & 0x3fu;
        const uint64_t syn = (static_cast<uint64_t>(ec) << 26) | (1ULL << 25) | iss;
        save_active_sp();
        gxf_regs[15 /* kVregElrGl11 */] = fault_pc;
        gxf_regs[13 /* kVregSpsrGl11 */] = pack_spsr();
        gxf_regs[9 /* kVregAspsrGl11 */] &= ~1ULL;
        esr = syn;
        far = address;
        gxf_regs[14 /* kVregEsrGl11 */] = syn;
        gxf_regs[16 /* kVregFarGl11 */] = address;
        /* EL1h, DAIF masked; PAN/SSBS/NZCV as for any exception entry. */
        enter_exception_pstate(0x3c5u, sctlr);
        gxf_regs[2 /* kVregGxfStatus */] |= 1ULL;
        guarded = true;
        regs->sp = gxf_regs[10 /* kVregSpGl11 */];
        regs->pc = gxf_regs[4 /* kVregGxfAbort */];
        P2DBG(inv_gxf);
        invalidate_tlb();
        has_exception = true;
        in_exception = true;
        in_exc_kind = 0;
    }

    void deliver_fault(bool instruction, uint64_t fault_pc, uint64_t address, bool write,
                       uint32_t fsc)
    {
        if (instruction && (fsc & kFscGxfAbortFlag) != 0) {
            static const bool p2_fault_log = std::getenv("XLT_P2_FAULT") != nullptr;
            if (p2_fault_log) {
                fprintf(stderr,
                        "P2FAULT gxf_abort pc=%llx far=%llx fsc=%x el=%u abort_vec=%llx\n",
                        (unsigned long long)fault_pc, (unsigned long long)address, fsc & 0x3fu,
                        current_el(), (unsigned long long)gxf_regs[4 /* kVregGxfAbort */]);
            }
            deliver_gxf_abort(fault_pc, address, fsc);
            return;
        }
        const bool from_el0 = current_el() == 0;
        const uint32_t ec = instruction ? (from_el0 ? 0x20 : 0x21) : (from_el0 ? 0x24 : 0x25);
        static const bool p2_fault_log2 = std::getenv("XLT_P2_FAULT") != nullptr;
        if (p2_fault_log2) {
            fprintf(stderr,
                    "P2FAULT ec=%x pc=%llx far=%llx fsc=%x el=%u sctlr=%llx ttbr0=%llx "
                    "ttbr1=%llx tcr=%llx vbar=%llx sp=%llx\n",
                    ec, (unsigned long long)fault_pc, (unsigned long long)address, fsc,
                    current_el(), (unsigned long long)sctlr, (unsigned long long)ttbr0,
                    (unsigned long long)ttbr1, (unsigned long long)tcr, (unsigned long long)vbar,
                    (unsigned long long)regs->sp);
        }
        static const bool gxf_fault_log2 = std::getenv("XLT_GXF_FAULT") != nullptr;
        if (gxf_fault_log2) {
            /* Guarded-world fault diagnosis: which vector base takes it, the S1 walk of the
             * faulting address, and the instruction that faulted. */
            const bool g = current_guarded();
            std::fprintf(stderr,
                         "xlt: GXFFAULT cpu=%u pc=%016llx far=%016llx write=%u insn=%u ec=%x "
                         "fsc=%x guarded=%u el0g=%u el=%u vec=%016llx vbar=%016llx "
                         "ttbr0=%016llx ttbr1=%016llx tcr=%016llx sp=%016llx\n",
                         cpu_index, (unsigned long long)fault_pc, (unsigned long long)address,
                         write ? 1u : 0u, instruction ? 1u : 0u, ec, fsc, g ? 1u : 0u,
                         guarded_el0 ? 1u : 0u, current_el(),
                         (unsigned long long)(g ? gxf_regs[kVregVbarGl11] : vbar),
                         (unsigned long long)vbar, (unsigned long long)ttbr0,
                         (unsigned long long)ttbr1, (unsigned long long)tcr,
                         (unsigned long long)regs->sp);
            dump_fault_walk(address);
            uint64_t ipa = 0;
            uint32_t ifsc = 0;
            std::fprintf(stderr,
                         "xlt: GXFFAULT regs x0=%016llx x1=%016llx x2=%016llx x3=%016llx "
                         "pstate=%08x sctlr=%016llx sprr_en=%u\n",
                         (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                         (unsigned long long)regs->x[2], (unsigned long long)regs->x[3], pstate,
                         (unsigned long long)sctlr, sprr_enabled() ? 1u : 0u);
            if (translate(fault_pc, false, true, &ipa, &ifsc) && host->read_mem) {
                std::fprintf(stderr, "xlt: GXFFAULT insn pc=%016llx pa=%016llx word=%08llx\n",
                             (unsigned long long)fault_pc, (unsigned long long)ipa,
                             (unsigned long long)host->read_mem(host->opaque, ipa, 4));
                for (unsigned i = 0; i < 8; i++) {
                    const uint64_t w = host->read_mem(host->opaque, ipa + 4 * i, 4);
                    std::fprintf(stderr, "xlt: GXFFAULT code[%u] %08llx\n", i,
                                 (unsigned long long)w);
                }
            }
        }
        take_exception(ec, (write ? 0x40u : 0u) | (fsc & 0x3f), fault_pc, address, true);
    }

    /* Natural alignment is a precondition for atomics and for exclusive
     * accesses.  Arm ARM: for STXR an alignment fault is guaranteed when
     * AArch64_ExclusiveMonitorsPass() is TRUE; otherwise it is IMPLEMENTATION
     * DEFINED, and (like QEMU/TCG) we return status 1 without a fault.  LSE
     * atomics always fault.  Returns true when a fault was delivered. */
    bool alignment_fault(uint64_t addr, unsigned size, bool write)
    {
        if ((addr & (size - 1)) == 0)
            return false;
        deliver_fault(false, cur_pc, addr, write, 0x21);
        return true;
    }

    void deliver_illegal_state(uint64_t pc)
    {
        log_undef_diag("illegal_state", pc, pstate, 0x0eu);
        take_exception(0x0e, 0, pc, 0, false);
    }

    /* Vector offsets in the 2 KiB-aligned VBAR_EL1 table (ARMv8-A exception model): the
     * four groups are "current EL with SP_EL0", "current EL with SP_ELx", "lower EL using
     * AArch64" and "lower EL using AArch32", 0x200 apart; IRQ is 0x080 into a group and FIQ
     * 0x100.  The engine executes the guest at EL0/EL1 only (no stage-2, HCR_EL2.VM == 0),
     * so VBAR_EL1 is the single modelled vector base and an EL2/EL3 source cannot occur
     * (it would be treated as EL1h). */
    static constexpr uint32_t kVectorIrqOffset = 0x080;
    static constexpr uint32_t kVectorFiqOffset = 0x100;
    static constexpr uint32_t kVectorGroupSameElSp0 = 0x000;
    static constexpr uint32_t kVectorGroupSameElSpx = 0x200;
    static constexpr uint32_t kVectorGroupLowerA64 = 0x400;

    uint64_t async_vector_pc(bool fiq, unsigned from_el, bool from_spx) const
    {
        const uint32_t base = fiq ? kVectorFiqOffset : kVectorIrqOffset;
        uint32_t group = kVectorGroupSameElSpx;
        if (from_el == 0)
            group = kVectorGroupLowerA64;
        else if (!from_spx)
            group = kVectorGroupSameElSp0;
        const uint64_t vec = current_guarded() ? gxf_regs[kVregVbarGl11] : vbar;
        return (vec & ~0x7ffULL) + base + group;
    }

    /* Shared IRQ/FIQ entry: park the interrupted PC/PSTATE in ELR_EL1/SPSR_EL1, enter EL1h
     * with DAIF masked (PAN is inherited from the interrupted PSTATE unless
     * SCTLR_EL1.SPAN clears it), mount the handler stack bank and return the vector to
     * branch to.  The internal GIC and the external-line paths both use this so the two
     * cannot drift apart. */
    uint64_t enter_irq_exception(bool fiq, unsigned from_el)
    {
        const bool to_guarded = current_guarded();
        const uint32_t packed_spsr = pack_spsr();
        elr_src_why = "irq";
        elr_src_pc = regs->pc;
        elr_src_val = regs->pc;
        if (to_guarded) {
            gxf_regs[kVregSpsrGl11] = packed_spsr;
            gxf_regs[kVregElrGl11] = regs->pc;
            guarded = true;
            gxf_regs[kVregGxfStatus] |= 1ull;
        } else {
            spsr = packed_spsr;
            elr = regs->pc;
            guarded = false;
            gxf_regs[kVregGxfStatus] &= ~1ull;
        }
        sync_sprr_slot(false);
        if (from_el == 0) {
            save_active_sp();
            enter_exception_pstate(0x3c0u | 0x5u, sctlr);
            load_active_sp();
            return async_vector_pc(fiq, from_el, true);
        }
        /* Exception entry from EL1 selects the current-EL stack bank: an
         * EL1t source must run the handler on SP_EL1, and ERET must restore
         * SP_EL0 for the interrupted EL1t frame.  For EL1h the same bank is
         * reused and the handler epilogue restores it. */
        const bool from_spx = uses_sp_elx();
        save_active_sp();
        enter_exception_pstate(0x3c5u, sctlr);
        if (!from_spx)
            load_active_sp();
        return async_vector_pc(fiq, from_el, from_spx);
    }

    /* External GIC (M1.2): the host owns the controller and has already acknowledged the
     * source, so delivery reuses the architectural entry above but reads/writes no internal
     * GIC or timer state. */
    void take_external_line(bool fiq)
    {
        const unsigned from_el = current_el();
        if (exc_prints < 2) {
            std::fprintf(stderr,
                         "xlt: FIRST-%s(ext) cpu=%u elr=%llx spsr=%llx el=%u in_exc=%u\n",
                         fiq ? "FIQ" : "IRQ", cpu_index, (unsigned long long)regs->pc,
                         (unsigned long long)pack_spsr(), from_el,
                         static_cast<unsigned>(in_exception));
            exc_prints++;
        }
        in_exception = true;
        in_exc_kind = 1; /* asynchronous handler */
        irq_seq++;
        regs->pc = enter_irq_exception(fiq, from_el);
        has_exception = true;
    }

    /* M1.2: latch one CPU line level from the host.  The values are only consulted in
     * external_gic mode; internal mode keeps driving its own embedded GIC. */
    void set_irq_level(bool fiq, bool level)
    {
        if (fiq)
            ext_fiq_line = level;
        else
            ext_irq_line = level;
        if (hwmmu_vcpu != nullptr) {
            KvmVcpuCtrl *c = hwmmu_vcpu->ctrl();
            const uint32_t bit = fiq ? 1u : 2u;
            if (level)
                __atomic_fetch_or(&c->hw_irq_pending, bit, __ATOMIC_RELEASE);
            else
                __atomic_fetch_and(&c->hw_irq_pending, ~bit, __ATOMIC_RELEASE);
        }
    }

    /* Take the highest-priority pending interrupt at this block boundary.  FIQ wins over IRQ,
     * as on a real core.  External mode consults only the host-driven lines; internal mode
     * keeps polling the embedded GIC. */
    bool take_pending_interrupt()
    {
        /* Interrupt delivery is gated by PSTATE.DAIF only, never by the engine's
         * exception bookkeeping: firmware handlers are allowed to leave the exception
         * state through a plain RET into their own exit sequence (the bootROM SVC #3
         * handler jumps into iBoot and only ERETs much later), and suppressing
         * interrupts for that whole window starves every timer tick -- the ACCEPT's
         * WFE loops then spin forever.  A nested IRQ overwrites ELR/SPSR exactly as it
         * does on hardware, which is why handlers mask DAIF before touching them. */
        if (external_gic()) {
            if (ext_fiq_line && (pstate & 0x40u) == 0) { /* PSTATE.F */
                take_external_line(true);
                return true;
            }
            if (ext_irq_line && (pstate & 0x80u) == 0) { /* PSTATE.I */
                take_external_line(false);
                return true;
            }
            return false;
        }
        if ((pstate & 0x80u) != 0)
            return false;
        uint32_t irq = 0;
        if (gic_irq_pending(&irq)) {
            take_irq(irq);
            return true;
        }
        return false;
    }

    /* A WFI/WFE wake-up is an *event*, not an exception: on ARM a PE in a wait state
     * wakes on a physical IRQ/FIQ assertion even when PSTATE masks that line (the
     * exception itself is only taken later, once the mask is clear).  Modelling only the
     * masked path here parked every guest that waits on a masked line while an idle loop
     * re-arms it -- the iOS boot chain does exactly that around the SEP mailbox.
     */
    bool wake_event_pending() const
    {
        return external_gic() && (ext_irq_line || ext_fiq_line);
    }

    void take_irq(uint32_t intid)
    {
        const unsigned from_el = current_el();
        if (exc_prints < 2) {
            const uint64_t spsr_now = pack_spsr();
            const bool spx_now = uses_sp_elx();
            const uint64_t sp_now = regs->sp;
            std::fprintf(stderr,
                         "xlt: FIRST-IRQ cpu=%u intid=%u elr=%llx spsr=%llx far=%llx "
                         "sp_el0=%llx sp_el1=%llx vec=%03x el=%u in_exc=%u\n",
                         cpu_index, intid, (unsigned long long)regs->pc,
                         (unsigned long long)spsr_now, (unsigned long long)far,
                         (unsigned long long)(spx_now ? sp_el0 : sp_now),
                         (unsigned long long)(spx_now ? sp_now : sp_el1),
                         from_el == 0 ? 0x480 : (spx_now ? 0x280 : 0x080), from_el,
                         static_cast<unsigned>(in_exception));
            exc_prints++;
        }
        irq_ring[irq_ring_pos % 8] = IrqRec{intid, from_el, regs->pc, spsr = pack_spsr()};
        irq_ring_pos++;
        in_exception = true;
        in_exc_kind = 1;
        irq_seq++;
        static const bool irq_life = getenv("XLT_IRQ_LIFE") != nullptr;
        if (irq_life && irq_seq <= 64) {
            const uint32_t before = gic_pending_word(intid / 32);
            std::fprintf(stderr,
                         "P2IRQLIFE seq=%u event=deliver id=%u before=%08x after=%08x "
                         "active=%d line=%d elr=%llx pstate=%x sp=%llx\n",
                         irq_seq, intid, before, before,
                         (intid < kGicIntids && active[intid]) ? 1 : 0, timer_line(intid) ? 1 : 0,
                         (unsigned long long)elr, pstate, (unsigned long long)regs->sp);
        }
        regs->pc = enter_irq_exception(false, from_el);
        has_exception = true;
    }

    bool read_data(uint64_t address, unsigned size, uint64_t *value)
    {
        if (hwmmu_audit_enabled())
            hwmmu_audit_data_access(cpu_index, cpu_index >= 8u, address, cur_pc, false, false,
                                    current_el());
        uint64_t result = 0;
        /* Keep a device access as one transaction: splitting a 32-bit PL011 write into four
         * byte writes would enqueue three NUL characters after the real byte. */
        if (access_span_ok(address, size)) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            WalkExtra extra;
            if (!translate(address, false, false, &pa, &fsc, -1, &extra)) {
                last_fault_write = false;
                last_fault_fsc = fsc;
                deliver_fault(false, cur_pc, address, false, fsc);
                return false;
            }
            /* Warm the JIT SoftTLB as well: the interpreter and translated blocks share the
             * same translation cache, and a later block must not re-walk a hot page. */
            soft_tlb_fill(address, pa, extra.read_ok, extra.write_ok);
            if (!phys_ok(pa, size)) {
                /* The translation produced a PA that is neither RAM nor a known device.
                 * This is a guest data abort; it must never reach the host address space. */
                last_fault_write = false;
                last_fault_fsc = 0x06;
                deliver_fault(false, cur_pc, address, true, 0x06);
                return false;
            }
            uint8_t bytes[8] = {};
            if (read_phys(pa, size, bytes) != size) {
                if (error_on_phys_failure())
                    return false;
            }
            for (unsigned i = 0; i < size; i++)
                result |= static_cast<uint64_t>(bytes[i]) << (8 * i);
            *value = result;
            return true;
        }
        for (unsigned i = 0; i < size; i++) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            if (!translate(address + i, false, false, &pa, &fsc)) {
                last_fault_write = false;
                last_fault_fsc = fsc;
                deliver_fault(false, cur_pc, address + i, false, fsc);
                return false;
            }
            if (!phys_ok(pa, 1)) {
                last_fault_write = false;
                last_fault_fsc = 0x06;
                deliver_fault(false, cur_pc, address + i, true, 0x06);
                return false;
            }
            uint8_t byte = 0;
            read_phys(pa, 1, &byte);
            result |= static_cast<uint64_t>(byte) << (8 * i);
        }
        *value = result;
        return true;
    }

    /* XLT_FATAL_DUMP: dump the 64 bytes around a faulting PC, translated through the
     * engine's own stage-1 tables (the accel-side host cannot walk guest page tables from
     * its thread), plus x8/x9.  Off by default: bring-up triage only. */
    void dump_fatal_context(uint64_t fault_pc)
    {
        /* M1.27: the XLT_LAST_PCS ring is the quickest way to see what the POST ran. */
        {
            const char *lp = getenv("XLT_LAST_PCS");
            if (lp != nullptr && lp[0] != '\0')
                xlt_last_pcs_dump();
        }
        const char *env = getenv("XLT_FATAL_DUMP");
        if (env == nullptr || env[0] == '\0' || strcmp(env, "0") == 0)
            return;
        fprintf(stderr, "xlt-faultinfo: pc=0x%016llx x8=0x%016llx x9=0x%016llx el=%u\n",
                (unsigned long long)fault_pc, (unsigned long long)regs->x[8],
                (unsigned long long)regs->x[9], current_el());
        const uint64_t dump_base = fault_pc & ~static_cast<uint64_t>(7);
        for (unsigned off = 0; off < 64; off += 8) {
            const uint64_t dump_addr = dump_base + off;
            uint64_t dump_value = 0;
            if (read_data(dump_addr, 8, &dump_value)) {
                fprintf(stderr, "xlt-faultbytes: 0x%016llx = 0x%016llx\n",
                        (unsigned long long)dump_addr, (unsigned long long)dump_value);
            } else {
                fprintf(stderr, "xlt-faultbytes: 0x%016llx unreadable\n",
                        (unsigned long long)dump_addr);
            }
        }
    }

    bool write_data(uint64_t address, unsigned size, uint64_t value)
    {
        if (hwmmu_audit_enabled())
            hwmmu_audit_data_access(cpu_index, cpu_index >= 8u, address, cur_pc, true, false,
                                    current_el());
        store_trace(cur_pc, address, size, value);
        if (access_span_ok(address, size)) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            WalkExtra extra;
            if (!translate(address, true, false, &pa, &fsc, -1, &extra)) {
                last_fault_write = true;
                last_fault_fsc = fsc;
                deliver_fault(false, cur_pc, address, true, fsc);
                return false;
            }
            soft_tlb_fill(address, pa, extra.read_ok, extra.write_ok);
            if (!phys_ok(pa, size)) {
                last_fault_write = true;
                last_fault_fsc = 0x06;
                deliver_fault(false, cur_pc, address, true, 0x06);
                return false;
            }
            if (xlt_excl_active)
                xlt_excl_invalidate(pa, size);
            write_phys(pa, size, value);
            return true;
        }
        for (unsigned i = 0; i < size; i++) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            if (!translate(address + i, true, false, &pa, &fsc)) {
                last_fault_write = true;
                last_fault_fsc = fsc;
                deliver_fault(false, cur_pc, address + i, true, fsc);
                return false;
            }
            if (!phys_ok(pa, 1)) {
                last_fault_write = true;
                last_fault_fsc = 0x06;
                deliver_fault(false, cur_pc, address + i, true, 0x06);
                return false;
            }
            if (xlt_excl_active)
                xlt_excl_invalidate(pa, 1);
            write_phys(pa, 1, static_cast<uint8_t>(value >> (8 * i)));
        }
        return true;
    }


    /* ---- M1.32cg (t171): guest LSE atomics, shared by the interpreter and the JIT ------- */

    /* Translate and permission-check an LSE read-modify-write, delivering the same guest
     * faults as the legacy read_data/write_data sequence.  Returns the writable host bytes
     * of plain RAM through host_out:
     *   0 = host pointer ready (the caller performs the host atomic)
     *   1 = guest fault delivered (the instruction must not write its destination register)
     *   2 = not host-atomicable (device window, read-only RAM, cross-page span): the caller
     *       falls back to the legacy sequence so device and pflash semantics stay unchanged. */
    /* LSE access fault: the interpreter delivers it immediately, a JIT block records it as a
     * pending synchronous fault and exits to the dispatcher (same handoff as mmu_slow_*). */
    void lse_access_fault(uint64_t address, bool write, uint32_t fsc)
    {
        last_fault_write = write;
        last_fault_fsc = fsc;
        if (lse_jit_caller) {
            const bool from_el0 = current_el() == 0;
            const uint32_t ec = from_el0 ? 0x24u : 0x25u;
            record_sync_fault(ec, (write ? 0x40u : 0u) | (fsc & 0x3fu), cur_pc, address, true);
        } else {
            deliver_fault(false, cur_pc, address, write, fsc);
        }
    }

    /* Fallback access for windows that are not host-atomicable (device, read-only RAM,
     * cross-page span): the JIT caller must record faults as pending (mmu_slow_*), the
     * interpreter delivers them directly. */
    bool lse_fallback_read(uint64_t address, unsigned size, uint64_t *value)
    {
        return lse_jit_caller ? mmu_slow_read(address, size, cur_pc, value)
                              : read_data(address, size, value);
    }

    bool lse_fallback_write(uint64_t address, unsigned size, uint64_t value)
    {
        return lse_jit_caller ? mmu_slow_write(address, size, cur_pc, value)
                              : write_data(address, size, value);
    }

    static constexpr uint64_t kLsePaDeferred = ~0ULL;

    uint64_t resolve_lse_pa(uint64_t address, uint64_t pa, const uint8_t *host_bytes,
                            unsigned size)
    {
        if (pa != kLsePaDeferred)
            return pa;
        uint64_t resolved = 0;
        if (host_bytes != nullptr && ram_host_to_pa(host_bytes, size, &resolved))
            return resolved;
        return excl_key(address);
    }

    int lse_host_target(uint64_t address, unsigned size, uint8_t **host_out, uint64_t *pa_out)
    {
        if (hwmmu_audit_enabled())
            hwmmu_audit_data_access(cpu_index, cpu_index >= 8u, address, cur_pc, true,
                                    lse_jit_caller, current_el());
        *host_out = nullptr;
        if (!access_span_ok(address, size))
            return 2;
        if (lse_softtlb_en_ && soft_tlb != nullptr && size > 0 &&
            ((address & 0xfffULL) + size) <= 0x1000ULL) {
            const uint8_t mode = mmu_mode();
            if (mode >= 1 && mode <= 3) {
                if (remote_tlbi_seq.load(std::memory_order_acquire) != applied_tlbi_seq)
                    drain_remote_tlbi();
                const uint64_t canon_va = untag_va(address, false);
                const uint64_t sext48 =
                    static_cast<uint64_t>(static_cast<int64_t>(canon_va << 16) >> 16);
                if (canon_va == sext48) {
                    const uint64_t va_page = canon_va & ~0xfffULL;
                    const bool use_ttbr1 = ((canon_va >> 55) & 1u) != 0;
                    const uint64_t *ep_field =
                        (mode == 3)
                            ? (use_ttbr1 ? &soft_tlb->tlb_epoch_el0_hi : &soft_tlb->tlb_epoch_el0)
                            : (use_ttbr1 ? &soft_tlb->tlb_epoch_hi : &soft_tlb->tlb_epoch);
                    const uint64_t expected_gen =
                        __atomic_load_n(ep_field, __ATOMIC_ACQUIRE) |
                        ((asid_for_va(va_page) & 0xffffULL) << kSoftTlbAsidShift);
                    const JitTlbEntry &e =
                        soft_tlb->tables[mode - 1][(va_page >> 12) & kSoftTlbMask];
                    const uint64_t tr = __atomic_load_n(&e.tag_r, __ATOMIC_ACQUIRE);
                    const uint64_t tw = __atomic_load_n(&e.tag_w, __ATOMIC_ACQUIRE);
                    if (tr == va_page && tw == va_page &&
                        __atomic_load_n(&e.gen, __ATOMIC_ACQUIRE) == expected_gen) {
                        *host_out = reinterpret_cast<uint8_t *>(
                            static_cast<uintptr_t>(static_cast<intptr_t>(canon_va) + e.addend));
                        if (pa_out != nullptr)
                            *pa_out = kLsePaDeferred;
                        return 0;
                    }
                }
            }
        }
        uint64_t pa = 0;
        uint32_t fsc = 0;
        WalkExtra extra;
        if (!translate(address, false, false, &pa, &fsc, -1, &extra)) {
            lse_access_fault(address, false, fsc);
            return 1;
        }
        soft_tlb_fill(address, pa, extra.read_ok, extra.write_ok);
        if (!phys_ok(pa, size)) {
            lse_access_fault(address, false, 0x06);
            return 1;
        }
        uint64_t pa_w = 0;
        uint32_t fsc_w = 0;
        WalkExtra extra_w;
        if (!translate(address, true, false, &pa_w, &fsc_w, -1, &extra_w)) {
            lse_access_fault(address, true, fsc_w);
            return 1;
        }
        soft_tlb_fill(address, pa_w, extra_w.read_ok, extra_w.write_ok);
        if (!phys_ok(pa_w, size)) {
            lse_access_fault(address, true, 0x06);
            return 1;
        }
        uint8_t *host_bytes = nullptr;
        if (ram_readonly(pa_w, size) || !ram_lookup(pa_w, size, &host_bytes))
            return 2;
        *host_out = host_bytes;
        if (pa_out != nullptr)
            *pa_out = pa_w;
        return 0;
    }

    /* Diagnostics after a successful host atomic: the same store trace and CAS shadow the
     * legacy write_data path performed, plus the exclusive-monitor invalidation a guest
     * atomic performs on every PE's reservation. */
    void lse_host_note(uint64_t address, uint64_t pa, const uint8_t *host_bytes, unsigned size,
                       uint64_t old, uint64_t nv)
    {
        const bool excl_on = __atomic_load_n(&xlt_excl_active, __ATOMIC_ACQUIRE) != 0u;
        if (__builtin_expect(!store_trace_cfg_.on && !cas_shadow_on() && !excl_on, 1))
            return;
        const uint64_t real_pa = resolve_lse_pa(address, pa, host_bytes, size);
        if (__builtin_expect(store_trace_cfg_.on, 0))
            store_trace(cur_pc, address, size, nv);
        if (__builtin_expect(cas_shadow_on(), 0)) {
            uint8_t old_bytes[8] = {};
            for (unsigned i = 0; i < size && i < 8; i++)
                old_bytes[i] = static_cast<uint8_t>(old >> (8 * i));
            cas_shadow_on_read(real_pa, size, old_bytes);
            cas_shadow_on_write(real_pa, size, nv);
        }
        if (excl_on)
            xlt_excl_invalidate(real_pa, size);
    }

    /* LSE atomic add/clr/eor/set/smax/smin/umax/umin/swp.  Returns false on a guest fault. */
    bool lse_atomic_rmw(uint64_t address, unsigned size, unsigned op, unsigned order, uint64_t src,
                        uint64_t *old_out)
    {
        uint8_t *host_bytes = nullptr;
        uint64_t pa = 0;
        const int st = lse_host_target(address, size, &host_bytes, &pa);
        if (st == 1)
            return false;
        uint64_t old = 0;
        if (st == 2) {
            if (!lse_fallback_read(address, size, &old))
                return false;
            const uint64_t nv = xlt_lse_op(op, size, old, src);
            xlt_excl_invalidate(excl_key(address), size);
            if (!lse_fallback_write(address, size, nv))
                return false;
            *old_out = old;
            return true;
        }
        const int mo = lse_host_order(order);
        const int fo = lse_host_fail_order(order);
        switch (size) {
        case 1: old = lse_host_rmw<uint8_t>(host_bytes, op, src, mo, fo); break;
        case 2:
            old = lse_host_rmw<uint16_t>(reinterpret_cast<uint16_t *>(host_bytes), op, src, mo, fo);
            break;
        case 4:
            old = lse_host_rmw<uint32_t>(reinterpret_cast<uint32_t *>(host_bytes), op, src, mo, fo);
            break;
        case 8:
            old = lse_host_rmw<uint64_t>(reinterpret_cast<uint64_t *>(host_bytes), op, src, mo, fo);
            break;
        default: return false;
        }
        lse_host_note(address, pa, host_bytes, size, old, xlt_lse_op(op, size, old, src));
        *old_out = old;
        return true;
    }

    /* LSE CAS: *old_out is the value the comparand was checked against and *wrote_out says
     * whether the new value was stored.  On a guest fault the caller leaves the instruction. */
    bool lse_atomic_cas(uint64_t address, unsigned size, unsigned order, uint64_t cmp,
                        uint64_t newv, uint64_t *old_out, uint32_t *wrote_out)
    {
        uint8_t *host_bytes = nullptr;
        uint64_t pa = 0;
        const int st = lse_host_target(address, size, &host_bytes, &pa);
        if (st == 1)
            return false;
        uint64_t old = 0;
        bool wrote = false;
        if (st == 2) {
            if (!lse_fallback_read(address, size, &old))
                return false;
            if (xlt_lse_cas_match(size, old, cmp)) {
                xlt_excl_invalidate(excl_key(address), size);
                if (!lse_fallback_write(address, size, newv))
                    return false;
                wrote = true;
            }
        } else {
            const int mo = lse_host_order(order);
            const int fo = lse_host_fail_order(order);
            switch (size) {
            case 1: old = lse_host_cas<uint8_t>(host_bytes, cmp, newv, mo, fo, &wrote); break;
            case 2:
                old = lse_host_cas<uint16_t>(reinterpret_cast<uint16_t *>(host_bytes), cmp, newv,
                                             mo, fo, &wrote);
                break;
            case 4:
                old = lse_host_cas<uint32_t>(reinterpret_cast<uint32_t *>(host_bytes), cmp, newv,
                                             mo, fo, &wrote);
                break;
            case 8:
                old = lse_host_cas<uint64_t>(reinterpret_cast<uint64_t *>(host_bytes), cmp, newv,
                                             mo, fo, &wrote);
                break;
            default: return false;
            }
            if (wrote)
                lse_host_note(address, pa, host_bytes, size, old, newv);
        }
        *old_out = old;
        if (wrote_out != nullptr)
            *wrote_out = wrote ? 1u : 0u;
        return true;
    }

    /* LSE CASP: size is bytes per half (4 or 8); the access is 2*size bytes and must be
     * single-copy atomic.  old_lo/old_hi are the values read before the compare. */
    bool lse_atomic_casp(uint64_t address, unsigned size, unsigned order, uint64_t cmp_lo,
                         uint64_t cmp_hi, uint64_t new_lo, uint64_t new_hi, uint64_t *old_lo_out,
                         uint64_t *old_hi_out, uint32_t *wrote_out)
    {
        if (size != 4 && size != 8)
            return false;
        uint8_t *host_bytes = nullptr;
        uint64_t pa = 0;
        const int st = lse_host_target(address, 2 * size, &host_bytes, &pa);
        if (st == 1)
            return false;
        const uint64_t mask = size == 8 ? ~0ull : 0xffffffffull;
        uint64_t old_lo = 0;
        uint64_t old_hi = 0;
        bool wrote = false;
        if (st == 2) {
            /* A 16-byte fallback pair must still be atomic with respect to other CASP
             * pairs, so the read-compare-write is serialized by the same host lock the
             * unaligned / non-x86 16-byte CASP uses. */
            static std::mutex pair_lock;
            std::unique_lock<std::mutex> pair_guard(pair_lock, std::defer_lock);
            if (size == 8)
                pair_guard.lock();
            if (!lse_fallback_read(address, size, &old_lo) ||
                !lse_fallback_read(address + size, size, &old_hi))
                return false;
            if ((old_lo & mask) == (cmp_lo & mask) && (old_hi & mask) == (cmp_hi & mask)) {
                xlt_excl_invalidate(excl_key(address), 2 * size);
                if (!lse_fallback_write(address, size, new_lo) ||
                    !lse_fallback_write(address + size, size, new_hi))
                    return false;
                wrote = true;
            }
        } else if (size == 8) {
            uint64_t expect_lo = cmp_lo;
            uint64_t expect_hi = cmp_hi;
            if ((reinterpret_cast<uintptr_t>(host_bytes) & 15u) != 0) {
                /* lock cmpxchg16b requires 16-byte alignment; fall back to a host lock for
                 * the (guest) misaligned pair. */
                static std::mutex pair_lock;
                std::lock_guard<std::mutex> g(pair_lock);
                const uint64_t got_lo = *reinterpret_cast<const uint64_t *>(host_bytes);
                const uint64_t got_hi = *reinterpret_cast<const uint64_t *>(host_bytes + 8);
                if (got_lo == cmp_lo && got_hi == cmp_hi) {
                    if (__atomic_load_n(&xlt_excl_active, __ATOMIC_ACQUIRE) != 0u)
                        xlt_excl_invalidate(resolve_lse_pa(address, pa, host_bytes, 2 * size),
                                            2 * size);
                    *reinterpret_cast<uint64_t *>(host_bytes) = new_lo;
                    *reinterpret_cast<uint64_t *>(host_bytes + 8) = new_hi;
                    wrote = true;
                }
                old_lo = got_lo;
                old_hi = got_hi;
            } else {
                wrote = lse_host_cas16(reinterpret_cast<uint64_t *>(host_bytes), &expect_lo,
                                       &expect_hi, new_lo, new_hi, lse_host_order(order));
                old_lo = expect_lo;
                old_hi = expect_hi;
            }
            if (wrote) {
                const uint64_t pa_hi = (pa == kLsePaDeferred) ? kLsePaDeferred : (pa + 8);
                lse_host_note(address, pa, host_bytes, 8, old_lo, new_lo);
                lse_host_note(address + 8, pa_hi, host_bytes + 8, 8, old_hi, new_hi);
            }
        } else {
            const uint64_t expect = (cmp_lo & mask) | ((cmp_hi & mask) << 32);
            const uint64_t desired = (new_lo & mask) | ((new_hi & mask) << 32);
            bool ok = false;
            const uint64_t got = lse_host_cas<uint64_t>(reinterpret_cast<uint64_t *>(host_bytes),
                                                         expect, desired, lse_host_order(order),
                                                         lse_host_fail_order(order), &ok);
            old_lo = got & mask;
            old_hi = (got >> 32) & mask;
            wrote = ok;
            if (wrote) {
                const uint64_t pa_hi = (pa == kLsePaDeferred) ? kLsePaDeferred : (pa + 4);
                lse_host_note(address, pa, host_bytes, 4, old_lo, new_lo);
                lse_host_note(address + 4, pa_hi, host_bytes + 4, 4, old_hi, new_hi);
            }
        }
        *old_lo_out = old_lo;
        *old_hi_out = old_hi;
        if (wrote_out != nullptr)
            *wrote_out = wrote ? 1u : 0u;
        return true;
    }

    static bool error_on_phys_failure()
    {
        return true;
    }

    bool fetch(uint64_t pc, uint32_t *word)
    {
        /* XLT_FETCH_LOG_PC: one-shot look at how the given PC translates
         * (identity/paging, granule, PA).  The iBoot wait loops run at VAs whose
         * post-mortem RAM dump no longer matches the live mapping. */
        static const char *fetch_log_env = std::getenv("XLT_FETCH_LOG_PC");
        static bool fetch_logged = false;
        uint8_t bytes[4];
        for (unsigned i = 0; i < 4; i++) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            if (!translate(pc + i, false, true, &pa, &fsc)) {
                deliver_fault(true, pc, pc + i, false, fsc);
                return false;
            }
            read_phys(pa, 1, &bytes[i]);
            if (i == 0 && !fetch_logged && fetch_log_env != nullptr &&
                pc == std::strtoull(fetch_log_env, nullptr, 0)) {
                fetch_logged = true;
                std::fprintf(stderr,
                             "xlt: FETCH pc=%llx pa=%llx sctlr=%llx ttbr0=%llx ttbr1=%llx "
                             "tcr=%llx el=%u sp=%llx\n",
                             (unsigned long long)pc, (unsigned long long)pa,
                             (unsigned long long)sctlr, (unsigned long long)ttbr0,
                             (unsigned long long)ttbr1, (unsigned long long)tcr, current_el(),
                             (unsigned long long)regs->sp);
                /* The next 64 bytes through the same translation, so the wait loop can be
                 * disassembled without a live guest-RAM dump. */
                for (unsigned j = 0; j < 64; j += 4) {
                    uint8_t b[4];
                    bool ok = true;
                    for (unsigned k = 0; k < 4; k++) {
                        uint64_t p2 = 0;
                        uint32_t f2 = 0;
                        if (!translate(pc + j + k, false, true, &p2, &f2)) {
                            ok = false;
                            break;
                        }
                        read_phys(p2, 1, &b[k]);
                    }
                    std::fprintf(stderr, "xlt: FETCH+%02u %08x%s", j,
                                 ok ? (unsigned)(b[0] | (b[1] << 8) | (b[2] << 16) |
                                                 (static_cast<unsigned>(b[3]) << 24))
                                    : 0u,
                                 ok ? "" : " (unmapped)");
                    if (j % 16 == 12)
                        std::fprintf(stderr, "\n");
                }
                std::fprintf(stderr, "\n");
            }
        }
        *word = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
                (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
        return true;
    }

    bool read_flag_n() const
    {
        return (regs->nzcv & kN) != 0;
    }
    bool read_flag_z() const
    {
        return (regs->nzcv & kZ) != 0;
    }
    bool read_flag_c() const
    {
        return (regs->nzcv & kC) != 0;
    }
    bool read_flag_v() const
    {
        return (regs->nzcv & kV) != 0;
    }

    void set_flags(bool n, bool z, bool c, bool v)
    {
        regs->nzcv = (n ? static_cast<uint32_t>(kN) : 0u) | (z ? static_cast<uint32_t>(kZ) : 0u) |
                     (c ? static_cast<uint32_t>(kC) : 0u) | (v ? static_cast<uint32_t>(kV) : 0u);
    }

    bool condition(Cond cond) const
    {
        const bool n = read_flag_n();
        const bool z = read_flag_z();
        const bool c = read_flag_c();
        const bool v = read_flag_v();
        switch (cond) {
        case Cond::kEq:
            return z;
        case Cond::kNe:
            return !z;
        case Cond::kHs:
            return c;
        case Cond::kLo:
            return !c;
        case Cond::kMi:
            return n;
        case Cond::kPl:
            return !n;
        case Cond::kVs:
            return v;
        case Cond::kVc:
            return !v;
        case Cond::kHi:
            return c && !z;
        case Cond::kLs:
            return !c || z;
        case Cond::kGe:
            return n == v;
        case Cond::kLt:
            return n != v;
        case Cond::kGt:
            return !z && n == v;
        case Cond::kLe:
            return z || n != v;
        case Cond::kAl:
        case Cond::kNv:
            /* ARM ARM C1.2.4: condition 1111 (NV) behaves as always for the
             * conditional instructions (CSEL/CCMP/B.cond); QEMU's arm_test_cc
             * maps both 14 and 15 to TCG_COND_ALWAYS. */
            return true;
        }
        return false;
    }

    void add_flags(uint64_t a, uint64_t b, bool sub, bool use_carry, bool carry_in, bool w,
                   uint64_t *result)
    {
        const unsigned bits = w ? 32 : 64;
        const uint64_t mask = mask_width(bits);
        a &= mask;
        b &= mask;
        const uint64_t carry = use_carry && carry_in ? 1 : 0;
        const uint64_t b2 = sub ? (mask - b + (use_carry && !carry_in ? 1 : 0)) & mask : b;
        const uint128_t ua = a;
        const uint128_t ub = b;
        uint128_t full;
        if (sub) {
            const uint128_t subtrahend = static_cast<uint128_t>(b) + carry;
            full = (static_cast<uint128_t>(mask) + 1 + ua) - subtrahend;
            *result = static_cast<uint64_t>(full) & mask;
        } else {
            full = ua + ub + carry;
            *result = static_cast<uint64_t>(full) & mask;
        }
        const bool c = sub ? (ua >= (static_cast<uint128_t>(b) + carry)) : ((full >> bits) != 0);
        /* sext() returns the sign-extended value as uint64_t; convert through int64_t
         * before widening to int128_t, otherwise the value is interpreted as a large
         * positive number and V is never set. */
        const int128_t sa = static_cast<int64_t>(sext(a, bits));
        const int128_t sb = static_cast<int64_t>(sext(b, bits)) + static_cast<int128_t>(carry);
        const int128_t sres = static_cast<int64_t>(sext(*result, bits));
        /* ADD overflows when the operands have the same sign and the result
         * differs; SUB overflows when they differ and the result differs from
         * the first operand. */
        const bool v = sub ? ((sa >= 0) != (sb >= 0) && (sres >= 0) != (sa >= 0))
                           : ((sa >= 0) == (sb >= 0) && (sres >= 0) != (sa >= 0));
        set_flags((*result >> (bits - 1)) & 1, *result == 0, c, v);
        (void)b2;
    }

    bool execute(const Insn &insn, bool *pc_written);
    void eret()
    {
        /* M1.22: in the guarded world ERET reads ELR_GL1/SPSR_GL1 and may switch between
         * GL1 and GL0 (TCG trans_ERET/exception_return).  The unguarded EL1 pair stays
         * untouched while guarded, which is why iLLB's `msr elr_el1, xzr` cannot reach it. */
        const bool from_guarded = guarded;
        const uint64_t ret_elr = from_guarded ? gxf_regs[kVregElrGl11] : elr;
        const uint32_t saved =
            static_cast<uint32_t>(from_guarded ? gxf_regs[kVregSpsrGl11] : spsr);
        const unsigned cur_el = current_el();
        const unsigned target_el = (saved >> 2) & 3u;
        if (eret_log_ || exc_trace()) {
            static unsigned long long eret_no = 0;
            std::fprintf(stderr,
                         "xlt: ERET #%llu elr=%016llx spsr=%08x cur_el=%u target_el=%u "
                         "sp_el0=%016llx sp_el1=%016llx pstate=%03x\n",
                         eret_no++, (unsigned long long)ret_elr, saved, cur_el, target_el,
                         (unsigned long long)sp_el0, (unsigned long long)sp_el1, (unsigned)pstate);
        }
        if (ret_elr == 0) {
            dump_pc_ring("eret0", 0, regs->pc);
            dump_eret0_trace();
        }
        /* TCG's helper_exception_return calls arm_clear_exclusive(env) for every ERET, legal
         * or not; match it so a reservation cannot survive an exception return. */
        excl.clear();
        const bool illegal = target_el > cur_el || (saved & 0x10u) != 0 || (saved & 0x2u) != 0 ||
                             (saved & 0xfu) == 1u;
        if (illegal) {
            /* Illegal return: keep EL/SP selection, restore only NZCV and DAIF, set IL.
             * The next instruction fetch raises EC=0x0e before it executes. */
            pstate = (pstate & ~(0x3c0u | (1u << 20))) | (saved & 0x3c0u) | (1u << 20);
            regs->nzcv = saved & 0xf0000000u;
            if (svc_trace_pending && svc_trace) {
                std::fprintf(stderr,
                             "xlt: SVC-RET svc=0x%llx x0_in=0x%llx x0_out=0x%llx spsr=0x%llx C=%d "
                             "illegal=1 elr=0x%llx ttbr0=0x%llx\n",
                             (unsigned long long)svc_trace_no,
                             (unsigned long long)svc_trace_x0_in,
                             (unsigned long long)regs->x[0], (unsigned long long)saved,
                             (int)((saved >> 29) & 1u), (unsigned long long)elr,
                             (unsigned long long)svc_trace_ttbr0);
                svc_trace_pending = false;
            }
            regs->pc = ret_elr;
            in_exception = false;
            nested_exceptions = 0;
            return;
        }
        /* The interrupted bank was saved at exception entry.  Do NOT save the
         * handler's current SP here: that would overwrite the interrupted
         * SP_EL1 with the handler frame and ERET would return on a corrupt
         * stack.  A guarded ERET leaves GL1, so the GL1 stack bank is saved
         * before the world changes (TCG aarch64_save_sp before restore_sp). */
        if (from_guarded)
            save_active_sp();
        pstate = saved & kPstateMask;
        regs->nzcv = saved & 0xf0000000u;
        /* ERET from GL1 to EL0 enters GL0 and ERET from GL0 leaves it; TCG tracks this in
         * gxf_status_el[0] (helper-a64.c:743-749). */
        if (target_el == 0) {
            guarded_el0 = from_guarded;
            sync_sprr_slot(true);
        }
        if (target_el == 0 && from_guarded && gl0_entry_log_) {
            std::fprintf(stderr,
                         "xlt: GL0ENTRY elr=%016llx spsr=%08x x0=%016llx x1=%016llx "
                         "x2=%016llx x3=%016llx elr_gl1=%016llx sp_gl1=%016llx "
                         "ttbr0=%016llx ttbr1=%016llx\n",
                         (unsigned long long)ret_elr, saved,
                         (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                         (unsigned long long)regs->x[2], (unsigned long long)regs->x[3],
                         (unsigned long long)gxf_regs[kVregElrGl11],
                         (unsigned long long)gxf_regs[kVregSpGl11],
                         (unsigned long long)ttbr0, (unsigned long long)ttbr1);
        }
        /* EL1t resumes on SP_EL0, so its saved user bank must be reloaded.
         * EL1h resumes on the same SP_EL1 that the handler epilogue restored.
         * Guarded returns reload SP_GL1 instead of SP_EL1. */
        if (target_el == 0 || (target_el == 1 && (saved & 1u) == 0))
            load_active_sp();
        if (svc_trace_pending && svc_trace) {
            std::fprintf(stderr,
                         "xlt: SVC-RET svc=0x%llx x0_in=0x%llx x0_out=0x%llx spsr=0x%llx C=%d "
                         "elr=0x%llx ttbr0=0x%llx\n",
                         (unsigned long long)svc_trace_no,
                         (unsigned long long)svc_trace_x0_in,
                         (unsigned long long)regs->x[0], (unsigned long long)saved,
                         (int)((saved >> 29) & 1u), (unsigned long long)elr,
                         (unsigned long long)svc_trace_ttbr0);
            svc_trace_pending = false;
        }
        regs->pc = ret_elr;
        in_exception = false;
        nested_exceptions = 0;
    }

    /* XLT_SYSREG_TRACE_PC_START/END: dump (pc, reg, value) for MRS/MSR inside a PC window.
     * A bring-up run can then be diffed against the TCG reference (which has no sysreg
     * trace of its own) without a guest gdbstub. The interpreter reports the instruction
     * PC; compiled blocks report the PC noted by the JIT dispatcher. */
    static bool sysreg_trace_window(uint64_t *start, uint64_t *end)
    {
        static const bool enabled = std::getenv("XLT_SYSREG_TRACE_PC_START") != nullptr ||
                                    std::getenv("XLT_SYSREG_TRACE_PC_END") != nullptr;
        if (!enabled)
            return false;
        static const uint64_t win_start = [] {
            const char *s = std::getenv("XLT_SYSREG_TRACE_PC_START");
            return s != nullptr ? std::strtoull(s, nullptr, 0) : 0ULL;
        }();
        static const uint64_t win_end = [] {
            const char *e = std::getenv("XLT_SYSREG_TRACE_PC_END");
            return e != nullptr ? std::strtoull(e, nullptr, 0) : ~0ULL;
        }();
        *start = win_start;
        *end = win_end;
        return true;
    }

    void sysreg_trace(bool write, uint32_t reg, uint64_t value) const
    {
        if (__builtin_expect(!sysreg_trace_en_, 1))
            return;
        uint64_t win_start = 0;
        uint64_t win_end = 0;
        if (!sysreg_trace_window(&win_start, &win_end))
            return;
        const uint64_t pc = cur_pc != 0 ? cur_pc : block_pc_hint;
        if (pc < win_start || pc >= win_end)
            return;
        static uint64_t traced = 0;
        if (++traced > 500000u)
            return;
        std::fprintf(stderr, "xlt: SYSREG %s pc=%016llx reg=0x%04x val=%016llx\n",
                     write ? "MSR" : "MRS", (unsigned long long)pc, reg,
                     (unsigned long long)value);
    }

    void note_block_pc(uint64_t pc)
    {
        (void)force_ret_take(fr_cfg_, regs, pc, kernel_anchor_, host);
        block_pc_hint = pc;
        /* Keep the interpreter's PC slot coherent: a compiled block is the unit of
         * execution here, and faults/traces in that block should name its start. */
        cur_pc = pc;
        /* Diagnostics: the entry is known here for every compiled block; the successor
         * arrives in note_dispatch once the block returns. */
        DispRec &r = disp_ring[disp_pos++ & 63u];
        r.pc = pc;
        r.next = 0;
        r.elr = elr;
        r.spsr = spsr;
        r.gen = generation;
        r.reason = 0xff;
    }

    /* M1.22: consult the host's cpreg access rules before the model answers.  A non-zero
     * return means the access must trap; the caller raises EC=0x00 and performs nothing. */
    /* M1.27: host-provided identification registers, in XLT_ID_* order (see libxlt_c.h). */
    uint64_t host_id_regs_[16] = {};
    bool host_id_regs_valid_ = false;

    void set_id_regs(const uint64_t *regs, unsigned n)
    {
        if (regs == nullptr || n != 7)
            return;
        for (unsigned i = 0; i < 16; i++)
            host_id_regs_[i] = regs[i];
        host_id_regs_valid_ = true;
    }

    bool sysreg_trap_check(uint32_t reg, int is_write, uint64_t pc)
    {
        if (host == nullptr || host->sysreg_trap == nullptr)
            return false;
        if (host->sysreg_trap(host->opaque, reg, is_write, pc, current_el()) == 0)
            return false;
        /* Same shape as TCG's cp_access_check_el(): ELR=pc, IL=1, and no access performed. */
        log_undef_diag("sysreg_trap", pc, reg, static_cast<uint32_t>(is_write ? 1u : 0u));
        take_exception(0x00, 0, pc, 0, false);
        return true;
    }
    bool sysreg_read(uint32_t reg, uint64_t *value) const
    {
        const bool ok = sysreg_read_raw(reg, value);
        sysreg_trace(false, reg, ok ? *value : 0);
        return ok;
    }

    bool sysreg_write(uint32_t reg, uint64_t value)
    {
        sysreg_trace(true, reg, value);
        return sysreg_write_raw(reg, value);
    }

    bool sysreg_read_raw(uint32_t reg, uint64_t *value) const
    {
        /* M1.27: the host's CPU model owns the identification registers; the guest selects
         * its crypto/feature code paths from them, so they must match the TCG model. */
        if (host_id_regs_valid_) {
            switch (reg) {
            case 0xc030: *value = host_id_regs_[0]; return true; /* ID_AA64ISAR0_EL1 */
            case 0xc031: *value = host_id_regs_[1]; return true; /* ID_AA64ISAR1_EL1 */
            case 0xc020: *value = host_id_regs_[2]; return true; /* ID_AA64PFR0_EL1 */
            case 0xc000: *value = host_id_regs_[3]; return true; /* MIDR_EL1 */
            case 0xc006: *value = host_id_regs_[4]; return true; /* REVIDR_EL1 */
            case 0xd801: *value = host_id_regs_[5]; return true; /* CTR_EL0 */
            case 0xd807: *value = host_id_regs_[6]; return true; /* DCZID_EL0 */
            case 0xc021: *value = host_id_regs_[7]; return true; /* ID_AA64PFR1_EL1 */
            case 0xc022: *value = host_id_regs_[8]; return true; /* ID_AA64PFR2_EL1 */
            case 0xc032: *value = host_id_regs_[9]; return true; /* ID_AA64ISAR2_EL1 */
            case 0xc038: *value = host_id_regs_[10]; return true; /* ID_AA64MMFR0_EL1 */
            case 0xc039: *value = host_id_regs_[11]; return true; /* ID_AA64MMFR1_EL1 */
            case 0xc03a: *value = host_id_regs_[12]; return true; /* ID_AA64MMFR2_EL1 */
            case 0xc03b: *value = host_id_regs_[13]; return true; /* ID_AA64MMFR3_EL1 */
            case 0xc024: *value = host_id_regs_[14]; return true; /* ID_AA64ZFR0_EL1 */
            case 0xc025: *value = host_id_regs_[15]; return true; /* ID_AA64SMFR0_EL1 */
            default: break;
            }
        }
        /* M1.28: RNDR (S3_3_C2_C4_2) / RNDRRS (S3_3_C2_C4_3).  The guest's entropy source. */
        if (reg == 0xd922u || reg == 0xd923u) {
            *value = rndr_next();
            return true;
        }
        if (!guarded && ((reg >= 0xf7d0u && reg <= 0xf7d7u) || (reg >= 0xf500u && reg <= 0xf507u))) {
            const uint32_t idx = reg >= 0xf7d0u ? reg - 0xf7d0u : reg - 0xf500u;
            switch (idx) {
            case 0u: *value = sp_el1; return true;
            case 1u: *value = tpidr_el1; return true;
            case 2u: *value = vbar; return true;
            case 3u: *value = spsr; return true;
            case 4u: *value = gxf_regs[9 /* kVregAspsrGl11 */]; return true;
            case 5u: *value = esr; return true;
            case 6u: *value = elr; return true;
            case 7u: *value = far; return true;
            default: break;
            }
        }
        {
            bool read_only = false;
            const int vreg = gxf_msr_vreg(reg, &read_only);
            if (vreg >= 0) {
                *value = gxf_regs[static_cast<unsigned>(vreg)];
                return true;
            }
        }
        /* External GIC: the host owns ICC_* state; returning false routes MRS through the
         * host read_sysreg callback (see the kMrs handler). */
        /* M1.5f: the ICC callbacks win over both the local model and the generic host
         * read_sysreg route. */
        if (delegate_icc_read(reg, value))
            return true;
        if (delegate_timer_read(reg, value))
            return true;
        if (is_cnthp_sysreg(reg)) {
            static bool reported = false;
            if (!reported) {
                reported = true;
                std::fprintf(stderr,
                             "xlt: CNTHP_* is not modelled by the engine (reg=0x%04x), leaving "
                             "it to the host\n",
                             reg);
            }
            return false;
        }
        if (external_gic() && (is_icc_sysreg(reg) || is_timer_sysreg(reg))) {
            if (timer_trace() && is_timer_sysreg(reg)) {
                /* No timer callbacks: the host's generic sysreg fallback owns the counter,
                 * which is how QEMU's gt counter (and its time base) reaches the guest. */
                std::fprintf(stderr,
                             "xlt: TIMER read reg=0x%04x via host generic read_sysreg (local "
                             "model bypassed)\n",
                             reg);
            }
            return false;
        }
        switch (reg) {
        case 0xc080:
            *value = sctlr;
            return true;
        case 0xc100:
            *value = ttbr0;
            return true;
        case 0xc101:
            *value = ttbr1;
            return true;
        case 0xc102:
            *value = tcr;
            return true;
        case 0xc510:
            *value = mair;
            return true;
        case 0xc600:
            *value = vbar;
            return true;
        case 0xc290:
            *value = esr;
            return true;
        case 0xc300:
            *value = far;
            return true;
        case 0xc201:
            *value = elr;
            return true;
        case 0xc200:
            *value = spsr;
            return true;
        case 0xc208:
            *value = uses_sp_elx() ? sp_el0 : regs->sp;
            return true;
        case 0xde82:
            *value = tpidr_el0;
            return true;
        case 0xe208:
            *value = (!guarded && uses_sp_elx()) ? regs->sp : sp_el1;
            return true;
        case 0xc212:
            *value = static_cast<uint64_t>(current_el()) << 2;
            return true;
        case 0xda11:
            *value = daif_bits();
            return true;
        case 0xda10:
            *value = regs->nzcv;
            return true;
        case 0x8012:
            *value = mdscr;
            return true;
        case 0xc082: /* CPACR_EL1 */
            *value = cpacr_el1;
            return true;
        case 0xc684: /* TPIDR_EL1 */
            *value = tpidr_el1;
            return true;
        case 0xda20: /* FPCR */
            *value = fpcr;
            return true;
        case 0xda21: /* FPSR */
            *value = fpsr;
            return true;
        case 0xc608: /* ISR_EL1: ARMv8-A bit 7 = I (IRQ), bit 6 = F (FIQ) */ {
            uint64_t isr = 0;
            if (external_gic()) {
                if (ext_irq_line)
                    isr |= 0x80ull;
                if (ext_fiq_line)
                    isr |= 0x40ull;
            } else {
                uint32_t irq = 0;
                if (gic_irq_pending(&irq))
                    isr |= 0x80ull;
            }
            *value = isr;
            return true;
        }
        case 0xc213: /* PAN: PSTATE bit 22 encoded, like QEMU aa64_pan_read */
            *value = pstate & kPstatePan;
            return true;
        case 0xda15: /* DIT: PSTATE bit 24, like QEMU aa64_dit_read */
            *value = (pstate >> 24) & 1u;
            return true;
        case 0xc3a0: /* PAR_EL1: last AT result; MRS must return what AT wrote */
            *value = par_el1;
            return true;
        case 0xc081: /* ACTLR_EL1 */
            *value = 0;
            return true;
        case 0xc807: /* AIDR_EL1 */
            *value = 0;
            return true;
        case 0xc681: /* CONTEXTIDR_EL1 */
            *value = contextidr_el1;
            return true;
        case 0xde83: /* TPIDRRO_EL0 */
            *value = tpidrro_el0;
            return true;
        /* Cortex-A76 identification registers as reported by QEMU 8.2.2 with this CPU model. */
        case 0xc005: /* MPIDR_EL1: QEMU virt/cortex-a76 reports RES1 in bit 31; Aff0 is the
                      * vCPU index (CPU0=0x80000000, vCPU1=0x80000001).  XNU's secondary-core
                      * reset vector looks CpuDataEntries up by MPIDR & 0xffff.
                      * M1.32be: a host may pin the real mp-affinity instead (the SEP core
                      * has cpu_index 2 but mp-affinity 0 on the machine); without an
                      * override keep the historical cpu_index-based value. */
            *value = 0x80000000ull |
                     (mpidr_affinity_override ? (mpidr_affinity & 0xffffffull)
                                              : (static_cast<uint64_t>(cpu_index) & 0xffu));
            return true;
        case 0xc020: /* ID_AA64PFR0_EL1 */
            *value = 0x1100000011110012ull;
            return true;
        case 0xc021: /* ID_AA64PFR1_EL1 */
            *value = 0x10;
            return true;
        case 0xc028: /* ID_AA64DFR0_EL1 */
            *value = 0x10305408;
            return true;
        case 0xc029: /* ID_AA64DFR1_EL1 */
            *value = 0;
            return true;
        case 0xc030: /* ID_AA64ISAR0_EL1: only the crypto extensions decode() implements are
                      * advertised (SHA1=2, SHA2=1).  CRC32/SM3 are cleared: a guest that used
                      * them would take an illegal-instruction abort instead. */
            *value = 0x0000100000210120ull;
            return true;
        case 0xc031: /* ID_AA64ISAR1_EL1: DP (bits 3:0) cleared, not implemented. */
            *value = 0x100000ull;
            return true;
        case 0xc038: /* ID_AA64MMFR0_EL1: PARange 40-bit */
            *value = 0x101122ull;
            return true;
        case 0xc039: /* ID_AA64MMFR1_EL1 */
            *value = 0x10212122;
            return true;
        case 0xc03a: /* ID_AA64MMFR2_EL1 */
            *value = 0x1011;
            return true;
        case 0xc03b: /* ID_AA64MMFR3_EL1 */
            *value = 0;
            return true;
        case 0xc000: /* MIDR_EL1 */
            *value = 0x414fd0b1;
            return true;
        case 0xc006: /* REVIDR_EL1 */
            *value = 0;
            return true;
        case 0xd801: /* CTR_EL0 */
            *value = 0x8444c004;
            return true;
        case 0xd807: /* DCZID_EL0 */
            *value = 4;
            return true;
        case 0xc801: /* CLIDR_EL1 */
            *value = 0x82000023;
            return true;
        case 0xc800: /* CCSIDR_EL1 (L1 data cache) */
            *value = 0x701fe01a;
            return true;
        case 0xc665: /* ICC_SRE_EL1 */
            *value = icc_sre;
            return true;
        case 0xc230: /* ICC_PMR_EL1 */
            *value = icc_pmr;
            return true;
        case 0xc663: /* ICC_BPR1_EL1 */
            *value = icc_bpr1;
            return true;
        case 0xc664: /* ICC_CTLR_EL1 */
            *value = icc_ctlr;
            return true;
        case 0xc667: /* ICC_IGRPEN1_EL1 */
            *value = icc_igrpen1;
            return true;
        case 0xc660: /* ICC_IAR1_EL1 */
            *value = gic_ack();
            return true;
        case 0xc662: /* ICC_HPPIR1_EL1: highest pending, independent of PMR */
            *value = gic_highest_pending(false);
            return true;
        case 0xc65b: /* ICC_RPR_EL1 */
            *value = icc_rpr;
            return true;
        case 0xdf00: /* CNTFRQ_EL0 */
            *value = timer_hz();
            return true;
        case 0xdf01: /* CNTPCT_EL0 */
            *value = monotonic_ticks();
            return true;
        case 0xdf02: /* CNTVCT_EL0: physical counter minus CNTVOFF_EL2 */
            *value = virtual_ticks();
            return true;
        case 0xe700: /* CNTVOFF_EL2 */
            *value = cntv_off;
            return true;
        case 0xdf11: { /* CNTP_CTL_EL0 */
            uint64_t ctl = cntp_ctl;
            if ((ctl & 1u) != 0 && (ctl & 2u) == 0 && monotonic_ticks() >= cntp_cval)
                ctl |= 4u;
            else
                ctl &= ~4u;
            *value = ctl;
            return true;
        }
        case 0xdf10: { /* CNTP_TVAL_EL0 */
            const uint64_t now = monotonic_ticks();
            *value = static_cast<uint32_t>(static_cast<int32_t>(cntp_cval - now));
            return true;
        }
        case 0xdf12: /* CNTP_CVAL_EL0 */
            *value = cntp_cval;
            return true;
        case 0xdf19: { /* CNTV_CTL_EL0 */
            uint64_t ctl = cntv_ctl;
            if ((ctl & 1u) != 0 && (ctl & 2u) == 0 && virtual_ticks() >= cntv_cval)
                ctl |= 4u;
            else
                ctl &= ~4u;
            *value = ctl;
            return true;
        }
        case 0xdf18: { /* CNTV_TVAL_EL0 */
            const uint64_t now = virtual_ticks();
            *value = static_cast<uint32_t>(static_cast<int32_t>(cntv_cval - now));
            return true;
        }
        case 0xdf1a: /* CNTV_CVAL_EL0 */
            *value = cntv_cval;
            return true;
        case 0xc708: /* CNTKCTL_EL1 */
            *value = cntkctl;
            return true;
        default:
            return false;
        }
    }

    bool sysreg_write_raw(uint32_t reg, uint64_t value)
    {
        /* C10_0..C10_7 are the guarded *views* of the standard EL1 registers.  Outside the
         * guarded world QEMU aliases them to sp_el1/tpidr_el1/vbar/spsr/esr/elr/far (only
         * ASPSR_GL11 is GXF-only); a private slot here made `MSR C10_6, ELR` invisible to
         * ERET and sent the guest to PC 0. */
        if (!guarded && ((reg >= 0xf7d0u && reg <= 0xf7d7u) || (reg >= 0xf500u && reg <= 0xf507u))) {
            const uint32_t idx = reg >= 0xf7d0u ? reg - 0xf7d0u : reg - 0xf500u;
            switch (idx) {
            case 0u: sp_el1 = value; return true;
            case 1u: tpidr_el1 = value; return true;
            case 2u: vbar = value; note_kernel_vbar(value); return true;
            case 3u: spsr = value & kSpsrMask; return true;
            case 4u: gxf_regs[9 /* kVregAspsrGl11 */] = value; return true;
            case 5u: esr = value; return true;
            case 6u:
                if (elr_trace_) {
                    uint64_t wpa = 0;
                    const uint32_t word = fetch_word(regs->pc, &wpa);
                    std::fprintf(stderr,
                                 "xlt: ELRTRACE cpu=%u pc=%llx val=%llx insn=%08x pa=%llx "
                                 "(C10_6)\n",
                                 cpu_index, (unsigned long long)regs->pc,
                                 (unsigned long long)value, word, (unsigned long long)wpa);
                    dump_word_window(regs->pc);
                    std::fprintf(stderr, "xlt:   regs x0=%llx x1=%llx x2=%llx x3=%llx lr=%llx "
                                         "sp=%llx el=%u\n",
                                 (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                                 (unsigned long long)regs->x[2], (unsigned long long)regs->x[3],
                                 (unsigned long long)regs->x[30], (unsigned long long)regs->sp,
                                 current_el());
                }
                elr_src_why = "msr-c10_6";
                elr_src_pc = regs->pc;
                elr_src_val = value;
                elr = value;
                return true;
            case 7u: far = value; return true;
            default: break;
            }
        }
        {
            bool read_only = false;
            const int vreg = gxf_msr_vreg(reg, &read_only);
            if (vreg >= 0) {
                if (!read_only) {
                    const uint64_t sprr_old = gxf_regs[static_cast<unsigned>(vreg)];
                    gxf_regs[static_cast<unsigned>(vreg)] = value;
                    /* The TLB caches the permissions SPRR derives, so a change to a
                     * permission word (or the enable bit) drops it.  Screen kernels rewrite
                     * the same SPRR words constantly; only a real change can alter a
                     * translation, and kVregSprrMask is not consulted by the walker. */
                    bool sprr_changed = sprr_old != value;
                    if (vreg == kVregSprrConfigEl1)
                        sprr_changed = ((sprr_old ^ value) & 1ULL) != 0;
                    else if (vreg == kVregSprrMask)
                        sprr_changed = false;
                    if (sprr_changed && (vreg == kVregSprrConfig || vreg == kVregSprrStatus ||
                                         vreg == kVregSprrConfigEl1)) {
                        P2DBG(inv_sprr);
                        invalidate_tlb_perms(vreg);
                        static const bool gxf_fault_log = std::getenv("XLT_GXF_FAULT") != nullptr;
                        if (gxf_fault_log)
                            std::fprintf(stderr, "xlt: SPRR vreg=%d val=%016llx c1_5=%016llx "
                                                 "c1_6=%016llx c1_0=%016llx\n",
                                         vreg, (unsigned long long)value,
                                         (unsigned long long)gxf_regs[kVregSprrConfig],
                                         (unsigned long long)gxf_regs[kVregSprrStatus],
                                         (unsigned long long)gxf_regs[kVregSprrConfigEl1]);
                    }
                }
                return true;
            }
        }
        /* M1.5f: a delegated ICC write must not reach the local GIC model; the generic
         * write_sysreg trace callback would only double-report it. */
        if (delegate_icc_write(reg, value))
            return true;
        if (delegate_timer_write(reg, value))
            return true;
        if (host != nullptr && host->write_sysreg != nullptr) {
            host->write_sysreg(host->opaque, reg, value);
        }
        if (external_gic() && (is_icc_sysreg(reg) || is_timer_sysreg(reg))) {
            if (timer_trace() && is_timer_sysreg(reg)) {
                std::fprintf(stderr,
                             "xlt: TIMER write reg=0x%04x via host generic write_sysreg (local "
                             "model bypassed)\n",
                             reg);
            }
            return true;
        }
        switch (reg) {
        case 0xc3a0: /* PAR_EL1 is software-visible and writable */
            par_el1 = value;
            return true;
        case 0xc080:
            if (((sctlr ^ value) & 1u) != 0 && sctlr_trace_) {
                uint64_t wpa = 0;
                const uint32_t word = fetch_word(regs->pc, &wpa);
                std::fprintf(stderr,
                             "xlt: SCTLRM pc=%llx old=%llx new=%llx insn=%08x pa=%llx el=%u "
                             "x29=%llx x30=%llx sp=%llx\n",
                             (unsigned long long)regs->pc, (unsigned long long)sctlr,
                             (unsigned long long)value, word, (unsigned long long)wpa,
                             current_el(), (unsigned long long)regs->x[29],
                             (unsigned long long)regs->x[30], (unsigned long long)regs->sp);
            }
            {
                const uint64_t old_sctlr = sctlr;
                sctlr = value;
                /* Cached SoftTLB/P2-TLB entries hold page-table-derived mappings, so only
                 * toggling M changes what they mean.  OSes rewrite SCTLR (e.g. restoring
                 * the same value across context switches) far more often than M flips. */
                if (((old_sctlr ^ value) & 1ULL) != 0) {
                    P2DBG(inv_sctlr);
                    invalidate_tlb();
                }
            }
            return true;
        case 0xc100: {
            /* Entries in SoftTLB and P2 TLB are tagged with their 16-bit ASID, so switching
             * TTBR0 between distinct user ASIDs preserves hot translations without scanning
             * SoftTLB.  Track each ASID's last BADDR so reusing an ASID with a new root
             * without an intervening TLBI ASIDE1 still drops that ASID safely. */
            if (remote_tlbi_seq.load(std::memory_order_acquire) != applied_tlbi_seq)
                drain_remote_tlbi();
            const uint64_t base_mask = 0x0000ffffffffffffULL & ~mask_width(granule_shift_for(false));
            const uint64_t new_base = value & base_mask;
            const bool base_changed = ((ttbr0 ^ value) & base_mask) != 0;
            const bool changed = ttbr0 != value;
            ttbr0 = value;
            if (!guarded && (tcr & (1ULL << 22)) == 0) {
                const uint16_t new_asid = static_cast<uint16_t>((value >> 48) & 0xffffULL);
                AsidBaseSlot &slot = ttbr0_asid_base[new_asid & kAsidBaseMask];
                if (slot.valid && slot.asid == new_asid && slot.base == new_base) {
                    /* Same address space: nothing about the translations or code changed. */
                } else if (!slot.valid) {
                    slot.base = new_base;
                    slot.asid = new_asid;
                    slot.valid = true;
                    (void)changed;
                } else if (slot.asid == new_asid) {
                    invalidate_tlb_half(false, false, new_asid);
                    slot.base = new_base;
                    slot.valid = true;
                } else {
                    invalidate_tlb_half(false, false, slot.asid);
                    invalidate_tlb_half(false, false, new_asid);
                    slot.base = new_base;
                    slot.asid = new_asid;
                    slot.valid = true;
                }
            } else if (base_changed) {
                invalidate_tlb_half(false, true, 0);
            } else if (changed) {
                /* base/ASID change is reflected by chain_space_token() itself */
            }
            publish_tlb_epoch();
            return true;
        }
        case 0xc101: {
            const uint64_t base_mask = 0x0000ffffffffffffULL & ~mask_width(granule_shift_for(true));
            const bool base_changed = ((ttbr1 ^ value) & base_mask) != 0;
            const bool changed = ttbr1 != value;
            ttbr1 = value;
            if (base_changed)
                invalidate_tlb_half(true, true, 0);
            /* An ASID-only change is reflected by chain_space_token() itself. */
            publish_tlb_epoch();
            return true;
        }
        case 0xc102:
            if (tcr != value) {
                tcr = value;
                P2DBG(inv_tcr);
                invalidate_tlb();
            }
            return true;
        case 0xc510:
            if (mair != value) {
                mair = value;
                P2DBG(inv_mair);
                invalidate_tlb();
            }
            return true;
        case 0xc600:
            vbar = value;
            note_kernel_vbar(value);
            return true;
        case 0xc290:
            esr = value;
            return true;
        case 0xc300:
            far = value;
            return true;
        case 0xc201:
            if (elr_trace_) {
                uint64_t wpa = 0;
                const uint32_t word = fetch_word(regs->pc, &wpa);
                std::fprintf(stderr, "xlt: ELRTRACE cpu=%u pc=%llx val=%llx insn=%08x pa=%llx\n",
                             cpu_index, (unsigned long long)regs->pc, (unsigned long long)value,
                             word, (unsigned long long)wpa);
                dump_word_window(regs->pc);
                std::fprintf(stderr,
                             "xlt:   regs x0=%llx x1=%llx x2=%llx x3=%llx lr=%llx sp=%llx el=%u\n",
                             (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                             (unsigned long long)regs->x[2], (unsigned long long)regs->x[3],
                             (unsigned long long)regs->x[30], (unsigned long long)regs->sp,
                             current_el());
            }
            elr_src_why = "msr";
            elr_src_pc = regs->pc;
            elr_src_val = value;
            elr = value;
            return true;
        case 0xc200:
            spsr = value & kSpsrMask;
            return true;
        case 0xc208:
            sp_el0 = value;
            if (!uses_sp_elx())
                regs->sp = value;
            return true;
        case 0xde82:
            tpidr_el0 = value;
            return true;
        case 0xde83: /* TPIDRRO_EL0: PL0_RO, EL1 may write (QEMU: PL0_RW cpreg) */
            tpidrro_el0 = value;
            return true;
        case 0xe208:
            sp_el1 = value;
            if (!guarded && uses_sp_elx())
                regs->sp = value;
            return true;
        case 0xda11:
            pstate = (pstate & ~0x3c0u) | (static_cast<uint32_t>(value) & 0x3c0u);
            return true;
        case 0xda10:
            regs->nzcv = static_cast<uint32_t>(value) & 0xf0000000u;
            return true;
        case 0x8012:
            mdscr = value;
            return true;
        case 0xc082:
            cpacr_el1 = value;
            return true;
        case 0xc684:
            tpidr_el1 = value;
            return true;
        case 0xda20:
            fpcr = value;
            if (soft_tlb != nullptr)
                __atomic_store_n(&soft_tlb->cached_fpcr, static_cast<uint32_t>(value),
                                 __ATOMIC_RELEASE);
            return true;
        case 0xda21:
            fpsr = value;
            return true;
        case 0xc213: /* PAN via MRS encoding */
        case 0xda13: /* PAN via MSR encoding (capstone keeps op1=3 for writes) */
            pstate = (pstate & ~kPstatePan) | (value & kPstatePan);
            return true;
        case 0xc681:
            contextidr_el1 = value;
            return true;
        case 0xc081:
        case 0xc608:
        case 0xc807:
            return true;
        case 0xc020:
        case 0xc021:
        case 0xc028:
        case 0xc029:
        case 0xc030:
        case 0xc031:
        case 0xc038:
        case 0xc039:
        case 0xc03a:
        case 0xc03b:
        case 0xc000:
        case 0xc006:
        case 0xd801:
        case 0xd807:
        case 0xc801:
        case 0xc800:
        case 0xc212:
            return true;
        case 0xc665: /* ICC_SRE_EL1: system-register access is always enabled */
            icc_sre = 7;
            return true;
        case 0xc230: /* ICC_PMR_EL1 */
            icc_pmr = static_cast<uint32_t>(value) & 0xffu;
            return true;
        case 0xc663: /* ICC_BPR1_EL1 */
            icc_bpr1 = static_cast<uint32_t>(value) & 7u;
            return true;
        case 0xc664: /* ICC_CTLR_EL1 */
            icc_ctlr = static_cast<uint32_t>(value);
            return true;
        case 0xc667: /* ICC_IGRPEN1_EL1 */
            icc_igrpen1 = static_cast<uint32_t>(value) & 1u;
            return true;
        case 0xc661: /* ICC_EOIR1_EL1 */
            gic_eoi(static_cast<uint32_t>(value) & 0xffffffu);
            return true;
        case 0xc65d: /* ICC_SGI1R_EL1 */
            gic_send_sgi(value);
            return true;
        case 0xdf11: /* CNTP_CTL_EL0 */
            cntp_ctl = static_cast<uint32_t>(value) & 7u;
            timer_rearm(30);
            return true;
        case 0xdf10: /* CNTP_TVAL_EL0: signed 32-bit tick delta */
            cntp_cval = monotonic_ticks() +
                        static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(value)));
            timer_rearm(30);
            return true;
        case 0xdf12: /* CNTP_CVAL_EL0 */
            cntp_cval = value;
            timer_rearm(30);
            return true;
        case 0xdf19: /* CNTV_CTL_EL0 */
            cntv_ctl = static_cast<uint32_t>(value) & 7u;
            timer_rearm(27);
            return true;
        case 0xdf18: /* CNTV_TVAL_EL0 */
            cntv_cval = virtual_ticks() +
                        static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(value)));
            timer_rearm(27);
            return true;
        case 0xe700: /* CNTVOFF_EL2 */
            cntv_off = value;
            timer_rearm(27);
            return true;
        case 0xdf1a: /* CNTV_CVAL_EL0 */
            cntv_cval = value;
            timer_rearm(27);
            return true;
        case 0xc708: /* CNTKCTL_EL1 */
            cntkctl = value;
            return true;
        default:
            return false;
        }
    }

    void sp_write(uint64_t value)
    {
        regs->sp = value;
        if (uses_sp_elx()) {
            if (guarded)
                gxf_regs[kVregSpGl11] = value;
            else
                sp_el1 = value;
        } else {
            sp_el0 = value;
        }
    }

    bool pstate_write(uint32_t code, uint64_t immediate)
    {
        switch (code) {
        case 0x04: /* PAN: MSR PAN, #imm sets/clears PSTATE.PAN */
            if (immediate & 1u)
                pstate |= kPstatePan;
            else
                pstate &= ~kPstatePan;
            return true;
        case 0x1a: /* DIT: FEAT_DIT data-independent timing.  The engine's execution is
                    * timing-agnostic, so the bit is modelled (guest MRS can read it) but has
                    * no effect on code generation. */
            if (immediate & 1u)
                pstate |= kPstateDit;
            else
                pstate &= ~kPstateDit;
            return true;
        case 0x05: /* SPSel */
            save_active_sp();
            pstate = (pstate & ~1u) | ((static_cast<uint32_t>(immediate) & 1u));
            load_active_sp();
            return true;
        case 0x1e: /* DAIFSet */
            pstate |= (static_cast<uint32_t>(immediate) & 0xfu) << 6;
            return true;
        case 0x1f: /* DAIFClr */
            pstate &= ~((static_cast<uint32_t>(immediate) & 0xfu) << 6);
            return true;
        default:
            return false;
        }
    }

    /* XLT_PA_LOG_PC support: report how the given PC translates (PA, SCTLR/TCR/TTBR, EL)
     * and dump the next 64 instruction bytes through the same mapping, so a JIT-hot PC can
     * be identified without a live guest-RAM dump.  Safe on the dispatch path. */
    void log_translation(uint64_t pc)
    {
        uint64_t pa0 = 0;
        uint32_t fsc = 0;
        if (!translate(pc, false, true, &pa0, &fsc)) {
            std::fprintf(stderr, "xlt: PALOG pc=%llx fault fsc=%x\n",
                         (unsigned long long)pc, fsc);
            return;
        }
        std::fprintf(stderr,
                     "xlt: PALOG pc=%llx pa=%llx sctlr=%llx ttbr0=%llx ttbr1=%llx tcr=%llx "
                     "el=%u sp=%llx x29=%llx x30=%llx x0=%llx x1=%llx x2=%llx\n",
                     (unsigned long long)pc, (unsigned long long)pa0,
                     (unsigned long long)sctlr, (unsigned long long)ttbr0,
                     (unsigned long long)ttbr1, (unsigned long long)tcr, current_el(),
                     (unsigned long long)regs->sp, (unsigned long long)regs->x[29],
                     (unsigned long long)regs->x[30], (unsigned long long)regs->x[0],
                     (unsigned long long)regs->x[1], (unsigned long long)regs->x[2]);
        for (unsigned j = 0; j < 64; j += 4) {
            uint8_t b[4];
            bool ok = true;
            for (unsigned k = 0; k < 4; k++) {
                uint64_t p2 = 0;
                uint32_t f2 = 0;
                if (!translate(pc + j + k, false, true, &p2, &f2)) {
                    ok = false;
                    break;
                }
                read_phys(p2, 1, &b[k]);
            }
            if (ok)
                std::fprintf(stderr, "xlt: PALOG+%02u %08x\n", j,
                             (unsigned)(b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24)));
            else
                std::fprintf(stderr, "xlt: PALOG+%02u -------- (unmapped)\n", j);
        }
    }

    bool run(uint64_t max_instructions, uint64_t *executed, std::string *error)
    {
        uint64_t count = 0;
        cur_pc = regs->pc;
        unsigned fault_streak = 0;
        const bool trace = getenv("XLT_TRACE") != nullptr;
        const uint64_t trace_limit = getenv("XLT_TRACE_LIMIT") != nullptr
                                         ? strtoull(getenv("XLT_TRACE_LIMIT"), nullptr, 0)
                                         : 200000u;
        const uint64_t trace_start = getenv("XLT_TRACE_START") != nullptr
                                         ? strtoull(getenv("XLT_TRACE_START"), nullptr, 0)
                                         : 0;
        const uint64_t trace_end = getenv("XLT_TRACE_END") != nullptr
                                       ? strtoull(getenv("XLT_TRACE_END"), nullptr, 0)
                                       : (~static_cast<uint64_t>(0));
        const char *stop_env = getenv("XLT_STOP_PC");
        const uint64_t stop_pc = stop_env != nullptr ? strtoull(stop_env, nullptr, 0)
                                                     : (~static_cast<uint64_t>(0));
        bool at_block_start = true;
        /* M1.17: XLT_P2_BR_TRACE logs a landing below 0x10000 from inside a P2 block run
         * (the dispatcher-level XLT_BR_TRACE cannot see branches taken inside P2::run).
         * A low target is never legitimate code, so this is low frequency by construction. */
        const bool p2_br_trace = getenv("XLT_P2_BR_TRACE") != nullptr;
        uint64_t p2_prev_pc = 0;
        while (regs->halted == 0 && enabled()) {
            cur_pc = regs->pc;
            call_trace_check(cur_pc);
            if (force_ret_take(fr_cfg_, regs, cur_pc, kernel_anchor_, host))
                continue;
            if (p2_br_trace && cur_pc < 0x10000ULL) {
                std::fprintf(stderr,
                             "xlt: P2LOW pc=%016llx prev=%016llx x3=%016llx x17=%016llx "
                             "x22=%016llx x30=%016llx sp=%016llx nzcv=%08x\n",
                             (unsigned long long)cur_pc, (unsigned long long)p2_prev_pc,
                             (unsigned long long)regs->x[3], (unsigned long long)regs->x[17],
                             (unsigned long long)regs->x[22], (unsigned long long)regs->x[30],
                             (unsigned long long)regs->sp, regs->nzcv);
            }
            p2_prev_pc = cur_pc;
            if (halt_flag.load(std::memory_order_relaxed) != 0 || xlt::halt_requested() ||
                (stop_env != nullptr && cur_pc == stop_pc)) {
                if (halt_diag()) {
                    std::fprintf(stderr, "xlt: HALT-SET-P2-REQ pc=%016llx lr=%016llx sp=%016llx x0=%016llx x1=%016llx x2=%016llx x19=%016llx pstate=%08x el=%u\n",
                             (unsigned long long)cur_pc,
                             (unsigned long long)regs->x[30],
                             (unsigned long long)regs->sp,
                             (unsigned long long)regs->x[0],
                             (unsigned long long)regs->x[1],
                             (unsigned long long)regs->x[2],
                             (unsigned long long)regs->x[19],
                             pstate, current_el());
                }
                regs->halted = 1;
                regs->exit_code = kDiagHaltExitCode;
                /* M1.27: a host-requested halt (the accel stops on a guest panic/idle) dumps
                 * the XLT_LAST_PCS ring once, so the POST's last instructions are visible. */
                {
                    const char *lp = getenv("XLT_LAST_PCS");
                    if (lp != nullptr && lp[0] != '\0')
                        xlt_last_pcs_dump();
                }
                break;
            }
            if (!external_gic())
                timer_update();
            if (at_block_start && take_pending_interrupt())
                continue;
            uint32_t word = 0;
            if (!fetch(cur_pc, &word)) {
                if (++fault_streak > 4) {
                    if (error != nullptr)
                        *error = "instruction abort loop at a vector pc=" + std::to_string(cur_pc) +
                                 " vbar=" + std::to_string(vbar) +
                                 " sctlr=" + std::to_string(sctlr) + " esr=" + std::to_string(esr) +
                                 " far=" + std::to_string(far) + " ttbr0=" + std::to_string(ttbr0) +
                                 " tcr=" + std::to_string(tcr) +
                                 " el=" + std::to_string(current_el());
                    return -1;
                }
                continue;
            }
            fault_streak = 0;
            if (sampling_enabled)
                sampling_p2(cur_pc, current_el(), uses_sp_elx());
            if ((pstate & (1u << 20)) != 0) {
                deliver_illegal_state(cur_pc);
                continue;
            }
            /* M1.27: the XLT_DUMP_AT_PC / anchor checks also run on this inline interpreter
             * loop (it does not go through step_one, so without this the dump never fires for
             * a P2Engine driven directly or by the accelerator). */
            if (kernel_anchor_ == 0 && host != nullptr && host->kernel_entry_pc != 0) {
                /* The host knows the image's entry (LC_UNIXTHREAD) exactly; the
                 * in-guest pattern can also occur in pages patched before it. */
                set_kernel_anchor(host->kernel_entry_pc);
            }
            if (kernel_anchor_ == 0 && is_kernel_entry_pc(cur_pc)) {
                set_kernel_anchor(host != nullptr && host->kernel_entry_pc != 0
                                      ? host->kernel_entry_pc : cur_pc);
            }
            maybe_dump(cur_pc);
            const Insn insn = decode(cur_pc, word);
            if (trace && count < trace_limit && cur_pc >= trace_start && cur_pc < trace_end) {
                fprintf(stderr, "XLTTRACE pc=%016llx insn=%08x", (unsigned long long)cur_pc,
                        insn.raw);
                for (unsigned i = 0; i < 31; i++)
                    fprintf(stderr, " x%u=%016llx", i, (unsigned long long)regs->x[i]);
                fprintf(stderr, " sp=%016llx pstate=%08x\n", (unsigned long long)regs->sp, pstate);
            }
            if (insn.unsupported) {
                if (insn.undefined_encoding) {
                    /* Architectural Undefined Instruction exception: ESR EC 0x00, IL 1,
                     * ELR = address of the undefined instruction, no FAR.  The guest
                     * vector decides whether to recover or panic. */
                    if (exc_trace())
                        std::fprintf(stderr, "xlt: UNDEFINED pc=%llx insn=%08x el=%u\n",
                                     (unsigned long long)cur_pc, insn.raw, current_el());
                    log_undef_diag("decode_step", cur_pc, insn.raw, 0u);
                    take_exception(0x00, 0, cur_pc, 0, false);
                    count++;
                    at_block_start = true;
                    continue;
                }
                if (error != nullptr) {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "unsupported P2 instruction %08x at 0x%llx",
                                  word, static_cast<unsigned long long>(cur_pc));
                    *error = buf;
                }
                dump_fatal_context(cur_pc);
                return -1;
            }
            bool pc_written = false;
            const uint32_t fp_flags = xlt_fp_take_flags();
            if (fp_flags != 0)
                fpsr |= fp_flags;
            const uint64_t watch_old = watch_reg >= 0 ? regs->x[watch_reg] : 0;
            if (!execute(insn, &pc_written)) {
                if (error != nullptr) {
                    char buf[96];
                    std::snprintf(buf, sizeof(buf), "P2 execution error at %llx insn %08x",
                                  static_cast<unsigned long long>(cur_pc), word);
                    *error = buf;
                }
                return -1;
            }
            watch_report(cur_pc, word, watch_old);
            if (!pc_written && regs->halted == 0)
                regs->pc = cur_pc + 4;
            count++;
            at_block_start = insn.is_branch || insn.is_call || insn.is_return ||
                             insn.opcode == Opcode::kEret || insn.opcode == Opcode::kSvc ||
                             insn.opcode == Opcode::kHvc || insn.opcode == Opcode::kSmc ||
                             insn.opcode == Opcode::kHlt || insn.opcode == Opcode::kBrk ||
                             insn.opcode == Opcode::kGxfEnter ||
                             insn.opcode == Opcode::kGxfExit;
            if (wait_yield) {
                wait_yield = false;
                if (!external_gic())
                    timer_update();
                if (take_pending_interrupt()) {
                    at_block_start = true;
                } else if (wake_event_pending()) {
                    /* Wake from WFI/WFE without taking an exception. */
                    at_block_start = true;
                } else if (slice_mode) {
                    /* Cooperative SMP: hand the host thread back to the scheduler.  WFI parks
                     * the vCPU (the dispatcher rewinds to re-execute it); WFE only yields
                     * (TCG EXCP_YIELD), so it must not rewind and not park. */
                    if (wait_is_wfe) {
                        wfe_stalled = true;
                        wfe_pc = cur_pc;
                        /* A guest that parks in `wfe; b .` yields every slice; the accel
                         * re-submits at once, so the poll loop would burn the CPU and starve
                         * the other vCPU.  After a few consecutive yields, sleep briefly so
                         * the host scheduler can run the AP.  Default: 20 µs once accel mode
                         * (external GIC) is on; 0 elsewhere so tests/P1 stay instant. */
                        static const unsigned backoff_us = [] {
                            const char *v = std::getenv("XLT_WFE_BACKOFF_US");
                            if (v != nullptr)
                                return static_cast<unsigned>(std::max(0L, std::strtol(v, nullptr, 0)));
                            return 20u;
                        }();
                        if (wfe_streak_pc != cur_pc) {
                            wfe_streak = 0;
                            wfe_streak_pc = cur_pc;
                        }
                        if (++wfe_streak >= 4 && backoff_us != 0 && external_gic()) {
                            const struct timespec ts = {0, static_cast<long>(backoff_us) * 1000};
                            nanosleep(&ts, nullptr);
                        }
                    } else {
                        wfi_stalled = true;
                        wfi_pc = cur_pc;
                    }
                    *executed = count;
                    return 0;
                } else {
                    /* WFI/WFE with no pending interrupt is a bounded yield: let the outer
                     * dispatcher run and try the GIC again shortly. */
                    struct timespec delay = {0, 1000000};
                    nanosleep(&delay, nullptr);
                }
            }
            if (max_instructions != 0 && count > max_instructions) {
                if (error != nullptr)
                    *error = "P2 instruction limit exceeded";
                return -1;
            }
        }
        *executed = count;
        return 0;
    }

    uint64_t diag_pte(uint64_t va)
    {
        if ((sctlr & 1) == 0)
            return 0;
        const uint64_t tva = untag_va(va, false);
        const bool use_ttbr1 = ((tva >> 55) & 1u) != 0;
        const unsigned page_shift = granule_shift_for(use_ttbr1);
        const unsigned index_bits = index_bits_for(page_shift);
        const uint64_t page_mask = mask_width(page_shift);
        const unsigned va_bits = va_bits_for(use_ttbr1);
        const int first = start_level(va_bits, index_bits);
        uint64_t table = use_ttbr1 ? ttbr1 : ttbr0;
        table &= root_table_base(va_bits, first, index_bits);
        uint64_t desc = 0;
        for (int level = first; level <= 3; level++) {
            const unsigned shift = level_shift(page_shift, index_bits, level);
            unsigned walk_index_bits = index_bits;
            if (level == first && va_bits < shift + index_bits)
                walk_index_bits = va_bits > shift ? va_bits - shift : 0;
            const uint64_t index = (tva >> shift) & mask_width(walk_index_bits);
            uint8_t raw[8];
            if (read_phys(table + index * 8, 8, raw) != 8)
                return 0;
            desc = 0;
            for (unsigned i = 0; i < 8; i++)
                desc |= static_cast<uint64_t>(raw[i]) << (8 * i);
            if ((desc & 1) == 0)
                return desc;
            if (level == 3 || (desc & 3) == 1)
                return desc;
            table = desc & 0x0000ffffffffffffULL & ~page_mask;
        }
        return desc;
    }

    static bool env_flag_enabled(const char *val)
    {
        return val != nullptr && val[0] != '\0' && std::strcmp(val, "0") != 0;
    }

    /* XLT_UNDEF_LOG=1: deduplicated, bounded diagnostic for every architectural UNDEF
     * (EC=0x00) / illegal-state (EC=0x0e) injection so missing ARMv8.2+ encodings that
     * Capstone falls through to undefined_encoding (turning into guest SIGILL) are visible
     * immediately without enabling noisy XLT_EXC_TRACE. */
    void log_undef_diag(const char *kind, uint64_t trap_pc, uint32_t code, uint32_t extra)
    {
        if (!env_flag_enabled(std::getenv("XLT_UNDEF_LOG")))
            return;
        const uint64_t key = (static_cast<uint64_t>(current_el()) << 48) |
                             (static_cast<uint64_t>(extra & 0xffffu) << 32) |
                             static_cast<uint64_t>(code);
        if (undef_diag_seen.count(key) != 0)
            return;
        constexpr size_t kUndefDiagMax = 256u;
        if (undef_diag_seen.size() >= kUndefDiagMax) {
            if (!undef_diag_suppressed) {
                undef_diag_suppressed = true;
                std::fprintf(stderr, "xlt: UNDEF-DIAG cpu=%u suppressed after %zu unique entries\n",
                             cpu_index, kUndefDiagMax);
                std::fflush(stderr);
            }
            return;
        }
        undef_diag_seen.insert(key);
        std::fprintf(stderr,
                     "xlt: UNDEF-DIAG kind=%s cpu=%u el=%u pc=%016llx insn=%08x extra=%x "
                     "lr=%016llx sp=%016llx ttbr0=%016llx (#%zu)\n",
                     kind, cpu_index, current_el(), static_cast<unsigned long long>(trap_pc), code,
                     extra, static_cast<unsigned long long>(regs != nullptr ? regs->x[30] : 0ULL),
                     static_cast<unsigned long long>(regs != nullptr ? regs->sp : 0ULL),
                     static_cast<unsigned long long>(ttbr0), undef_diag_seen.size());
        std::fflush(stderr);
    }

    /* XLT_BAD_FAULT_LOG=1: deduplicated, low-noise diagnostic for abnormal EL0 faults
     * that typically terminate guest processes with SIGBUS/SIGSEGV (alignment faults,
     * NULL/low-4GiB derefs, non-canonical/PAC-corrupted VAs, L0/L1 unmapped translation
     * faults, read-permission guard-page faults, and NX instruction-permission faults),
     * skipping normal L2/L3 demand paging and COW write faults. */
    void log_bad_fault_diag(uint32_t ec, uint32_t iss, uint64_t trap_pc, uint64_t fault_addr)
    {
        if (!env_flag_enabled(std::getenv("XLT_BAD_FAULT_LOG")))
            return;
        const uint32_t fsc = iss & 0x3fu;
        const bool is_write = (iss & 0x40u) != 0;
        bool bad = false;
        const char *reason = nullptr;
        if (ec == 0x22u || ec == 0x26u) {
            bad = true;
            reason = ec == 0x22u ? "pc_align" : "sp_align";
        } else if (ec == 0x24u || ec == 0x20u) {
            const uint64_t untagged = untag_va(fault_addr, ec == 0x20u);
            const bool log_all = env_flag_enabled(std::getenv("XLT_BAD_FAULT_ALL"));
            if (fsc == 0x21u) {
                bad = true;
                reason = "data_align";
            } else if (untagged < 0x100000000ULL) {
                bad = true;
                reason = "low_va";
            } else if ((untagged >> 47) != 0) {
                bad = true;
                reason = "non_canonical_or_pac";
            } else if (fsc == 0x04u || fsc == 0x05u) {
                bad = true;
                reason = "l0_l1_unmapped";
            } else if (log_all && ec == 0x20u && fsc >= 0x0cu && fsc <= 0x0fu) {
                bad = true;
                reason = "nx_perm";
            } else if (ec == 0x24u && !is_write && fsc >= 0x0cu && fsc <= 0x0fu) {
                bad = true;
                reason = "read_perm_guard";
            }
        }
        if (!bad)
            return;
        const uint64_t key =
            (static_cast<uint64_t>(ec & 0x3fu) << 56) | (static_cast<uint64_t>(fsc) << 48) |
            (trap_pc & 0x0000ffffffffffffULL);
        if (bad_fault_seen.count(key) != 0)
            return;
        constexpr size_t kBadFaultMax = 256u;
        if (bad_fault_seen.size() >= kBadFaultMax) {
            if (!bad_fault_suppressed) {
                bad_fault_suppressed = true;
                std::fprintf(stderr, "xlt: BAD-FAULT cpu=%u suppressed after %zu unique entries\n",
                             cpu_index, kBadFaultMax);
                std::fflush(stderr);
            }
            return;
        }
        bad_fault_seen.insert(key);
        uint32_t insn = 0;
        uint64_t ipa = 0;
        uint32_t ir = 0;
        uint8_t raw[4] = {};
        if (translate(trap_pc, false, false, &ipa, &ir, 0, nullptr, false) &&
            read_phys(ipa, 4, raw) == 4) {
            for (unsigned i = 0; i < 4; ++i)
                insn |= static_cast<uint32_t>(raw[i]) << (8 * i);
        }
        std::fprintf(stderr,
                     "xlt: BAD-FAULT reason=%s cpu=%u ec=%02x iss=%02x fsc=%02x w=%u "
                     "pc=%016llx far=%016llx insn=%08x lr=%016llx sp=%016llx "
                     "x0=%016llx x1=%016llx x8=%016llx x19=%016llx x20=%016llx "
                     "pte_far=%016llx ttbr0=%016llx (#%zu)\n",
                     reason, cpu_index, ec, iss, fsc, is_write ? 1u : 0u,
                     static_cast<unsigned long long>(trap_pc),
                     static_cast<unsigned long long>(fault_addr), insn,
                     static_cast<unsigned long long>(regs != nullptr ? regs->x[30] : 0ULL),
                     static_cast<unsigned long long>(regs != nullptr ? regs->sp : 0ULL),
                     static_cast<unsigned long long>(regs != nullptr ? regs->x[0] : 0ULL),
                     static_cast<unsigned long long>(regs != nullptr ? regs->x[1] : 0ULL),
                     static_cast<unsigned long long>(regs != nullptr ? regs->x[8] : 0ULL),
                     static_cast<unsigned long long>(regs != nullptr ? regs->x[19] : 0ULL),
                     static_cast<unsigned long long>(regs != nullptr ? regs->x[20] : 0ULL),
                     static_cast<unsigned long long>(diag_pte(fault_addr)),
                     static_cast<unsigned long long>(ttbr0), bad_fault_seen.size());
        std::fflush(stderr);
    }

    void record_sync_fault(uint32_t ec, uint32_t iss, uint64_t elr_pc, uint64_t fault_addr,
                           bool set_far_flag)
    {
        log_bad_fault_diag(ec, iss, elr_pc, fault_addr);
        const bool log_fault = env_flag_enabled(std::getenv("XLT_FAULT_LOG"));
        const bool log_diag = log_fault || env_flag_enabled(std::getenv("XLT_FAULT_DIAG"));
        if (log_fault) {
            std::fprintf(stderr, "xlt: SYNC_FAULT cpu=%u ec=%x iss=%x elr=%016llx far=%016llx "
                                 "sctlr=%016llx\n", cpu_index, ec, iss,
                         (unsigned long long)elr_pc, (unsigned long long)fault_addr,
                         (unsigned long long)sctlr);
        }
        if (log_diag && ec == 0x24u && regs != nullptr) {
            uint64_t diag_limit = 256;
            if (const char *max_s = std::getenv("XLT_FAULT_DIAG_MAX")) {
                char *end = nullptr;
                const unsigned long long parsed = std::strtoull(max_s, &end, 0);
                if (end != max_s)
                    diag_limit = static_cast<uint64_t>(parsed);
            }
            fault_diag_count++;
            if (diag_limit == 0 || fault_diag_count <= diag_limit) {
                uint64_t ipa = 0;
                uint32_t ir = 0, ix = 0;
                uint8_t raw[4] = {};
                uint64_t insn = 0;
                const bool elr_read = translate(elr_pc, false, false, &ipa, &ir, 0, nullptr, false);
                if (elr_read && read_phys(ipa, 4, raw) == 4)
                    for (unsigned i = 0; i < 4; i++)
                        insn |= static_cast<uint64_t>(raw[i]) << (8 * i);
                const bool elr_exec = translate(elr_pc, false, true, &ipa, &ix, 0, nullptr, false);
                uint64_t fpa = 0;
                uint32_t fr = 0, fw = 0, fwt = 0;
                const bool far_read = translate(fault_addr, false, false, &fpa, &fr, 0, nullptr, false);
                const bool far_write = translate(fault_addr, true, false, &fpa, &fw, 0, nullptr, false);
                const bool far_write_tlb = translate(fault_addr, true, false, &fpa, &fwt, 0, nullptr, true);
                std::fprintf(stderr,
                             "xlt: FAULT_DIAG insn=%08llx elr_r=%d/%x elr_x=%d/%x far_r=%d/%x "
                             "far_w=%d/%x far_w_tlb=%d/%x pte_elr=%016llx pte_far=%016llx "
                             "ttbr0=%016llx tcr=%016llx ptw=%llu gen=%llu\n",
                             (unsigned long long)insn, elr_read, ir, elr_exec, ix,
                             far_read, fr, far_write, fw, far_write_tlb, fwt,
                             (unsigned long long)diag_pte(elr_pc),
                             (unsigned long long)diag_pte(fault_addr),
                             (unsigned long long)ttbr0, (unsigned long long)tcr,
                             (unsigned long long)ptw_walk_count, (unsigned long long)generation);
            } else if (fault_diag_count == diag_limit + 1) {
                std::fprintf(stderr,
                             "xlt: FAULT_DIAG cpu=%u suppressed after %llu entries "
                             "(set XLT_FAULT_DIAG_MAX=0 for unlimited)\n",
                             cpu_index, (unsigned long long)diag_limit);
            }
        }
        exit_reason = JitExitReason::kSyncFault;
        pending_ec = ec;
        pending_iss = iss;
        pending_elr = elr_pc;
        pending_far = fault_addr;
        pending_set_far = set_far_flag;
    }

    void record_align_fault(uint64_t fault_pc, uint64_t addr, bool is_write)
    {
        const bool from_el0 = current_el() == 0;
        const uint32_t ec = from_el0 ? 0x24u : 0x25u;
        const uint32_t iss = (is_write ? 0x40u : 0u) | 0x21u;
        last_fault_write = is_write;
        last_fault_fsc = 0x21u;
        record_sync_fault(ec, iss, fault_pc, addr, true);
    }

    void commit_pending_fault()
    {
        if (exit_reason != JitExitReason::kSyncFault)
            return;
        const uint32_t ec = pending_ec;
        const uint32_t iss = pending_iss;
        const uint64_t trap_pc = pending_elr;
        const uint64_t fault_addr = pending_far;
        const bool set_far_flag = pending_set_far;
        exit_reason = JitExitReason::kNormal;
        /* Architectural exceptions clear the local exclusive monitor. */
        excl.clear();
        if (getenv("XLT_P2_FAULT") != nullptr && set_far_flag) {
            fprintf(stderr,
                    "P2FAULT(JIT) ec=%x pc=%llx far=%llx iss=%x el=%u sctlr=%llx ttbr0=%llx "
                    "ttbr1=%llx tcr=%llx vbar=%llx sp=%llx\n",
                    ec, (unsigned long long)trap_pc, (unsigned long long)fault_addr, iss,
                    current_el(), (unsigned long long)sctlr, (unsigned long long)ttbr0,
                    (unsigned long long)ttbr1, (unsigned long long)tcr, (unsigned long long)vbar,
                    (unsigned long long)regs->sp);
        }
        take_exception(ec, iss, trap_pc, fault_addr, set_far_flag);
    }

    bool shadow_read_bytes(uint64_t addr, unsigned len, uint8_t *out, uint32_t *fail_fsc)
    {
        for (unsigned i = 0; i < len; ++i) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            if (!translate(addr + i, false, false, &pa, &fsc, -1, nullptr, true)) {
                if (fail_fsc) *fail_fsc = fsc;
                return false;
            }
            if (!phys_ok(pa, 1)) {
                if (fail_fsc) *fail_fsc = 0x06;
                return false;
            }
            read_phys(pa, 1, &out[i]);
        }
        return true;
    }

    void shadow_check_vecld(CpuRegs *cregs, uint64_t pc, uint64_t addr, uint64_t meta,
                            uint64_t r12, uint64_t r13)
    {
        static std::atomic<uint64_t> total_checks{0};
        static std::atomic<uint64_t> mismatches{0};
        const uint64_t cnt = total_checks.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((cnt & 0x3fffffULL) == 0) {
            std::fprintf(stderr, "VECLD-SHADOW heartbeat checks=%llu mismatches=%llu\n",
                         (unsigned long long)cnt,
                         (unsigned long long)mismatches.load(std::memory_order_relaxed));
            std::fflush(stderr);
        }
        const unsigned width = static_cast<unsigned>(meta & 0xffu);
        const bool pair = ((meta >> 8) & 1u) != 0;
        const unsigned v0 = static_cast<unsigned>((meta >> 16) & 0x1fu);
        const unsigned v1 = static_cast<unsigned>((meta >> 24) & 0x1fu);
        const unsigned total = pair ? width * 2u : width;
        uint8_t buf[32] = {};
        uint32_t fsc = 0;
        if (!shadow_read_bytes(addr, total, buf, &fsc)) {
            const uint64_t m = mismatches.fetch_add(1, std::memory_order_relaxed) + 1;
            if (m <= 40) {
                uint32_t word = 0;
                fetch(pc, &word);
                uint64_t exp_r12 = 0, exp_r13 = 0, stag = 0, sgen = 0;
                if (soft_tlb != nullptr) {
                    const uint8_t mode = mmu_mode();
                    const uint64_t ep_lo = (mode == 3) ? soft_tlb->tlb_epoch_el0 : soft_tlb->tlb_epoch;
                    const uint64_t ep_hi = (mode == 3) ? soft_tlb->tlb_epoch_el0_hi : soft_tlb->tlb_epoch_hi;
                    exp_r12 = ep_lo | soft_tlb->asid_shift;
                    exp_r13 = ep_hi | soft_tlb->asid_shift_hi;
                    if (mode >= 1 && mode <= 3) {
                        const JitTlbEntry &te = soft_tlb->tables[mode - 1][(addr >> 12) & kSoftTlbMask];
                        stag = te.tag_r;
                        sgen = te.gen;
                    }
                }
                std::fprintf(stderr,
                             "VECLD-SHADOW-FAULT #%llu cpu=%u el=%u mode=%u pc=%016llx insn=%08x "
                             "addr=%016llx w=%u pair=%u fsc=0x%x r12=%016llx/%016llx r13=%016llx/%016llx "
                             "slot=(tag=%016llx gen=%016llx)\n",
                             (unsigned long long)m, cpu_index, current_el(), mmu_mode(),
                             (unsigned long long)pc, word, (unsigned long long)addr, width,
                             pair ? 1u : 0u, fsc,
                             (unsigned long long)r12, (unsigned long long)exp_r12,
                             (unsigned long long)r13, (unsigned long long)exp_r13,
                             (unsigned long long)stag, (unsigned long long)sgen);
                std::fflush(stderr);
            }
            return;
        }
        auto load_u64 = [&](unsigned off, unsigned sz) -> uint64_t {
            uint64_t v = 0;
            for (unsigned i = 0; i < sz; ++i)
                v |= static_cast<uint64_t>(buf[off + i]) << (8u * i);
            return v;
        };
        uint64_t exp_lo0 = 0, exp_hi0 = 0, exp_lo1 = 0, exp_hi1 = 0;
        if (width == 16) {
            exp_lo0 = load_u64(0, 8);
            exp_hi0 = load_u64(8, 8);
            if (pair) {
                exp_lo1 = load_u64(16, 8);
                exp_hi1 = load_u64(24, 8);
            }
        } else {
            exp_lo0 = load_u64(0, width);
            if (pair) exp_lo1 = load_u64(width, width);
        }
        bool bad = false;
        if (pair && v0 == v1) {
            if (cregs->v[v1].lo != exp_lo1 || cregs->v[v1].hi != exp_hi1) bad = true;
        } else {
            if (cregs->v[v0].lo != exp_lo0 || cregs->v[v0].hi != exp_hi0) bad = true;
            if (pair && (cregs->v[v1].lo != exp_lo1 || cregs->v[v1].hi != exp_hi1)) bad = true;
        }
        /* Also check R12/R13 SoftTLB epoch registers against live JitTlbState. */
        bool bad_ep = false;
        uint64_t exp_r12 = r12, exp_r13 = r13;
        if (soft_tlb != nullptr) {
            const uint8_t mode = mmu_mode();
            const uint64_t ep_lo = (mode == 3) ? soft_tlb->tlb_epoch_el0 : soft_tlb->tlb_epoch;
            const uint64_t ep_hi = (mode == 3) ? soft_tlb->tlb_epoch_el0_hi : soft_tlb->tlb_epoch_hi;
            exp_r12 = ep_lo | soft_tlb->asid_shift;
            exp_r13 = ep_hi | soft_tlb->asid_shift_hi;
            if (r12 != exp_r12 || r13 != exp_r13) bad_ep = true;
        }
        if (bad) {
            const uint64_t m = mismatches.fetch_add(1, std::memory_order_relaxed) + 1;
            if (m <= 40) {
                uint32_t word = 0;
                fetch(pc, &word);
                std::fprintf(stderr,
                             "VECLD-SHADOW-MISMATCH #%llu cpu=%u el=%u mode=%u pc=%016llx insn=%08x "
                             "addr=%016llx w=%u pair=%u v0=%u v1=%u "
                             "got0=%016llx:%016llx exp0=%016llx:%016llx "
                             "got1=%016llx:%016llx exp1=%016llx:%016llx "
                             "bad_val=%d bad_ep=%d r12=%016llx/%016llx r13=%016llx/%016llx\n",
                             (unsigned long long)m, cpu_index, current_el(), mmu_mode(),
                             (unsigned long long)pc, word, (unsigned long long)addr, width,
                             pair ? 1u : 0u, v0, v1,
                             (unsigned long long)cregs->v[v0].hi, (unsigned long long)cregs->v[v0].lo,
                             (unsigned long long)exp_hi0, (unsigned long long)exp_lo0,
                             (unsigned long long)cregs->v[v1].hi, (unsigned long long)cregs->v[v1].lo,
                             (unsigned long long)exp_hi1, (unsigned long long)exp_lo1,
                             bad ? 1 : 0, bad_ep ? 1 : 0,
                             (unsigned long long)r12, (unsigned long long)exp_r12,
                             (unsigned long long)r13, (unsigned long long)exp_r13);
                std::fflush(stderr);
            }
        }
    }

    bool mmu_slow_read(uint64_t address, unsigned size, uint64_t pc, uint64_t *value)
    {
        if (hwmmu_audit_enabled())
            hwmmu_audit_data_access(cpu_index, cpu_index >= 8u, address, pc, false, true,
                                    current_el());
        if (soft_tlb != nullptr)
            soft_tlb->tlb_misses++;
        uint64_t result = 0;
        const bool from_el0 = current_el() == 0;
        const uint32_t ec = from_el0 ? 0x24u : 0x25u;
        if (access_span_ok(address, size)) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            WalkExtra extra;
            if (!translate(address, false, false, &pa, &fsc, -1, &extra)) {
                last_fault_write = false;
                last_fault_fsc = fsc;
                record_sync_fault(ec, fsc & 0x3fu, pc, address, true);
                return false;
            }
            if (!phys_ok(pa, size)) {
                last_fault_write = false;
                last_fault_fsc = 0x06;
                record_sync_fault(ec, 0x06, pc, address, true);
                return false;
            }
            soft_tlb_fill(address, pa, extra.read_ok, extra.write_ok);
            uint8_t bytes[8] = {};
            read_phys(pa, size, bytes);
            for (unsigned i = 0; i < size; i++)
                result |= static_cast<uint64_t>(bytes[i]) << (8 * i);
            *value = result;
            return true;
        }
        uint64_t pas[8] = {};
        const unsigned capped = size <= 8 ? size : 8;
        for (unsigned i = 0; i < capped; i++) {
            uint32_t fsc = 0;
            if (!translate(address + i, false, false, &pas[i], &fsc)) {
                last_fault_write = false;
                last_fault_fsc = fsc;
                record_sync_fault(ec, fsc & 0x3fu, pc, address + i, true);
                return false;
            }
        }
        for (unsigned i = 0; i < capped; i++) {
            if (!phys_ok(pas[i], 1)) {
                last_fault_write = false;
                last_fault_fsc = 0x06;
                record_sync_fault(ec, 0x06, pc, address + i, true);
                return false;
            }
        }
        for (unsigned i = 0; i < capped; i++) {
            uint8_t byte = 0;
            read_phys(pas[i], 1, &byte);
            result |= static_cast<uint64_t>(byte) << (8 * i);
        }
        *value = result;
        return true;
    }

    bool mmu_slow_write(uint64_t address, unsigned size, uint64_t pc, uint64_t value)
    {
        if (hwmmu_audit_enabled())
            hwmmu_audit_data_access(cpu_index, cpu_index >= 8u, address, pc, true, true,
                                    current_el());
        StorePcHintScope pc_hint(&store_pc_hint, pc);
        if (soft_tlb != nullptr)
            soft_tlb->tlb_misses++;
        const bool from_el0 = current_el() == 0;
        const uint32_t ec = from_el0 ? 0x24u : 0x25u;
        if (access_span_ok(address, size)) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            WalkExtra extra;
            if (!translate(address, true, false, &pa, &fsc, -1, &extra)) {
                last_fault_write = true;
                last_fault_fsc = fsc;
                record_sync_fault(ec, 0x40u | (fsc & 0x3fu), pc, address, true);
                return false;
            }
            if (!phys_ok(pa, size)) {
                last_fault_write = true;
                last_fault_fsc = 0x06;
                record_sync_fault(ec, 0x06, pc, address, true);
                return false;
            }
            /* Skip soft_tlb_fill() (and its seq_cst fence) when a store only entered the slow
             * path for xlt_excl_line_mask invalidation on an already-valid SoftTLB write slot. */
            bool stlb_valid = false;
            if (soft_tlb != nullptr) {
                const uint8_t m = mmu_mode();
                if (m >= 1 && m <= 3) {
                    const uint64_t cva = untag_va(address, false);
                    const uint64_t vp = cva & ~0xfffULL;
                    const uint64_t asid_bits =
                        (asid_for_va(vp) & 0xffffULL) << kSoftTlbAsidShift;
                    const JitTlbEntry &e = soft_tlb->tables[m - 1][(vp >> 12) & kSoftTlbMask];
                    stlb_valid =
                        __atomic_load_n(&e.tag_w, __ATOMIC_ACQUIRE) == vp &&
                        e.gen == (__atomic_load_n(
                                      (m == 3) ? (((vp >> 55) & 1u) != 0
                                                      ? &soft_tlb->tlb_epoch_el0_hi
                                                      : &soft_tlb->tlb_epoch_el0)
                                               : (((vp >> 55) & 1u) != 0
                                                      ? &soft_tlb->tlb_epoch_hi
                                                      : &soft_tlb->tlb_epoch),
                                      __ATOMIC_ACQUIRE) |
                                  asid_bits);
                }
            }
            if (!stlb_valid)
                soft_tlb_fill(address, pa, extra.read_ok, extra.write_ok);
            if (__atomic_load_n(&xlt_excl_active, __ATOMIC_ACQUIRE) != 0u)
                xlt_excl_invalidate(pa, size);
            write_phys(pa, size, value);
            return true;
        }
        /* Validate all bytes before writing any byte to avoid partial cross-page writes on fault. */
        uint64_t pas[8] = {};
        const unsigned capped = size <= 8 ? size : 8;
        for (unsigned i = 0; i < capped; i++) {
            uint32_t fsc = 0;
            if (!translate(address + i, true, false, &pas[i], &fsc)) {
                last_fault_write = true;
                last_fault_fsc = fsc;
                record_sync_fault(ec, 0x40u | (fsc & 0x3fu), pc, address + i, true);
                return false;
            }
        }
        for (unsigned i = 0; i < capped; i++) {
            if (!phys_ok(pas[i], 1)) {
                last_fault_write = true;
                last_fault_fsc = 0x06;
                record_sync_fault(ec, 0x06, pc, address + i, true);
                return false;
            }
        }
        for (unsigned i = 0; i < capped; i++) {
            if (xlt_excl_active)
                xlt_excl_invalidate(pas[i], 1);
            write_phys(pas[i], 1, static_cast<uint8_t>(value >> (8 * i)));
        }
        return true;
    }

    bool mmu_excl_pa(uint64_t va, uint64_t *pa)
    {
        if ((sctlr & 1) == 0) {
            *pa = va;
            return true;
        }
        uint32_t fsc = 0;
        return translate(va, false, false, pa, &fsc);
    }

    uint64_t excl_key(uint64_t va)
    {
        uint64_t pa = va;
        if ((sctlr & 1) != 0)
            (void)mmu_excl_pa(va, &pa);
        return pa;
    }

    void mmu_excl_reserve_val(uint64_t va, uint32_t size, uint64_t val_lo, uint64_t val_hi)
    {
        uint64_t pa = va;
        if ((sctlr & 1) != 0)
            (void)mmu_excl_pa(va, &pa);
        excl.reserve_val(pa, size, val_lo, val_hi);
        if (hwmmu_vcpu != nullptr) {
            hwmmu_vcpu->vm()->add_excl_wp_page(pa);
            hwmmu_vcpu->queue_excl_wp_pa(pa);
        }
    }

    /* Single-copy atomic LDXP/LDAXP (returns 0=success, 1=guest fault). */
    uint32_t mmu_ldxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t *v0_out, uint64_t *v1_out,
                      bool jit_caller)
    {
        if (size != 4 && size != 8)
            return 1u;
        const uint64_t prev_pc = cur_pc;
        const bool prev_jit = lse_jit_caller;
        cur_pc = pc;
        lse_jit_caller = jit_caller;
        auto restore = [&]() {
            cur_pc = prev_pc;
            lse_jit_caller = prev_jit;
        };

        const uint32_t total = size * 2;
        if ((va & (total - 1)) != 0) {
            if (jit_caller)
                record_align_fault(pc, va, false);
            else
                (void)alignment_fault(va, total, false);
            restore();
            return 1u;
        }
        uint64_t pa = va;
        WalkExtra extra;
        bool has_ram = false;
        uint8_t *host_bytes = nullptr;
        bool writable = false;
        if (access_span_ok(va, total)) {
            uint32_t fsc = 0;
            if (!translate(va, false, false, &pa, &fsc, -1, &extra)) {
                lse_access_fault(va, false, fsc);
                restore();
                return 1u;
            }
            soft_tlb_fill(va, pa, extra.read_ok, extra.write_ok);
            if (!phys_ok(pa, total)) {
                lse_access_fault(va, false, 0x06);
                restore();
                return 1u;
            }
            if (ram_lookup(pa, total, &host_bytes)) {
                has_ram = true;
                writable = extra.write_ok && !ram_readonly(pa, total);
            }
        }
        uint64_t v0 = 0;
        uint64_t v1 = 0;
        if (has_ram) {
            if (size == 4) {
                const uint64_t v64 = __atomic_load_n(
                    reinterpret_cast<const uint64_t *>(host_bytes), __ATOMIC_ACQUIRE);
                v0 = v64 & 0xffffffffull;
                v1 = v64 >> 32;
            } else if (writable && (reinterpret_cast<uintptr_t>(host_bytes) & 15u) == 0) {
                (void)lse_host_cas16(reinterpret_cast<uint64_t *>(host_bytes), &v0, &v1, 0, 0,
                                     __ATOMIC_SEQ_CST);
            } else {
                v0 = __atomic_load_n(reinterpret_cast<const uint64_t *>(host_bytes),
                                     __ATOMIC_ACQUIRE);
                v1 = __atomic_load_n(reinterpret_cast<const uint64_t *>(host_bytes + 8),
                                     __ATOMIC_ACQUIRE);
            }
            excl.reserve_val(pa, total, v0, v1);
        } else {
            if (!lse_fallback_read(va, size, &v0) || !lse_fallback_read(va + size, size, &v1)) {
                restore();
                return 1u;
            }
            excl.reserve_val(excl_key(va), total, v0, v1);
        }
        *v0_out = v0;
        *v1_out = v1;
        restore();
        return 0u;
    }

    /* Atomic STXR/STLXR (returns 0=success, 1=fail, 2=guest fault).
     * Combines PA-keyed monitor claim with a host atomic CAS against the value read by LDXR,
     * closing both the VA/PA invalidation gap and the claim->store TOCTOU window against
     * concurrent LSE (swplh/cas/ldadd) and STXR on peer vCPUs. */
    uint32_t mmu_stxr(uint64_t pc, uint64_t va, uint32_t size, uint64_t val, bool jit_caller)
    {
        const uint64_t prev_pc = cur_pc;
        const bool prev_jit = lse_jit_caller;
        cur_pc = pc;
        lse_jit_caller = jit_caller;
        auto restore = [&]() {
            cur_pc = prev_pc;
            lse_jit_caller = prev_jit;
            if (hwmmu_vcpu != nullptr && __atomic_load_n(&xlt_excl_active, __ATOMIC_ACQUIRE) == 0u)
                hwmmu_vcpu->vm()->clear_excl_wp_pages();
        };

        uint64_t pa = va;
        if ((sctlr & 1) != 0 && !mmu_excl_pa(va, &pa)) {
            excl.clear();
            restore();
            return 1u;
        }
        uint64_t exp_lo = 0, exp_hi = 0;
        bool has_val = false;
        if (!excl.claim_val(pa, size, false, &exp_lo, &exp_hi, &has_val)) {
            restore();
            return 1u;
        }
        if ((va & (size - 1)) != 0) {
            if (jit_caller)
                record_align_fault(pc, va, true);
            else
                (void)alignment_fault(va, size, true);
            restore();
            return 2u;
        }
        uint8_t *host_bytes = nullptr;
        uint64_t pa_w = 0;
        const int st = lse_host_target(va, size, &host_bytes, &pa_w);
        if (st == 1) {
            restore();
            return 2u;
        }
        if (st == 0 && has_val) {
            bool wrote = false;
            switch (size) {
            case 1:
                (void)lse_host_cas<uint8_t>(host_bytes, exp_lo, val, __ATOMIC_SEQ_CST,
                                            __ATOMIC_RELAXED, &wrote);
                break;
            case 2:
                (void)lse_host_cas<uint16_t>(reinterpret_cast<uint16_t *>(host_bytes), exp_lo, val,
                                             __ATOMIC_SEQ_CST, __ATOMIC_RELAXED, &wrote);
                break;
            case 4:
                (void)lse_host_cas<uint32_t>(reinterpret_cast<uint32_t *>(host_bytes), exp_lo, val,
                                             __ATOMIC_SEQ_CST, __ATOMIC_RELAXED, &wrote);
                break;
            case 8:
                (void)lse_host_cas<uint64_t>(reinterpret_cast<uint64_t *>(host_bytes), exp_lo, val,
                                             __ATOMIC_SEQ_CST, __ATOMIC_RELAXED, &wrote);
                break;
            default:
                restore();
                return 1u;
            }
            if (wrote)
                lse_host_note(va, pa_w, host_bytes, size, exp_lo, val);
            restore();
            return wrote ? 0u : 1u;
        }
        xlt_excl_invalidate(excl_key(va), size);
        const bool ok = lse_fallback_write(va, size, val);
        restore();
        return ok ? 0u : 2u;
    }

    /* Atomic STXP/STLXP (returns 0=success, 1=fail, 2=guest fault). */
    uint32_t mmu_stxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t v0, uint64_t v1,
                      bool jit_caller)
    {
        if (size != 4 && size != 8)
            return 1u;
        const uint64_t prev_pc = cur_pc;
        const bool prev_jit = lse_jit_caller;
        cur_pc = pc;
        lse_jit_caller = jit_caller;
        auto restore = [&]() {
            cur_pc = prev_pc;
            lse_jit_caller = prev_jit;
            if (hwmmu_vcpu != nullptr && __atomic_load_n(&xlt_excl_active, __ATOMIC_ACQUIRE) == 0u)
                hwmmu_vcpu->vm()->clear_excl_wp_pages();
        };

        uint64_t pa = va;
        if ((sctlr & 1) != 0 && !mmu_excl_pa(va, &pa)) {
            excl.clear();
            restore();
            return 1u;
        }
        uint64_t exp_lo = 0, exp_hi = 0;
        bool has_val = false;
        if (!excl.claim_val(pa, size, true, &exp_lo, &exp_hi, &has_val)) {
            restore();
            return 1u;
        }
        const uint32_t total = size * 2;
        if ((va & (total - 1)) != 0) {
            if (jit_caller)
                record_align_fault(pc, va, true);
            else
                (void)alignment_fault(va, total, true);
            restore();
            return 2u;
        }
        uint8_t *host_bytes = nullptr;
        uint64_t pa_w = 0;
        const int st = lse_host_target(va, total, &host_bytes, &pa_w);
        if (st == 1) {
            restore();
            return 2u;
        }
        if (st == 0 && has_val) {
            bool wrote = false;
            if (size == 4) {
                const uint64_t exp64 =
                    (exp_lo & 0xffffffffull) | ((exp_hi & 0xffffffffull) << 32);
                const uint64_t new64 = (v0 & 0xffffffffull) | ((v1 & 0xffffffffull) << 32);
                (void)lse_host_cas<uint64_t>(reinterpret_cast<uint64_t *>(host_bytes), exp64,
                                             new64, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED, &wrote);
                if (wrote)
                    lse_host_note(va, pa_w, host_bytes, 8, exp64, new64);
            } else {
                if ((reinterpret_cast<uintptr_t>(host_bytes) & 15u) != 0) {
                    static std::mutex stxp_pair_lock;
                    std::lock_guard<std::mutex> g(stxp_pair_lock);
                    const uint64_t got_lo = *reinterpret_cast<const uint64_t *>(host_bytes);
                    const uint64_t got_hi = *reinterpret_cast<const uint64_t *>(host_bytes + 8);
                    if (got_lo == exp_lo && got_hi == exp_hi) {
                        *reinterpret_cast<uint64_t *>(host_bytes) = v0;
                        *reinterpret_cast<uint64_t *>(host_bytes + 8) = v1;
                        wrote = true;
                    }
                } else {
                    uint64_t elo = exp_lo, ehi = exp_hi;
                    wrote = lse_host_cas16(reinterpret_cast<uint64_t *>(host_bytes), &elo, &ehi,
                                           v0, v1, __ATOMIC_SEQ_CST);
                }
                if (wrote) {
                    const uint64_t pa_hi =
                        (pa_w == kLsePaDeferred) ? kLsePaDeferred : (pa_w + 8);
                    lse_host_note(va, pa_w, host_bytes, 8, exp_lo, v0);
                    lse_host_note(va + 8, pa_hi, host_bytes + 8, 8, exp_hi, v1);
                }
            }
            restore();
            return wrote ? 0u : 1u;
        }
        xlt_excl_invalidate(excl_key(va), total);
        const bool ok = lse_fallback_write(va, size, v0) &&
                        lse_fallback_write(va + size, size, v1);
        restore();
        return ok ? 0u : 2u;
    }

    bool poll_irq(bool check_timer = true)
    {
        /* Internal mode refreshes the embedded timer model before the mask check so a
         * deadline that already elapsed shows up as an asserted GIC line.  External mode
         * must not: the host owns CNT/P routing and internal GIC/timer state stays
         * untouched (M1.2). */
        if (check_timer && !external_gic())
            timer_update();
        return take_pending_interrupt();
    }

    int step_one(std::string *error)
    {
        g_dump_impl_void = this;
        g_dump_cb = stop_dump_thunk;
        /* Interpreter trampolines (exclusive monitor, event, sysregs) resolve through the
         * process-wide current-engine slot; bind it so a directly driven engine (tests, unit
         * harnesses) uses its own per-vCPU state instead of the shared fallback. */
        g_engine = owner;
        publish_tlb_epoch();
        cur_pc = regs->pc;
        call_trace_check(cur_pc);
        if (force_ret_take(fr_cfg_, regs, cur_pc, kernel_anchor_, host))
            return 0;
        if ((pstate & (1u << 20)) != 0) {
            deliver_illegal_state(cur_pc);
            return 0;
        }
        uint32_t word = 0;
        if (!fetch(cur_pc, &word)) {
            return 0;
        }
        if (in_regs_trace(cur_pc)) {
            print_regs_trace(regs, cur_pc, word);
            print_regs_trace_str(regs);
        }
        if (kernel_anchor_ == 0 && host != nullptr && host->kernel_entry_pc != 0) {
            /* The host knows the image's entry (LC_UNIXTHREAD) exactly; the
             * in-guest pattern can also occur in pages patched before it. */
            set_kernel_anchor(host->kernel_entry_pc);
        }
        if (kernel_anchor_ == 0 && is_kernel_entry_pc(cur_pc)) {
            /* Prefer the host-provided entry so the anchor does not depend on which pc
             * happened to hit the pattern first. */
            set_kernel_anchor(host != nullptr && host->kernel_entry_pc != 0
                                  ? host->kernel_entry_pc : cur_pc);
        }
        /* M1.27: XLT_LAST_PCS ring — the last executed instructions, dumped on a fatal.
         * XLT_LAST_PCS_AFTER_OFF=<off> starts recording only once pc - kernel_anchor >= off
         * (the KASLR slide moves every run, the offset from the kernel entry does not). */
        {
            static const bool last_pcs_on = [] {
                const char *e = std::getenv("XLT_LAST_PCS");
                if (e != nullptr && e[0] != '\0')
                    return true;
                /* M1.32aa: vCPU forensics dumps the last PCs, so it arms the same ring. */
                const char *f = std::getenv("XLT_VCPU_FORENSICS");
                return f != nullptr && f[0] != '\0';
            }();
            static const bool last_pcs_after_set = [] {
                const char *e = std::getenv("XLT_LAST_PCS_AFTER_OFF");
                return e != nullptr && e[0] != '\0';
            }();
            static const int64_t last_pcs_after_off = [] {
                const char *e = std::getenv("XLT_LAST_PCS_AFTER_OFF");
                return e != nullptr && e[0] != '\0' ? std::strtoll(e, nullptr, 0) : 0ll;
            }();
            if (last_pcs_on && (!last_pcs_after_set || kernel_anchor_ != 0)) {
                if (!last_pcs_after_set ||
                    static_cast<int64_t>(cur_pc - kernel_anchor_) >= last_pcs_after_off)
                    xlt_last_pcs_record(cur_pc, word);
            }
        }
        /* XLT_INSN_TRACE_PC_OFF=<lo>:<hi>: bringup's KASLR-proof window (matching bringup-dev's
         * local build): the window is compared on the low 14 bits (pc & 0x3fff), so a window
         * must stay inside one 16K page.  Prints the full pc plus the architectural state the
         * FIPS POST failure needs (el/sp/lr/x0..x3). */
        maybe_dump(cur_pc);
        if (in_insn_trace_window(cur_pc) && insn_trace_hits < 400000u) {
            std::fprintf(stderr,
                         "xlt: INSNOFF pc=%llx insn=%08x el=%u sp=%llx lr=%llx "
                         "x0=%llx x1=%llx x2=%llx x3=%llx x8=%llx x9=%llx x10=%llx x11=%llx "
                         "x14=%llx x16=%llx x20=%llx x21=%llx "
                         "x24=%llx x25=%llx x26=%llx w0=%x\n",
                         (unsigned long long)cur_pc, word, current_el(),
                         (unsigned long long)regs->sp, (unsigned long long)regs->x[30],
                         (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                         (unsigned long long)regs->x[2], (unsigned long long)regs->x[3],
                         (unsigned long long)regs->x[8], (unsigned long long)regs->x[9],
                         (unsigned long long)regs->x[10], (unsigned long long)regs->x[11],
                         (unsigned long long)regs->x[14], (unsigned long long)regs->x[16],
                         (unsigned long long)regs->x[20], (unsigned long long)regs->x[21],
                         (unsigned long long)regs->x[24], (unsigned long long)regs->x[25],
                         (unsigned long long)regs->x[26], (unsigned)regs->x[0]);
        }
        /* XLT_SPTM_WALK_LOG: SPTM page-table walker / map_page entry trace (t121).  Read-only:
         * peeks guest memory through the engine's own translate() with the TLB bypassed, so
         * nothing in the guest state is modified. */
        {
            static const bool sptm_walk_log = [] {
                const char *e = std::getenv("XLT_SPTM_WALK_LOG");
                return e != nullptr && e[0] != '\0';
            }();
            const uint64_t vb = gxf_regs[kVregVbarGl11];
            if (sptm_walk_log && vb != 0 && cur_pc >= vb) {
                const uint64_t rel = cur_pc - vb;
                auto peek_u64 = [&](uint64_t va) -> uint64_t {
                    uint64_t pa = 0;
                    uint32_t fsc = 0;
                    if (!translate(va, false, false, &pa, &fsc, -1, nullptr, false))
                        return 0;
                    uint8_t b[8];
                    if (read_phys(pa, 8, b) != 8)
                        return 0;
                    uint64_t v = 0;
                    for (unsigned i = 0; i < 8; i++)
                        v |= static_cast<uint64_t>(b[i]) << (8 * i);
                    return v;
                };
                if (rel == 0x17d48) {
                    std::fprintf(stderr,
                                 "xlt: SWALK entry pmap=%llx va=%llx level=%llx x3=%llx x4=%llx "
                                 "el=%u g=%u ttbr0=%llx ttbr1=%llx tcr=%llx\n",
                                 (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                                 (unsigned long long)regs->x[2], (unsigned long long)regs->x[3],
                                 (unsigned long long)regs->x[4], current_el(),
                                 current_guarded() ? 1u : 0u, (unsigned long long)ttbr0,
                                 (unsigned long long)ttbr1, (unsigned long long)tcr);
                } else if (rel == 0x17db4) {
                    const uint64_t cfg = regs->x[26];
                    std::fprintf(stderr,
                                 "xlt: SWALK cfg world=%u cfg=%llx w21=%llx "
                                 "f0=%llx f38=%llx f40=%llx f48=%llx f50=%llx f58=%llx "
                                 "f60=%llx f68=%llx\n",
                                 static_cast<unsigned>(regs->x[19] != 0
                                                           ? peek_u64(regs->x[19] + 0xc) & 0xff
                                                           : 0),
                                 (unsigned long long)cfg, (unsigned long long)regs->x[21],
                                 (unsigned long long)peek_u64(cfg + 0x0),
                                 (unsigned long long)peek_u64(cfg + 0x38),
                                 (unsigned long long)peek_u64(cfg + 0x40),
                                 (unsigned long long)peek_u64(cfg + 0x48),
                                 (unsigned long long)peek_u64(cfg + 0x50),
                                 (unsigned long long)peek_u64(cfg + 0x58),
                                 (unsigned long long)peek_u64(cfg + 0x60),
                                 (unsigned long long)peek_u64(cfg + 0x68));
                } else if (rel == 0x17dc4) {
                    std::fprintf(stderr, "xlt: SWALK root root=%llx\n",
                                 (unsigned long long)regs->x[23]);
                } else if (rel == 0x29af4) {
                    std::fprintf(stderr,
                                 "xlt: SWALK map_page pmap=%llx va=%llx desc=%llx x2=%llx "
                                 "el=%u g=%u\n",
                                 (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                                 (unsigned long long)regs->x[2], (unsigned long long)regs->x[2],
                                 current_el(), current_guarded() ? 1u : 0u);
                }
            }
        }
        /* XLT_INSN_TRACE_PC=<pc>: instruction-level counterpart of XLT_PA_LOG_PC.  The JIT
         * dispatcher only sees block starts, so a stale-looking instruction that executes
         * mid-block (interpreter fall-through) never shows up there; this reports the exact
         * word the engine fetched, its PA, and the same VA through the host RAM window, so a
         * fetch disagreement with TCG can be attributed to translation vs memory content. */
        {
            static const uint64_t insn_trace_pc = [] {
                const char *e = std::getenv("XLT_INSN_TRACE_PC");
                return e != nullptr && e[0] != '\0' ? std::strtoull(e, nullptr, 0) : 0ull;
            }();
            /* XLT_INSN_TRACE_PC also accepts "start:end" to stream every instruction of a
             * window, which is what a PC-stream diff against TCG's -d exec needs. */
            static const uint64_t insn_trace_lo = [] {
                const char *e = std::getenv("XLT_INSN_TRACE_PC");
                if (e == nullptr) return 0ull;
                return std::strtoull(e, nullptr, 0);
            }();
            static const uint64_t insn_trace_hi = [] {
                const char *e = std::getenv("XLT_INSN_TRACE_PC");
                if (e == nullptr) return 0ull;
                const char *c = std::strchr(e, ':');
                return c != nullptr ? std::strtoull(c + 1, nullptr, 0) : 0ull;
            }();
            const bool in_window =
                insn_trace_hi != 0 && cur_pc >= insn_trace_lo && cur_pc < insn_trace_hi;
            if ((in_window || (insn_trace_pc != 0 && insn_trace_hi == 0 &&
                               cur_pc == insn_trace_pc)) &&
                insn_trace_hits < (in_window ? 400000u : 16u)) {
                uint64_t pa = 0;
                uint32_t fsc = 0;
                const bool mapped = translate(cur_pc, false, true, &pa, &fsc);
                std::fprintf(stderr,
                             "xlt: INSN pc=%llx insn=%08x pa=%llx mapped=%d sctlr=%llx "
                             "ttbr0=%llx ttbr1=%llx tcr=%llx el=%u sp=%llx lr=%llx\n",
                             (unsigned long long)cur_pc, word,
                             (unsigned long long)pa, mapped ? 1 : 0,
                             (unsigned long long)sctlr, (unsigned long long)ttbr0,
                             (unsigned long long)ttbr1, (unsigned long long)tcr, current_el(),
                             (unsigned long long)regs->sp, (unsigned long long)regs->x[30]);
                std::fprintf(stderr, "xlt: INSN win");
                for (unsigned j = 0; j < 32; j += 4) {
                    uint8_t b[4];
                    bool ok = true;
                    for (unsigned k = 0; k < 4; k++) {
                        uint64_t p2 = 0;
                        uint32_t f2 = 0;
                        if (!translate(cur_pc + j + k, false, true, &p2, &f2)) {
                            ok = false;
                            break;
                        }
                        read_phys(p2, 1, &b[k]);
                    }
                    if (ok)
                        std::fprintf(stderr, " %08x",
                                     (unsigned)(b[0] | (b[1] << 8) | (b[2] << 16) |
                                                (static_cast<unsigned>(b[3]) << 24)));
                    else
                        std::fprintf(stderr, " --------");
                }
                std::fprintf(stderr, "\n");
                insn_trace_hits++;
            }
        }
        if (sampling_enabled)
            sampling_p2(cur_pc, current_el(), uses_sp_elx());
        /* WFI/WFE sit in every boot-handshake polling loop; capstone costs ~2.4 us per
         * decode here, which would dominate a 62 us WFI slice and any P2-only boot region.
         * The two hint encodings are fixed, so decode them without capstone. */
        Insn insn;
        if (word == 0xd503207fu || word == 0xd503205fu) {
            const bool wfi = word == 0xd503207fu;
            insn.pc = cur_pc;
            insn.raw = word;
            insn.opcode = wfi ? Opcode::kWfi : Opcode::kWfe;
            insn.mnemonic = wfi ? "wfi" : "wfe";
            insn.operand_count = 0;
        } else {
            insn = decode(cur_pc, word);
        }
        if (insn.unsupported) {
            if (insn.undefined_encoding) {
                if (exc_trace())
                    std::fprintf(stderr, "xlt: UNDEFINED pc=%llx insn=%08x el=%u\n",
                                 (unsigned long long)cur_pc, insn.raw, current_el());
                log_undef_diag("decode_p2", cur_pc, insn.raw, 0u);
                take_exception(0x00, 0, cur_pc, 0, false);
                return 0;
            }
            if (error != nullptr) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "unsupported P2 instruction %08x at 0x%llx",
                              word, static_cast<unsigned long long>(cur_pc));
                *error = buf;
            }
            dump_fatal_context(cur_pc);
            return -1;
        }
        bool pc_written = false;
        const uint32_t fp_flags = xlt_fp_take_flags();
        if (fp_flags != 0)
            fpsr |= fp_flags;
        const uint64_t watch_old = watch_reg >= 0 ? regs->x[watch_reg] : 0;
        if (!execute(insn, &pc_written)) {
            if (error != nullptr) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "P2 execution error at %llx insn %08x",
                              static_cast<unsigned long long>(cur_pc), word);
                *error = buf;
            }
            return -1;
        }
        watch_report(cur_pc, word, watch_old);
        if (!pc_written && regs->halted == 0)
            regs->pc = cur_pc + 4;
        if (wait_yield) {
            wait_yield = false;
            if (!external_gic())
                timer_update();
            if (!take_pending_interrupt() && !wake_event_pending()) {
                if (slice_mode) {
                    if (wait_is_wfe) {
                        wfe_stalled = true;
                        wfe_pc = cur_pc;
                    } else {
                        wfi_stalled = true;
                        wfi_pc = cur_pc;
                    }
                } else {
                    struct timespec delay = {0, 1000000};
                    nanosleep(&delay, nullptr);
                }
            }
        }
        return 0;
    }

    int step_block(uint64_t max_steps, uint64_t *executed, std::string *error)
    {
        g_dump_impl_void = this;
        g_dump_cb = stop_dump_thunk;
        if (force_ret_take(fr_cfg_, regs, regs->pc, kernel_anchor_, host)) {
            if (executed != nullptr)
                *executed = 1;
            return 0;
        }
        xlt_last_pcs_install_signal_flush();
        uint64_t steps = 0;
        const uint64_t start_page = regs->pc & ~0xfffULL;
        const uint64_t start_cepoch = code_epoch;
        const uint64_t start_ic_gen = ic_verify_gen;
        const uint8_t start_mode = mmu_mode();
        while (regs->halted == 0 && steps < max_steps) {
            const uint64_t pc_before = regs->pc;
            if (step_one(error) != 0) {
                if (executed != nullptr)
                    *executed = steps;
                return -1;
            }
            steps++;
            if (regs->halted != 0)
                break;
            if (regs->pc != pc_before + 4)
                break;
            if ((regs->pc & ~0xfffULL) != start_page)
                break;
            if (code_epoch != start_cepoch || ic_verify_gen != start_ic_gen ||
                mmu_mode() != start_mode)
                break;
            /* M1.27: the XNU panic path parks the CPU on a two-instruction loop
             * (wfe; udf), so a plain "same PC twice" test never fires.  Count period-2
             * repeats of a kernel PC and dump the per-vCPU ring on the first one. */
            if (last_pcs_n >= 2 && regs->pc == last_pcs_hist[0] &&
                regs->pc >= 0xfffffe0000000000ULL && last_pcs_dumped != regs->pc) {
                last_pcs_dumped = regs->pc;
                xlt_last_pcs_dump();
            }
            last_pcs_hist[0] = last_pcs_hist[1];
            last_pcs_hist[1] = regs->pc;
            if (last_pcs_n < 2)
                last_pcs_n++;
        }
        if (executed != nullptr)
            *executed = steps;
        return 0;
    }

    uint8_t mmu_mode() const
    {
        if ((sctlr & 1) == 0)
            return 0;
        if (current_el() == 0)
            return 3;
        /* PAN keeps its own mode: the jit_mmu_test PAN-isolation case proves blocks bake the
         * PAN table selection.  The chain-churn fix is per-mode epochs instead (libxlt.cpp). */
        return (pstate & kPstatePan) != 0 ? 2 : 1;
    }

    bool p2_forced() const
    {
        return force_active || force_flat;
    }

    /* M1.17: XLT_WATCH_REG=<n> — report every interpreter instruction that changes x[n]. */
    void watch_report(uint64_t pc, uint32_t word, uint64_t oldv)
    {
        if (watch_reg < 0)
            return;
        const uint64_t newv = regs->x[watch_reg];
        if (newv == oldv)
            return;
        std::fprintf(stderr,
                     "xlt: WATCH x%d pc=0x%llx insn=%08x old=0x%llx new=0x%llx sp=0x%llx\n",
                     watch_reg, (unsigned long long)pc, word, (unsigned long long)oldv,
                     (unsigned long long)newv, (unsigned long long)regs->sp);
    }

    bool enabled() const
    {
        /* Keep enabled() unchanged for direct P2Engine::run() callers (e.g. p2_irq_test) and
         * legacy XLT_JIT_MMU=0 mode. Under XLT_JIT_MMU=1, LibXlt::run() checks p2_forced()
         * instead so SCTLR.M and gic_active do not lock execution into the interpreter. */
        if (legacy_mmu_jit && (sctlr & 1) != 0)
            return false;
        return (sctlr & 1) != 0 || gic_active || force_active || force_flat;
    }
};

P2Engine::P2Engine(const HostOps *host, CpuRegs *regs, JitTlbState *soft_tlb)
    : impl_(std::make_unique<Impl>())
{
    impl_->host = host;
    impl_->owner = this;
    static bool peer_invalidator_installed = false;
    if (!peer_invalidator_installed) {
        peer_invalidator_installed = true;
        xlt_excl_set_peer_invalidator(excl_invalidate_peers);
    }
    impl_->regs = regs;
    impl_->sp_el1 = regs->sp;
    impl_->sp_el0 = 0;
    impl_->pstate = 0x3c5;
    if (soft_tlb != nullptr) {
        impl_->soft_tlb = soft_tlb;
    } else {
        impl_->owned_soft_tlb = std::make_unique<JitTlbState>();
        impl_->soft_tlb = impl_->owned_soft_tlb.get();
    }
    impl_->soft_tlb->excl_line_mask_ptr = &xlt_excl_line_mask;
    impl_->soft_tlb->cached_fpcr = static_cast<uint32_t>(impl_->fpcr);
    impl_->sync_active_sp_slot();
    const char *jm = std::getenv("XLT_JIT_MMU");
    const char *legacy = std::getenv("XLT_MMU_JIT");
    if (jm != nullptr) {
        impl_->jit_mmu = jm[0] != '\0' && std::strcmp(jm, "0") != 0;
    } else {
        /* P3.2 default: XLT_JIT_MMU=1 unless disabled with XLT_JIT_MMU=0 or legacy XLT_MMU_JIT. */
        impl_->jit_mmu = (legacy == nullptr);
    }
    impl_->force_flat = std::getenv("XLT_P2_FORCE") != nullptr;
    impl_->legacy_mmu_jit = legacy != nullptr;
    {
        const char *ct = std::getenv("XLT_CALL_TRACE");
        if (ct != nullptr && ct[0] != '\0') {
            const char *colon = std::strchr(ct, ':');
            if (colon != nullptr) {
                impl_->call_trace_lo_ = std::strtoull(ct, nullptr, 0);
                impl_->call_trace_hi_ = std::strtoull(colon + 1, nullptr, 0);
                impl_->call_trace_on_ = impl_->call_trace_hi_ > impl_->call_trace_lo_;
            }
        }
    }
    /* M1.6: isolated engines stay out of the process-wide registry so SEV/TLBI-IS/IC IALLU do
     * not have to reach a vCPU that another host thread is executing right now.  The default
     * (cooperative) mode registers every engine, as before. */
    {
        std::unique_lock<std::shared_mutex> lock(g_engines_mutex);
        g_excl_engines.push_back(this);
        if (!g_isolated_engines)
            g_engines.push_back(this);
    }
    /* No slot writes here: g_engine is thread-local and belongs to whichever thread is about to
     * run a slice (make_current), not to the thread that happened to construct the engine. */
    {
        P2Engine *expected = nullptr;
        g_boot_engine.compare_exchange_strong(expected, this);
    }
}

P2Engine::~P2Engine()
{
    impl_->excl.clear();
    {
        std::unique_lock<std::shared_mutex> lock(g_engines_mutex);
        for (auto it = g_engines.begin(); it != g_engines.end(); ++it) {
            if (*it == this) {
                g_engines.erase(it);
                break;
            }
        }
        for (auto it = g_excl_engines.begin(); it != g_excl_engines.end(); ++it) {
            if (*it == this) {
                g_excl_engines.erase(it);
                break;
            }
        }
    }
    {
        P2Engine *expected = this;
        g_boot_engine.compare_exchange_strong(expected, nullptr);
    }
}

bool P2Engine::enabled() const
{
    return impl_->enabled();
}

JitTlbState *P2Engine::soft_tlb() const
{
    return impl_->soft_tlb;
}

bool P2Engine::p2_forced() const
{
    return impl_->p2_forced();
}

void P2Engine::activate()
{
    impl_->force_active = true;
}

void P2Engine::set_p2_forced(bool forced)
{
    impl_->force_active = forced;
}

void P2Engine::set_watch_reg(int reg)
{
    impl_->watch_reg = (reg >= 0 && reg <= 30) ? reg : -1;
}

void P2Engine::set_id_regs(const uint64_t *regs, unsigned n)
{
    impl_->set_id_regs(regs, n);
}

int P2Engine::watch_reg() const
{
    return impl_->watch_reg;
}

int P2Engine::run(uint64_t max_instructions, uint64_t *executed, std::string *error)
{
    return impl_->run(max_instructions, executed, error);
}

void P2Engine::log_translation(uint64_t pc)
{
    impl_->log_translation(pc);
}

bool P2Engine::sysreg_trap_check(uint32_t reg, int is_write, uint64_t pc)
{
    return impl_->sysreg_trap_check(reg, is_write, pc);
}

bool P2Engine::sysreg_read(uint32_t reg, uint64_t *value) const
{
    return impl_->sysreg_read(reg, value);
}

bool P2Engine::sysreg_write(uint32_t reg, uint64_t value)
{
    return impl_->sysreg_write(reg, value);
}

bool P2Engine::read_guest_bytes(uint64_t va, uint8_t *buf, unsigned n)
{
    return impl_->read_guest_bytes(va, buf, n);
}

bool P2Engine::pstate_write(uint32_t pstate, uint64_t immediate)
{
    return impl_->pstate_write(pstate, immediate);
}

void P2Engine::fpsr_or(uint32_t value)
{
    impl_->fpsr |= value;
}

void P2Engine::sp_write(uint64_t value)
{
    impl_->sp_write(value);
}

void P2Engine::eret()
{
    /* Mark the origin so an ERET-to-0 dump can tell a lifted ERET from an interpreted
     * one (the dispatcher's per-instruction fallback path calls Impl::eret directly). */
    impl_->eret_from_jit = true;
    impl_->eret();
    impl_->eret_from_jit = false;
}

bool P2Engine::mmio_read(uint64_t addr, unsigned size, uint64_t *value) const
{
    return impl_->mmio_read(addr, size, value);
}

bool P2Engine::mmio_write(uint64_t addr, unsigned size, uint64_t value)
{
    return impl_->mmio_write(addr, size, value);
}

bool P2Engine::set_irq(unsigned intid, bool level)
{
    return impl_->set_irq(intid, level);
}

void P2Engine::set_irq_level(bool fiq, bool level)
{
    impl_->set_irq_level(fiq, level);
}

void P2Engine::flat_data_abort(uint64_t addr, unsigned size, uint64_t pc, bool write)
{
    impl_->flat_data_abort(addr, size, pc, write);
}

bool P2Engine::has_pending_fault() const
{
    return impl_->has_pending_fault();
}

void P2Engine::make_current()
{
    /* M1.6: the slot is thread-local, so this binds only the calling thread's slice. */
    g_engine = this;
    /* The host knows the image's LC_UNIXTHREAD entry, so the kernel anchor does not have to
     * wait for the entry pattern (or a VBAR write) to be executed.  Without this a JIT-only
     * run -- one that never passes through the interpreter -- has kernel_anchor_ == 0 and
     * every link/file debug window fails to resolve (0 XLTC / 0 XR lines). */
    if (impl_->kernel_anchor_ == 0 && impl_->host != nullptr &&
        impl_->host->kernel_entry_pc != 0) {
        impl_->set_kernel_anchor(impl_->host->kernel_entry_pc);
    }
    /* A slice always starts with its own TLB epoch published (after draining any pending
     * remote TLBI/IC), so a block linked against the SoftTLB cannot hit a stale entry. */
    impl_->sync_remote_invalidations();
    impl_->publish_tlb_epoch();
    /* Trace one line per vCPU switch: enough to prove every vCPU runs its own slice without
     * perturbing the schedule. */
    thread_local unsigned trace_cpu = ~0u;
    if (impl_->smp_trace_ && impl_->cpu_index != trace_cpu) {
        trace_cpu = impl_->cpu_index;
        std::fprintf(stderr, "XLTSMP cpu=%u tlb_epoch=%llx excl=%d event=%d\n", impl_->cpu_index,
                     static_cast<unsigned long long>(impl_->tlb_epoch_local),
                     impl_->excl.valid() ? 1 : 0, impl_->event_flag ? 1 : 0);
    }
}

void P2Engine::clear_current()
{
    /* Slice end (M1.6): drop this thread's binding so a later trampoline call cannot resolve a
     * torn-down engine.  Only the owning thread can observe the slot, hence the comparison. */
    if (g_engine == this)
        g_engine = nullptr;
}

ExclusiveMonitor &P2Engine::excl()
{
    return impl_->excl;
}

void P2Engine::set_event()
{
    impl_->event_flag = true;
}

bool P2Engine::consume_event()
{
    const bool had = impl_->event_flag;
    impl_->event_flag = false;
    return had;
}

/* Called by xlt_excl_invalidate() after the storing vCPU invalidated its own monitor: every
 * other vCPU watching this physical block must drop its reservation too. */
static void excl_invalidate_peers(uint64_t addr, uint32_t size)
{
    /* Every engine, isolated included: g_engines is the SEV/TLBI/IC broadcast set and is
     * empty in accel mode, which would leave the other vCPUs' monitors armed across a
     * conflicting store (ticket locks then hand out the same ticket twice).  The registry
     * lock is held while the snapshot is used, like for_each_engine, so an engine cannot be
     * destroyed under the call; the callback only takes the target monitor's spinlock. */
    std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
    for (P2Engine *engine : g_excl_engines)
        engine->excl().invalidate(addr, size);
}

void P2Engine::request_halt()
{
    impl_->halt_flag.store(1, std::memory_order_relaxed);
}

bool P2Engine::halt_requested() const
{
    return impl_->halt_flag.load(std::memory_order_relaxed) != 0 || xlt::halt_requested();
}

/* M1.5a: a host kick wakes a vCPU parked on WFI/WFE. It is explicitly not a halt: the guest
 * stays runnable and the next slice simply re-executes the wait. */
void P2Engine::clear_wfi_stall()
{
    impl_->wfi_stalled = false;
    impl_->wfe_stalled = false;
    impl_->wait_yield = false;
}

void P2Engine::broadcast_event()
{
    /* SEV is local-only for an isolated engine: the registry snapshot is empty in that mode, so
     * the flag below never leaves this vCPU.  Trace it when asked so bring-up can prove the
     * guest never relies on a cross-CPU SEV (XLT_SEV_TRACE=1). */
    static const bool sev_trace = std::getenv("XLT_SEV_TRACE") != nullptr;
    if (sev_trace) {
        std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
        std::fprintf(stderr, "xlt: SEV isolated=%d peers=%zu\n", g_isolated_engines ? 1 : 0,
                     g_engines.size());
    }
    /* The broadcasting engine is not in its own snapshot, so it always receives the event. */
    if (g_engine != nullptr)
        g_engine->impl_->event_flag = true;
    for_each_engine([](P2Engine *engine) { engine->impl_->event_flag = true; });
}

void P2Engine::set_cpu(unsigned index, unsigned count)
{
    impl_->cpu_index = index;
    impl_->excl.set_watch_hint(static_cast<int8_t>(index & 7u));
    impl_->cpu_index_atomic.store(index, std::memory_order_release);
    impl_->cpu_count = count == 0 ? 1 : count;
    impl_->publish_tlb_epoch();
    xlt_last_pcs_set_vcpu(index);
}

unsigned P2Engine::cpu_index() const
{
    return impl_->cpu_index;
}

unsigned P2Engine::cpu_count() const
{
    return impl_->cpu_count;
}

void P2Engine::set_mpidr_affinity(uint64_t affinity)
{
    impl_->mpidr_affinity_override = true;
    impl_->mpidr_affinity = affinity & 0xffffffull;
}

void P2Engine::clear_mpidr_affinity()
{
    impl_->mpidr_affinity_override = false;
    impl_->mpidr_affinity = 0;
}

void P2Engine::set_slice_mode(bool enabled)
{
    impl_->slice_mode = enabled;
}

void P2Engine::request_off()
{
    impl_->off_requested = true;
}

bool P2Engine::take_off_request()
{
    if (!impl_->off_requested)
        return false;
    impl_->off_requested = false;
    return true;
}

/* ---- M1.5c: PSCI 0.2/1.0 conduit and the Apple hypervisor HVC ABI ---------------------- */

namespace
{

/* PSCI return values (PSCI 1.0, table 6): errors are negative 32-bit values in W0. */
constexpr uint64_t kPsciSuccess = 0;
constexpr uint64_t kPsciInvalidParams = ~0ull;      /* -1 */
constexpr uint64_t kPsciNotSupported = ~1ull;       /* -2 */
constexpr uint64_t kPsciAlreadyOn = ~2ull;          /* -3 */
constexpr uint64_t kPsciInternalFailure = ~4ull;    /* -5 */
constexpr uint64_t kPsciNotPresent = ~5ull;         /* -6 */
constexpr uint64_t kPsciVersionValue = 0x00010001ull;

uint64_t psci_status(int status)
{
    if (status == 0)
        return kPsciSuccess;
    return static_cast<uint64_t>(static_cast<int64_t>(status));
}

/* Function IDs are 0x8400_00xx (SMC32) or 0xC400_00xx (SMC64); the low 16 bits carry the
 * function number in both forms.  Anything else is not PSCI and belongs to the host. */
bool psci_function_number(uint64_t function, uint32_t *number)
{
    const uint64_t id = function & 0xffff0000ull;
    if (id != 0x84000000ull && id != 0xc4000000ull)
        return false;
    *number = static_cast<uint32_t>(function & 0xffffu);
    return true;
}

/* Apple hypervisor HVC immediates (include/hw/arm/apple_virt_hvc.h). */
enum : uint32_t {
    kAppleHvcSysreg = 1u << 15,
    kAppleHvcGxfMask = 0xffe0u,
    kAppleHvcGenter = 0x1420u,
    kAppleHvcGexit = 0x1400u,
    kAppleHvcResume = 0x1300u,
    kAppleHvcTlbiAsid = 0x1320u,
    kAppleHvcLowerEntry = 0x1340u,
    kAppleHvcEret = 0x1341u,
    kAppleHvcIrqEntry = 0x1342u,
    kAppleHvcIrqLower = 0x1343u,
};


} // namespace

/* M1.22: the guest programs the guarded world with Apple impdef MSRs (S3_6_C15_*), not with
 * the HVC vreg ABI.  Observed iBoot2 sequence: C1_0=1, MRS C1_6, C1_5=SPRR table, C3_1 mask,
 * C1_0=0xfb, C1_2=1, C8_2=abort pointer, C8_1=entry pointer, then GENTER. */
static int gxf_msr_vreg(uint32_t reg, bool *read_only)
{
    *read_only = false;
    switch (reg) {
    case 0xf788: /* S3_6_C15_C1_0: SPRR_CONFIG_EL1 (guarded-world config, not GXF status) */
        return kVregSprrConfigEl1;
    case 0xf78a: /* S3_6_C15_C1_2: GXF config */
        return kVregGxfConfig;
    case 0xf78d: /* S3_6_C15_C1_5: SPRR EL0 table */
        return kVregSprrConfig;
    case 0xf78e: /* S3_6_C15_C1_6: SPRR status -- the guest polls it against the reset value */
        return kVregSprrStatus;
    case 0xf798: /* S3_6_C15_C3_0 */
    case 0xf799: /* S3_6_C15_C3_1: SPRR mask */
        return kVregSprrMask;
    case 0xf7c0: /* S3_6_C15_C8_0: read-only GXF status mirror */
        *read_only = true;
        return kVregGxfStatus;
    case 0xf7c1: /* S3_6_C15_C8_1: GXF_ENTER_EL1 */
        return kVregGxfEnter;
    case 0xf7c2: /* S3_6_C15_C8_2: GXF_ABORT_EL1 */
        return kVregGxfAbort;
    default:
        break;
    }
    /* S3_6_C15_C10_0..C10_7 (Apple encodes them as 0xf7d0..0xf7d7 in the guarded world):
     * SP/TPIDR/VBAR/SPSR/ASPSR/ESR/ELR/FAR.  The older 0xf500..0xf507 encoding is kept as an
     * alias because early probes used it. */
    if (reg >= 0xf7d0u && reg <= 0xf7d7u) {
        static const unsigned kVregs[8] = {kVregSpGl11, kVregTpidrGl11, kVregVbarGl11,
                                           kVregSpsrGl11, kVregAspsrGl11, kVregEsrGl11,
                                           kVregElrGl11, kVregFarGl11};
        return static_cast<int>(kVregs[reg - 0xf7d0u]);
    }
    if (reg >= 0xf500u && reg <= 0xf507u) {
        static const unsigned kVregs[8] = {kVregSpGl11, kVregTpidrGl11, kVregVbarGl11,
                                           kVregSpsrGl11, kVregAspsrGl11, kVregEsrGl11,
                                           kVregElrGl11, kVregFarGl11};
        return static_cast<int>(kVregs[reg - 0xf500u]);
    }
    return -1;
}

void P2Engine::Impl::report_hypercall(uint32_t imm, const char *what)
{
    const unsigned slot = imm & 511u;
    if (hypercall_seen[slot] != 0)
        return;
    hypercall_seen[slot] = 1;
    std::fprintf(stderr, "xlt: unimplemented hypercall imm=0x%04x (%s) at pc=0x%llx\n", imm, what,
                 static_cast<unsigned long long>(regs->pc));
}

bool P2Engine::Impl::psci_call(uint64_t function)
{
    uint32_t number = 0;
    if (!psci_function_number(function, &number))
        return false;

    uint64_t result = kPsciNotSupported;
    switch (number) {
    case 0x00: /* PSCI_VERSION */
        result = kPsciVersionValue;
        break;
    case 0x01: /* CPU_SUSPEND: no retention states exist; standby behaves as a WFI yield. */
        result = kPsciSuccess;
        break;
    case 0x02: /* CPU_OFF */
        off_requested = true;
        regs->halted = 1;
        return true;
    case 0x03: { /* CPU_ON(target_cpu, entry_point_address, context_id) */
        const unsigned target = static_cast<unsigned>(regs->x[1] & 0xffffffu);
        const uint64_t entry = regs->x[2];
        const uint64_t context = regs->x[3];
        if ((regs->x[1] & ~0xffffffull) != 0 || entry == 0) {
            result = kPsciInvalidParams;
            break;
        }
        if (target == cpu_index) {
            result = kPsciAlreadyOn;
            break;
        }
        /* A host provider owns the real topology (one engine per vCPU under QEMU accel, where
         * our own cpu_count is 1), so it is asked without the local presence check. */
        int status = -1;
        if (host != nullptr && host->psci_cpu_on != nullptr) {
            status = host->psci_cpu_on(host->opaque, target, entry, context);
        } else {
            if (target >= cpu_count) {
                result = kPsciNotPresent;
                break;
            }
            if (g_psci_cpu_on != nullptr)
                status = g_psci_cpu_on(target, entry, context, g_psci_opaque);
        }
        result = psci_status(status);
        break;
    }
    case 0x04: { /* AFFINITY_INFO(target_affinity, lowest_affinity_level) */
        const unsigned level = static_cast<unsigned>(regs->x[2]);
        const unsigned target = static_cast<unsigned>(regs->x[1] & 0xffffffu);
        if (level != 0) {
            result = kPsciInvalidParams;
            break;
        }
        if (target == cpu_index) {
            result = 0; /* ON */
            break;
        }
        int state = 1; /* OFF */
        if (host != nullptr && host->psci_affinity_info != nullptr)
            state = host->psci_affinity_info(host->opaque, target);
        else if (g_psci_affinity != nullptr)
            state = g_psci_affinity(target, g_psci_opaque);
        result = state == 0 ? 0ull : state == 2 ? 2ull : 1ull;
        break;
    }
    case 0x08: /* SYSTEM_OFF */
    case 0x09: /* SYSTEM_RESET */
        /* Halting the vCPU is not a power transition: the host owns the machine and has to
         * request the shutdown from inside the callback (M1.5b: a halt-only answer used to
         * leave QEMU waiting for a shutdown that never came). */
        if (host != nullptr && host->psci_shutdown != nullptr)
            host->psci_shutdown(host->opaque, number == 0x09 ? 1 : 0);
        regs->halted = 1;
        regs->exit_code = 0;
        result = kPsciSuccess;
        break;
    case 0x0a: { /* PSCI_FEATURES(function_id) */
        uint32_t queried = 0;
        const bool known = psci_function_number(regs->x[1], &queried) && queried <= 0x0bull;
        result = known ? kPsciSuccess : kPsciNotSupported;
        break;
    }
    default: /* MIGRATE*, SUSPEND_MODE, NODE_HW_STATE, STAT_*: not modelled. */
        break;
    }
    regs->x[0] = result;
    return true;
}

bool P2Engine::Impl::apple_hvc(uint32_t imm)
{
    if ((imm & kAppleHvcSysreg) != 0) {
        /* SPRR/GXF system register: [14:6] vreg, [5] 1 = MRS / 0 = MSR, [4:0] Xt. */
        const unsigned vreg = (imm >> 6) & 0x1ffu;
        const bool is_read = ((imm >> 5) & 1u) != 0;
        const unsigned rt = imm & 0x1fu;
        if (vreg >= kVregLimit) {
            report_hypercall(imm, "SPRR/GXF system register");
            return true;
        }
        if (is_read) {
            if (rt != 31)
                regs->x[rt] = gxf_regs[vreg];
        } else {
            const uint64_t oldv = gxf_regs[vreg];
            const uint64_t newv = rt == 31 ? 0 : regs->x[rt];
            gxf_regs[vreg] = newv;
            if (oldv != newv && (vreg == kVregSprrConfig || vreg == kVregSprrStatus ||
                                 (vreg == kVregSprrConfigEl1 && ((oldv ^ newv) & 1ULL) != 0))) {
                invalidate_tlb_perms(static_cast<int>(vreg));
            }
        }
        return true;
    }

    /* The control immediates are exact: under the GXF mask (0xffe0) 0x1341/0x1342/0x1343
     * all collapse onto 0x1340, so they must be matched before the masked families. */
    switch (imm) {
    case kAppleHvcResume:
        report_hypercall(imm, "RESUME (no parked vCPU context)");
        return false;
    case kAppleHvcEret:
        return gxf_eret(kAppleHvcEret, false);
    case kAppleHvcLowerEntry:
        return gxf_eret(kAppleHvcLowerEntry, true);
    case kAppleHvcIrqEntry:
    case kAppleHvcIrqLower:
        /* QEMU's fast path answers a lower-EL IRQ entry with "already taken": the `hvc`
         * is the vector's first instruction, so the guest simply continues after it.  The
         * engine has no pacemaker that could deliver the interrupt from here, and making
         * this an exception entry would re-enter a vector the guest is already running. */
        return true;
    default:
        break;
    }
    if ((imm & kAppleHvcGxfMask) == kAppleHvcGenter) {
        gxf_enter(imm & 0x1fu);
        return true;
    }
    if ((imm & kAppleHvcGxfMask) == kAppleHvcGexit) {
        gxf_exit();
        return true;
    }
    if ((imm & kAppleHvcGxfMask) == kAppleHvcTlbiAsid) {
        /* TLBI ASIDE1: the engine has one TLB per vCPU, so an ASID-wide flush is the
         * conservative correct answer (and always at least as strong as the request). */
        P2DBG(inv_hvc_asid);
        invalidate_tlb();
        return true;
    }
    return false;
}

void P2Engine::Impl::gxf_enter(unsigned syndrome)
{
    const uint32_t genter_imm = kAppleHvcGenter | syndrome;
    if (guarded) {
        report_hypercall(genter_imm, "GENTER while guarded");
        return;
    }
    if (((pstate >> 2) & 3u) != 1u) {
        report_hypercall(genter_imm, "GENTER from EL0");
        return;
    }

    /* Keep the unguarded EL1 world in gxf_saved; the guarded world's copies are whatever the
     * guest programmed into the SPRR/GXF bank through the MRS/MSR hypercalls. */
    gxf_saved.sctlr = sctlr;
    gxf_saved.tcr = tcr;
    gxf_saved.ttbr0 = ttbr0;
    gxf_saved.ttbr1 = ttbr1;
    gxf_saved.vbar = vbar;
    gxf_saved.sp_el1 = sp_el1;
    gxf_saved.tpidr_el1 = tpidr_el1;
    gxf_saved.pstate = pstate;
    gxf_saved.in_exception = in_exception;
    in_exception = false;
    nested_exceptions = 0;
    gxf_regs[kVregElrGl11] = regs->pc; /* GEXIT returns to the instruction after GENTER */
    gxf_regs[kVregSpsrGl11] = pack_spsr(); /* full CPSR: GEXIT restores NZCV from it */
    gxf_regs[kVregEsrGl11] = syndrome;
    gxf_regs[kVregGxfStatus] |= 1ull;

    sctlr = gxf_regs[kVregSctlrEl1];
    tcr = gxf_regs[kVregTcrEl1];
    ttbr0 = gxf_regs[kVregTtbr0El1];
    ttbr1 = gxf_regs[kVregTtbr1El1];
    vbar = gxf_regs[kVregVbarGl11];
    /* SP_EL1 keeps the unguarded bank (already saved in gxf_saved.sp_el1); the guarded world
     * runs on SP_GL1 via load_active_sp().  QEMU swaps the live bank, but this engine keeps
     * the two banks in separate fields, so writing sp_el1 here would lose the unguarded stack
     * for any later in-band GEXIT/ERET. */
    tpidr_el1 = gxf_regs[kVregTpidrGl11];
    /* PSTATE: EL1h with DAIF masked, PAN inherited/set per the old world's
     * SCTLR_EL1.SPAN and SSBS per its SCTLR_EL1.DSSBS (gxf_genter_fast() in
     * apple-virt.c); the guarded world starts with NZCV cleared. */
    enter_exception_pstate(0x3c5u, gxf_saved.sctlr);
    guarded = true;
    pc_override = true;
    generation++;
    sync_sprr_slot(false);
    regs->pc = gxf_regs[kVregGxfEnter];
    if (gxf_regs[kVregGxfEnter] == 0)
        report_hypercall(genter_imm, "GENTER with GXF_ENTER_EL1==0");
}

/* M1.22: in-band GENTER/GEXIT, TCG semantics (target/arm/helper.c gxf_genter/gxf_gexit).
 * The guarded world shares SCTLR/TCR/TTBR/VBAR with EL1 -- SPRR only restricts the lower
 * EL -- so unlike the apple-virt HVC path nothing is swapped here. */
bool P2Engine::Impl::gxf_genter_inband(uint32_t tag)
{
    /* The guarded world boots with the SPRR reset table of the machine model
     * (vresearch101.c: sprr_cfg.el1_perm_reset).  The guest polls S3_6_C15_C1_6 until it
     * reads exactly this value, so a zero-initialised status word spins forever. */
    if (guarded || ((pstate >> 2) & 3u) != 1u)
        return false; /* UNDEF: GENTER is only valid at EL1 in the unguarded world */
    /* The guarded world keeps its own stack bank (SP_GL1); the unguarded SP_EL1 must be
     * preserved across the switch (TCG aarch64_save_sp before aarch64_restore_sp). */
    save_active_sp();
    gxf_inband_saved_in_exception = in_exception;
    in_exception = false;
    nested_exceptions = 0;
    gxf_regs[9 /* kVregAspsrGl11 */] &= ~1ull;        /* the guarded world starts unguarded-on-exit */
    gxf_regs[kVregElrGl11] = regs->pc + 4;
    gxf_regs[kVregSpsrGl11] = pack_spsr();    /* keeps NZCV for the matching GEXIT */
    gxf_regs[kVregEsrGl11] = 0xfe010000ull | tag;
    gxf_regs[kVregGxfStatus] |= 1ull;
    /* EL1h, DAIF masked; PAN/SSBS/NZCV as for any exception (genter) entry.
     * In-band GENTER does not swap SCTLR/TCR/TTBR and tlb_lookup() evaluates SPRR
     * permissions dynamically from live `guarded`, so P2 TLB stays valid. */
    enter_exception_pstate(0x3c5u, sctlr);
    guarded = true;
    sync_sprr_slot(false);
    load_active_sp();                   /* GL1 runs on SP_GL1 (zero until the guest sets it) */
    regs->pc = gxf_regs[kVregGxfEnter]; /* TCG does not check for zero: PC becomes 0 */
    return true;
}

bool P2Engine::Impl::gxf_gexit_inband()
{
    if (!guarded)
        return false; /* UNDEF: GEXIT is only valid in the guarded world */
    save_active_sp();                    /* keep the GL1 stack bank before leaving it */
    gxf_regs[kVregGxfStatus] =
        (gxf_regs[kVregGxfStatus] & ~1ull) | (gxf_regs[9 /* kVregAspsrGl11 */] & 1ull);
    const uint32_t saved = static_cast<uint32_t>(gxf_regs[kVregSpsrGl11]);
    pstate = saved & kPstateMask;
    regs->nzcv = saved & 0xf0000000u;
    regs->pc = gxf_regs[kVregElrGl11];
    guarded = (gxf_regs[kVregGxfStatus] & 1ull) != 0;
    sync_sprr_slot(false);
    in_exception = gxf_inband_saved_in_exception;
    nested_exceptions = 0;
    load_active_sp();                    /* back on SP_EL1/SP_EL0 */
    return true;
}

void P2Engine::Impl::gxf_exit()
{
    if (!guarded) {
        report_hypercall(kAppleHvcGexit, "GEXIT while unguarded");
        return;
    }
    guarded = false;
    pc_override = true;
    gxf_regs[kVregGxfStatus] &= ~1ull;
    sync_sprr_slot(false);
    sctlr = gxf_saved.sctlr;
    tcr = gxf_saved.tcr;
    ttbr0 = gxf_saved.ttbr0;
    ttbr1 = gxf_saved.ttbr1;
    vbar = gxf_saved.vbar;
    sp_el1 = gxf_saved.sp_el1;
    tpidr_el1 = gxf_saved.tpidr_el1;
    /* QEMU aarch64_gxf_exit(): return with SPSR_GL1 -- the value GENTER saved
     * (and the guest can rewrite through GXF writes) -- not the entry snapshot. */
    {
        const uint32_t saved = static_cast<uint32_t>(gxf_regs[kVregSpsrGl11]);
        pstate = saved & kPstateMask;
        regs->nzcv = saved & 0xf0000000u;
    }
    in_exception = gxf_saved.in_exception;
    nested_exceptions = 0;
    generation++;
    regs->pc = gxf_regs[kVregElrGl11] + 4;
}

bool P2Engine::Impl::gxf_eret(uint32_t imm, bool require_el0)
{
    if (!guarded) {
        report_hypercall(imm, "ERET while unguarded");
        return false;
    }
    const uint64_t target_pc = gxf_regs[kVregElrGl11];
    const uint32_t target_spsr = static_cast<uint32_t>(gxf_regs[kVregSpsrGl11]);
    const uint32_t target_el = (target_spsr >> 2) & 3u;
    if (target_el > 1u) {
        report_hypercall(imm, "ERET to EL2/EL3");
        return false;
    }
    if (require_el0 && target_el != 0u) {
        report_hypercall(imm, "LOWER_ENTRY with a non-EL0 SPSR");
        return false;
    }
    if (target_pc == 0) {
        report_hypercall(imm, "ERET with ELR_GL11==0");
        return false;
    }

    /* Leave the guarded world, then take the return.  The exception return restores the
     * unguarded translation state -- that is the world the target EL runs in. */
    guarded = false;
    gxf_regs[kVregGxfStatus] &= ~1ull;
    sctlr = gxf_saved.sctlr;
    tcr = gxf_saved.tcr;
    ttbr0 = gxf_saved.ttbr0;
    ttbr1 = gxf_saved.ttbr1;
    vbar = gxf_saved.vbar;
    sp_el1 = gxf_saved.sp_el1;
    tpidr_el1 = gxf_saved.tpidr_el1;
    pstate = target_spsr & kPstateMask;
    regs->nzcv = target_spsr & 0xf0000000u; /* ERET restores NZCV from SPSR_GL1 */
    elr_src_why = "gxf-exit";
    elr_src_pc = target_pc;
    elr_src_val = target_pc;
    elr = target_pc;
    pc_override = true;
    generation++;
    bump_tlb_epoch();
    regs->pc = target_pc;
    /* This HVC is the guarded world's exception return (QEMU virt_eret_fast): the
     * handler is done, so the nested-exception bookkeeping must clear exactly like
     * an architectural ERET.  Leaving it set flagged every later un-guarded fault
     * as "nested" and let the counter park the vCPU after a normal fault burst. */
    in_exception = false;
    nested_exceptions = 0;
    return true;
}


bool P2Engine::psci_call(uint64_t function)
{
    return impl_->psci_call(function);
}

bool P2Engine::apple_hvc(uint32_t imm)
{
    return impl_->apple_hvc(imm);
}

bool P2Engine::guarded() const
{
    return impl_->guarded;
}
int P2Engine::handle_hypercall(CpuRegs *regs, uint32_t imm, uint64_t pc, bool is_smc)
{
    if (regs == nullptr) {
        return 0;
    }
    /* The JIT hands us the block's register file; make it the one the helpers see. */
    impl_->regs = regs;
    regs->pc = pc;
    /* Apple GXF/GENTER travels on HVC immediates and belongs to the engine even when a host
     * conduit exists: a host cannot model the guarded world. */
    if (!is_smc && imm != 0 && impl_->apple_hvc(imm)) {
        /* GENTER/GEXIT already stored the resume PC and raised pc_override. */
        if (!impl_->pc_override) {
            regs->pc = pc + 4;
        }
        impl_->pc_override = false;
        return 1;
    }
    /* A host conduit owns the architectural conduit (QEMU's accelerator answers PSCI SMC #0
     * with its real vCPU topology); the engine decodes PSCI itself only when there is none. */
    if (impl_->host != nullptr && impl_->host->hvc != nullptr) {
        /* The conduit answers PSCI; an Apple impdef HVC #0 gets its NOT_SUPPORTED and
         * resumes after the instruction.  Raising the architectural UNDEF here (37f9ae7)
         * made iBoot2 take its vector and stop at 2288 bytes, while the resume path
         * carried it past the 'iBoot Stage 2 version:' milestone -- the guest's HVC probe
         * is itself a symptom of an earlier divergence (the accel answers PL2-only MRS
         * instead of trapping), so keep the guest alive until that is fixed. */
        impl_->host->hvc(impl_->host->opaque, regs, imm);
        if (regs->pc == pc) {
            regs->pc = pc + 4;
        }
        return 1;
    }
    /* PSCI 0.2/1.0 conduit: SMC #0 or HVC #0 with x0 = function id. */
    if (imm == 0 && impl_->psci_call(regs->x[0])) {
        regs->pc = pc + 4;
        return 1;
    }
    /* Nothing can consume it: report the operation instead of pretending it did nothing. */
    impl_->report_hypercall(imm, is_smc ? "SMC" : "HVC");
    return -1;
}

uint64_t P2Engine::wfi_resume_pc() const
{
    return impl_->wfi_pc;
}

bool P2Engine::take_wfi_yield()
{
    const bool stalled = impl_->wfi_stalled;
    impl_->wfi_stalled = false;
    return stalled;
}

bool P2Engine::take_wfe_yield()
{
    const bool stalled = impl_->wfe_stalled;
    impl_->wfe_stalled = false;
    return stalled;
}

void P2Engine::inject_sgi(unsigned intid)
{
    if (intid < 16)
        impl_->gicr_ispendr0 |= 1u << intid;
}

/* PSCI CPU_ON reset state: EL1h with DAIF masked, MMU off, no pending timers or GIC state. */
void P2Engine::reset_for_cpu_on()
{
    Impl &s = *impl_;
    /* SCTLR_EL1 reset value for the apple-gxf (vresearch101) CPU model: TCG's
     * aarch64_a57_initfn() sets reset_sctlr = 0x00c50838 (MMU/caches off, RES1 bits).
     * A guest that reads SCTLR before programming it (the accel UNDEF smoke does) must
     * see the same value it would under TCG. */
    s.sctlr = 0x00c50838ULL;
    s.ttbr0 = 0;
    s.ttbr1 = 0;
    s.tcr = 0;
    s.mair = 0;
    /* TCG's cpu_reset() leaves VBAR_EL1 at 0.  Do not seed it from the boot engine:
     * a secondary CPU that takes an exception before programming its own VBAR must not
     * enter CPU0's kernel vectors (that caused the AP's early data-abort handler to run
     * with the wrong TTBR/TCR and the 4f permission-fault retry chain on vresearch101). */
    s.vbar = 0;
    s.esr = 0;
    s.far = 0;
    s.elr = 0;
    s.spsr = 0;
    s.sp_el0 = 0;
    s.sp_el1 = 0;
    s.guarded = false;
    s.guarded_el0 = false;
    s.sprr_slots_el0_count = 0;
    s.sprr_slots_el1_count = 0;
    s.sprr_slot_el0 = 0;
    s.sprr_slot_el1 = 0;
    s.tpidr_el0 = 0;
    s.tpidrro_el0 = 0;
    s.tpidr_el1 = 0;
    s.mdscr = 0;
    /* PSCI CPU_ON on an ARM_FEATURE_GXF CPU (QEMU arm-powerctl.c) sets
     * CPACR_EL1.FPEN = 0b11 after cpu_reset(): Apple's AP entry runs SPTM's GENTER
     * path with FP/SIMD before it ever writes CPACR_EL1. */
    s.cpacr_el1 = 0x300000ULL;
    s.contextidr_el1 = 0;
    s.fpcr = 0;
    if (s.soft_tlb != nullptr)
        s.soft_tlb->cached_fpcr = 0;
    s.fpsr = 0;
    s.par_el1 = 0;
    s.pstate = 0x3c5u;
    s.has_exception = false;
    s.in_exception = false;
    s.wait_yield = false;
    s.wfi_stalled = false;
    s.wfe_stalled = false;
    s.excl.clear();
    s.event_flag = false;
    s.timer_active = false;
    s.cntp_ctl = 0;
    s.cntv_ctl = 0;
    s.cntp_cval = 0;
    s.cntv_cval = 0;
    s.hw_timer_cache_valid = false;
    s.icc_rpr = 0xff;
    s.icc_igrpen1 = 0;
    s.gicr_igroupr0 = 0;
    s.gicr_ienabler0 = 0;
    s.gicr_ispendr0 = 0;
    s.gicr_iactiver0 = 0;
    std::memset(s.gic_line, 0, sizeof(s.gic_line));
    std::memset(s.gic_line_armed, 0, sizeof(s.gic_line_armed));
    std::memset(s.active, 0, sizeof(s.active));
    std::memset(s.active_priority, 0, sizeof(s.active_priority));
    s.off_requested = false;
    s.bump_chain_epoch();
    P2DBG(inv_reset);
    s.invalidate_tlb();
    s.pending_invalid_pages.clear();
    s.pending_chain_inval_ranges.clear();
    s.exit_reason = JitExitReason::kNormal;
    s.pending_ec = 0;
    s.pending_iss = 0;
    s.pending_elr = 0;
    s.pending_far = 0;
    s.pending_set_far = false;

    /* Seed the distributor-side state from the boot CPU.  Each vCPU keeps its own copy (the
     * model is register-granular), but the distributor is programmed once by cpu0; without
     * this a secondary core starts with GICD_CTLR reset (Group 1 disabled) and never takes
     * an interrupt. */
    P2Engine *boot_engine = g_boot_engine.load(std::memory_order_acquire);
    if (boot_engine != nullptr && boot_engine != this) {
        const Impl &boot = *boot_engine->impl_;
        s.gicd_ctlr = boot.gicd_ctlr;
        s.gic_active = boot.gic_active;
        std::memcpy(s.gicd_igroupr, boot.gicd_igroupr, sizeof(s.gicd_igroupr));
        std::memcpy(s.gicd_ienabler, boot.gicd_ienabler, sizeof(s.gicd_ienabler));
        std::memcpy(s.gicd_ispendr, boot.gicd_ispendr, sizeof(s.gicd_ispendr));
        std::memcpy(s.gicd_iactiver, boot.gicd_iactiver, sizeof(s.gicd_iactiver));
        std::memcpy(s.gicd_icfgr, boot.gicd_icfgr, sizeof(s.gicd_icfgr));
        std::memcpy(s.gicd_irouter, boot.gicd_irouter, sizeof(s.gicd_irouter));
        std::memcpy(s.gic_priority, boot.gic_priority, sizeof(s.gic_priority));
    }
}

uint32_t P2Engine::pstate() const
{
    return impl_->pstate;
}

uint32_t P2Engine::hwmmu_dbg_ext() const
{
    uint32_t v = 0;
    if (impl_->ext_irq_line.load(std::memory_order_relaxed)) v |= 1u;
    if (impl_->ext_fiq_line.load(std::memory_order_relaxed)) v |= 2u;
    if (impl_->external_gic()) v |= 4u;
    if (!impl_->external_gic()) {
        uint32_t irq = 0;
        if (impl_->gic_irq_pending(&irq)) v |= 8u;
    }
    return v;
}

uint64_t P2Engine::hwmmu_dbg_irq_seq() const
{
    return impl_->irq_seq;
}

bool P2Engine::mmu_on() const
{
    return (impl_->sctlr & 1) != 0;
}

bool P2Engine::mmu_read(uint64_t address, unsigned size, uint64_t pc, uint64_t *value)
{
    impl_->cur_pc = pc;
    return impl_->read_data(address, size, value);
}

bool P2Engine::mmu_write(uint64_t address, unsigned size, uint64_t pc, uint64_t value)
{
    impl_->cur_pc = pc;
    return impl_->write_data(address, size, value);
}

/* M1.32cg (t171): guest LSE atomics on the JIT path.  The interpreter calls the Impl methods
 * directly; a JIT block binds the engine through g_engine and passes its guest PC so faults
 * and store traces name the faulting instruction, exactly like mmu_slow_read/write. */
bool P2Engine::lse_atomic_rmw(uint64_t address, unsigned size, unsigned op, unsigned order,
                              uint64_t src, uint64_t pc, uint64_t *old_out)
{
    impl_->cur_pc = pc;
    const bool prev = impl_->lse_jit_caller;
    impl_->lse_jit_caller = true;
    const bool ok = impl_->lse_atomic_rmw(address, size, op, order, src, old_out);
    impl_->lse_jit_caller = prev;
    return ok;
}

bool P2Engine::lse_atomic_cas(uint64_t address, unsigned size, unsigned order, uint64_t cmp,
                              uint64_t newv, uint64_t pc, uint64_t *old_out, uint32_t *wrote_out)
{
    impl_->cur_pc = pc;
    const bool prev = impl_->lse_jit_caller;
    impl_->lse_jit_caller = true;
    const bool ok = impl_->lse_atomic_cas(address, size, order, cmp, newv, old_out, wrote_out);
    impl_->lse_jit_caller = prev;
    return ok;
}

bool P2Engine::lse_atomic_casp(uint64_t address, unsigned size, unsigned order, uint64_t cmp_lo,
                               uint64_t cmp_hi, uint64_t new_lo, uint64_t new_hi, uint64_t pc,
                               uint64_t *old_lo_out, uint64_t *old_hi_out, uint32_t *wrote_out)
{
    impl_->cur_pc = pc;
    const bool prev = impl_->lse_jit_caller;
    impl_->lse_jit_caller = true;
    const bool ok = impl_->lse_atomic_casp(address, size, order, cmp_lo, cmp_hi, new_lo, new_hi,
                                           old_lo_out, old_hi_out, wrote_out);
    impl_->lse_jit_caller = prev;
    return ok;
}

bool P2Engine::mmu_fetch(uint64_t pc, uint32_t *word)
{
    impl_->cur_pc = pc;
    uint64_t pa = 0;
    uint32_t fsc = 0;
    if (!impl_->translate(pc, false, true, &pa, &fsc))
        return false;
    uint8_t bytes[4] = {};
    if (impl_->read_phys(pa, 4, bytes) != 4)
        return false;
    *word = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
            (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
    return true;
}

uint64_t P2Engine::epoch() const
{
    return impl_->epoch.load(std::memory_order_acquire);
}

uint64_t P2Engine::chain_epoch() const
{
    return impl_->chain_ep.load(std::memory_order_acquire);
}

uint64_t P2Engine::chain_space_token(uint64_t va, uint8_t mode) const
{
    return impl_->chain_space_token(va, mode);
}

void P2Engine::chain_space_debug(uint64_t va, uint64_t *base, uint64_t *asid, uint32_t *gen,
                                 uint16_t *asid_gen, uint64_t *bumps) const
{
    const bool high = ((va >> 55) & 1ULL) != 0;
    const uint64_t a = impl_->asid_for_va(va) & 0xffffULL;
    *base = (high ? impl_->ttbr1 : impl_->ttbr0) & 0x0000ffffffffffffULL;
    *asid = a;
    *gen = high ? impl_->space_high_gen : impl_->space_low_gen;
    *asid_gen = impl_->asid_space_gen[a];
    *bumps = impl_->dbg_asid_bumps;
}

bool P2Engine::jit_mmu_enabled() const
{
    return impl_->jit_mmu;
}

uint8_t P2Engine::mmu_mode() const
{
    return impl_->mmu_mode();
}

uint64_t P2Engine::code_epoch() const
{
    return impl_->code_epoch;
}

uint64_t P2Engine::ic_verify_gen() const
{
    return impl_->ic_verify_gen;
}

void P2Engine::bump_code_epoch()
{
    impl_->code_epoch++;
    impl_->clear_compiled_pages();
}

void P2Engine::register_compiled_page(uint64_t va_page, uint64_t pa_page)
{
    impl_->register_compiled_page(va_page, pa_page);
}

bool P2Engine::ic_ivau(uint64_t va)
{
    return impl_->ic_ivau_broadcast(va);
}

bool P2Engine::ic_ivau_at(uint64_t va, uint64_t pa_page)
{
    return impl_->ic_ivau_at(va, pa_page);
}

bool P2Engine::ic_iallu()
{
    return impl_->ic_iallu();
}

void P2Engine::ic_iallu_broadcast()
{
    impl_->ic_iallu_broadcast();
}

bool P2Engine::take_remote_bcast_pending()
{
    return impl_->remote_bcast_pending.exchange(false, std::memory_order_acq_rel);
}

bool P2Engine::has_pending_invalid_pages() const
{
    return !impl_->pending_invalid_pages.empty();
}

void P2Engine::take_pending_invalid_pages(std::vector<std::pair<uint64_t, uint64_t>> *out)
{
    out->swap(impl_->pending_invalid_pages);
    impl_->pending_invalid_pages.clear();
}

bool P2Engine::has_pending_chain_inval_ranges() const
{
    return !impl_->pending_chain_inval_ranges.empty();
}

void P2Engine::take_pending_chain_inval_ranges(
    std::vector<std::pair<uint64_t, uint64_t>> *out)
{
    out->swap(impl_->pending_chain_inval_ranges);
    impl_->pending_chain_inval_ranges.clear();
}

void P2Engine::invalidate_chain_va_range(uint64_t base, uint64_t end)
{
    impl_->invalidate_chain_va_range(base, end);
}

void P2Engine::note_host_chain_va(uint64_t va)
{
    Impl &im = *impl_;
    im.host_chain_bloom_active = true;
    const uint64_t b = (va >> 12) & 8191ULL;
    im.host_chain_page_bloom[b >> 6] |= 1ULL << (b & 63ULL);
}

void P2Engine::tlbi()
{
    P2DBG(inv_tlbi_api);
    impl_->invalidate_tlb();
}

uint64_t P2Engine::tlb_flushes() const
{
    return impl_->soft_tlb != nullptr ? impl_->soft_tlb->tlb_flushes : 0;
}

uint64_t P2Engine::tlb_selective() const
{
    return impl_->soft_tlb != nullptr ? impl_->soft_tlb->tlb_selective : 0;
}

void P2Engine::tlbi_va(uint64_t va, uint64_t asid, bool all_asids)
{
    impl_->invalidate_tlb_va(va, asid, all_asids);
}

void P2Engine::tlbi_asid(uint64_t asid)
{
    impl_->invalidate_tlb_asid(asid);
}

void P2Engine::tlbi_range(uint64_t range_descriptor, uint64_t asid, bool all_asids)
{
    impl_->invalidate_tlb_range(range_descriptor, asid, all_asids);
}

void P2Engine::tlbi_op(uint32_t raw)
{
    impl_->tlbi_op(raw);
}

void P2Engine::tlbi_op_operand(uint32_t raw, uint64_t operand)
{
    const bool prev = impl_->suppress_hwmmu_shadow_cmd;
    impl_->suppress_hwmmu_shadow_cmd = true;
    impl_->tlbi_op_operand(raw, operand);
    impl_->suppress_hwmmu_shadow_cmd = prev;
}

void P2Engine::set_chain_state(JitChainState *chain_state)
{
    impl_->chain_state = chain_state;
}

void P2Engine::set_hwmmu_vcpu(hwmmu::KvmVcpu *vcpu)
{
    impl_->hwmmu_vcpu = vcpu;
}

hwmmu::KvmVcpu *P2Engine::hwmmu_vcpu() const
{
    return impl_->hwmmu_vcpu;
}

void P2Engine::sync_hwmmu_state() const
{
    if (impl_->hwmmu_vcpu == nullptr)
        return;
    KvmVcpuCtrl *c = impl_->hwmmu_vcpu->ctrl();
    c->sctlr_el1 = impl_->sctlr;
    c->ttbr0_el1 = impl_->ttbr0;
    c->ttbr1_el1 = impl_->ttbr1;
    c->tcr_el1 = impl_->tcr;
    c->mair_el1 = impl_->mair;
    c->sprr_config_el1 = impl_->gxf_regs[kVregSprrConfigEl1];
    c->sprr_uperm_el0 = impl_->sprr_perm_table(true);
    c->sprr_uperm_el1 = impl_->sprr_perm_table(false);
    c->pstate = impl_->pstate;
    {
        uint32_t pend = (impl_->ext_fiq_line ? 1u : 0u) | (impl_->ext_irq_line ? 2u : 0u);
        if (!impl_->external_gic()) {
            uint32_t irq = 0;
            if (impl_->gic_irq_pending(&irq))
                pend |= 2u;
        }
        c->hw_irq_pending = pend;
    }
    c->guarded_el1 = impl_->guarded ? 1u : 0u;
    c->guarded_el0 = impl_->guarded_el0 ? 1u : 0u;
    c->mmu_mode = impl_->mmu_mode();
    c->gl0_permissive = impl_->gl0_permissive_ ? 1u : 0u;
    c->tpidr_el0 = impl_->tpidr_el0;
    c->tpidrro_el0 = impl_->tpidrro_el0;
    c->tpidr_el1 = impl_->tpidr_el1;
    c->contextidr_el1 = impl_->contextidr_el1;
    c->pending_ic_count = 0;
    c->pending_ic_overflow = 0;
    c->pending_tlbi_count = 0;
    c->pending_tlbi_overflow = 0;
    c->elr_el1 = impl_->elr;
    c->spsr_el1 = impl_->spsr;
    c->esr_el1 = impl_->esr;
    c->far_el1 = impl_->far;
    c->par_el1 = impl_->par_el1;
    c->mpidr_el1 = 0x80000000ULL |
                   (impl_->mpidr_affinity_override
                        ? (impl_->mpidr_affinity & 0xffffffULL)
                        : (static_cast<uint64_t>(impl_->cpu_index) & 0xffu));
    c->vbar_el1 = impl_->vbar;
    c->cntfrq_el0 = impl_->timer_hz();
    c->ctr_el0 = impl_->host_id_regs_valid_ ? impl_->host_id_regs_[5] : 0x8444c004ULL;
    c->dczid_el0 = 4ULL;
    c->sp_el0 = impl_->uses_sp_elx() ? impl_->sp_el0 : (impl_->regs != nullptr ? impl_->regs->sp : 0ULL);
    c->gxf_status_el1 = impl_->gxf_regs[kVregGxfStatus];
    c->cached_fpsr = static_cast<uint32_t>(impl_->fpsr);
    c->dirty_sysreg_mask = 0u;
    c->hw_exc_state = 0u;
    c->hw_eret_seen = 0u;
    c->in_exception = impl_->in_exception ? 1u : 0u;
    c->gxf_saved_in_exception = impl_->gxf_inband_saved_in_exception ? 1u : 0u;
    c->event_flag = impl_->event_flag ? 1u : 0u;
    c->cached_fpcr = impl_->soft_tlb != nullptr ? impl_->soft_tlb->cached_fpcr : 0u;
    c->sp_el1 = impl_->sp_el1;
    for (unsigned i = 0; i < 32; i++) c->gxf_regs[i] = impl_->gxf_regs[i];
    c->cur_guarded = impl_->current_guarded() ? 1u : 0u;
    if (impl_->timer_delegated()) {
        if (!impl_->hw_timer_cache_valid) {
            uint64_t cv = 0;
            impl_->hw_timer_cache_ctl = impl_->delegate_timer_read(0xdf19u, &cv)
                                            ? (cv & 7u)
                                            : static_cast<uint64_t>(impl_->cntv_ctl);
            impl_->hw_timer_cache_cval = impl_->delegate_timer_read(0xdf1au, &cv)
                                             ? cv
                                             : impl_->cntv_cval;
            impl_->hw_timer_cache_valid = true;
        }
        c->cntv_ctl_el0 = impl_->hw_timer_cache_ctl;
        c->cntv_cval_el0 = impl_->hw_timer_cache_cval;
    } else {
        c->cntv_ctl_el0 = static_cast<uint64_t>(impl_->cntv_ctl & 7u);
        c->cntv_cval_el0 = impl_->cntv_cval;
    }
    {
        uint64_t isr = 0;
        if (impl_->external_gic()) {
            if (impl_->ext_irq_line.load(std::memory_order_relaxed)) isr |= 0x80ull;
            if (impl_->ext_fiq_line.load(std::memory_order_relaxed)) isr |= 0x40ull;
        } else {
            uint32_t irq = 0;
            if (impl_->gic_irq_pending(&irq)) isr |= 0x80ull;
        }
        c->isr_el1 = isr;
    }
    {
        struct HwMmuClockAnchor {
            uint64_t base_tsc;
            uint64_t base_ticks;
            uint64_t tsc_per_sec;
            uint64_t hz;
        };
        static const HwMmuClockAnchor anchor = [this]() -> HwMmuClockAnchor {
            HwMmuClockAnchor a{};
            struct timespec ta {}, tb {};
            clock_gettime(CLOCK_MONOTONIC, &ta);
            uint32_t l0 = 0, h0 = 0, l1 = 0, h1 = 0;
            __asm__ __volatile__("rdtsc" : "=a"(l0), "=d"(h0));
            uint64_t ns = 0;
            do {
                clock_gettime(CLOCK_MONOTONIC, &tb);
                ns = static_cast<uint64_t>(tb.tv_sec - ta.tv_sec) * 1000000000ull +
                     static_cast<uint64_t>(tb.tv_nsec - ta.tv_nsec);
            } while (ns < 100000000ull);
            __asm__ __volatile__("rdtsc" : "=a"(l1), "=d"(h1));
            const uint64_t dt = ((static_cast<uint64_t>(h1) << 32) | l1) -
                                ((static_cast<uint64_t>(h0) << 32) | l0);
            a.tsc_per_sec = dt * 1000000000ull / (ns != 0 ? ns : 1);
            a.hz = impl_->timer_hz();
            /* The monitor reads the guest TSC (host TSC + KVM TSC offset), so the
               shared anchor must be expressed in the guest TSC domain. */
            uint64_t g0 = 0, g1 = 0;
            impl_->hwmmu_vcpu->read_guest_tsc(&g0);
            uint64_t ctr = 0;
            if (!impl_->delegate_timer_read(0xdf02u, &ctr))
                ctr = impl_->virtual_ticks();
            impl_->hwmmu_vcpu->read_guest_tsc(&g1);
            if (g1 < g0) g1 = g0;
            a.base_ticks = ctr;
            a.base_tsc = g0 + (g1 - g0) / 2;
            return a;
        }();
        c->tsc_base = anchor.base_tsc;
        c->cntvct_base_ticks = anchor.base_ticks;
        c->cntvct_hz = anchor.hz;
        c->tsc_per_sec = anchor.tsc_per_sec;
        c->tsc_guest_offset = 0;
        c->tsc_cal_state = 0;
        if (impl_->hwmmu_excl_size != 0u && impl_->excl.valid() &&
            impl_->excl.reserved_addr() == impl_->hwmmu_excl_pa &&
            impl_->excl.reserved_size() == impl_->hwmmu_excl_size) {
            c->excl_addr = impl_->hwmmu_excl_va;
            c->excl_size = impl_->hwmmu_excl_size;
            c->excl_val = impl_->hwmmu_excl_val;
            c->excl_valid = 1u;
            impl_->excl.clear();
            impl_->hwmmu_excl_size = 0u;
        } else {
            c->excl_valid = 0;
            impl_->hwmmu_excl_size = 0u;
        }
        static int tsc_dbg = 0;
        if (tsc_dbg < 8 && std::getenv("XLT_HWMMU_STATS") != nullptr) {
            ++tsc_dbg;
            std::fprintf(stderr,
                         "[hwmmu-tsc] anchor base_tsc=%llu base_ticks=%llu hz=%llu tsc_per_sec=%llu virt=%llu\n",
                         (unsigned long long)c->tsc_base,
                         (unsigned long long)c->cntvct_base_ticks,
                         (unsigned long long)c->cntvct_hz,
                         (unsigned long long)c->tsc_per_sec,
                         (unsigned long long)impl_->virtual_ticks());
        }
    }
}

void P2Engine::set_hwmmu_pstate(uint32_t pstate)
{
    impl_->pstate = pstate;
}

void P2Engine::set_hwmmu_event_flag(bool v)
{
    impl_->event_flag = v;
}

void P2Engine::set_hwmmu_par_el1(uint64_t v)
{
    impl_->par_el1 = v;
}

void P2Engine::import_hwmmu_state(const void *ctrl_raw)
{
    const KvmVcpuCtrl *c = static_cast<const KvmVcpuCtrl *>(ctrl_raw);
    static const bool skip_fpsr = std::getenv("XLT_HWMMU_IMPORT_NO_FPSR") != nullptr;
    static const bool skip_misc = std::getenv("XLT_HWMMU_IMPORT_NO_MISC") != nullptr;
    static const bool skip_sp = std::getenv("XLT_HWMMU_IMPORT_NO_SP") != nullptr;
    static const bool skip_gxf = std::getenv("XLT_HWMMU_IMPORT_NO_GXF") != nullptr;
    static int dbg = 0;
    if (dbg < 8 && std::getenv("XLT_HWMMU_STATS") != nullptr) {
        ++dbg;
        std::fprintf(stderr, "[hwmmu-imp] dirty=0x%x pstate=0x%x fpsr=0x%x sp0=0x%llx sp1=0x%llx g0=%llx elr=0x%llx spsr=0x%llx\n",
            c->dirty_sysreg_mask, c->pstate, c->cached_fpsr,
            (unsigned long long)c->sp_el0, (unsigned long long)c->sp_el1,
            (unsigned long long)c->cur_guarded,
            (unsigned long long)c->elr_el1, (unsigned long long)c->spsr_el1);
    }
    impl_->pstate = c->pstate;
    impl_->guarded = c->guarded_el1 != 0u;
    impl_->guarded_el0 = c->guarded_el0 != 0u;
    if (c->hw_eret_seen != 0u)
        impl_->nested_exceptions = 0u;
    if (c->hw_exc_state != 0u) {
        /* Ring-3 SVC/ERET bypassed P2 take_exception()/eret(): mirror the
         * non-architectural host bookkeeping so a later host exception or ERET
         * does not see a stale in_exception flag (nested-exception parking). */
        impl_->excl.clear();
        impl_->hwmmu_excl_size = 0u;
        if (c->hw_exc_state == 1u) {
            impl_->in_exception = true;
            impl_->has_exception = true;
            impl_->sync_sprr_slot(false);
        } else if (c->hw_exc_state == 2u) {
            impl_->in_exception = false;
            impl_->nested_exceptions = 0;
            if (((c->pstate >> 2) & 3u) == 0u) impl_->sync_sprr_slot(true);
        } else if (c->hw_exc_state == 3u) {
            impl_->in_exception = false;
            impl_->has_exception = true;
            impl_->nested_exceptions = 0;
            impl_->sync_sprr_slot(false);
        } else {
            impl_->in_exception = false;
            impl_->nested_exceptions = 0;
            impl_->sync_sprr_slot(false);
        }
    }
    impl_->in_exception = c->in_exception != 0u;
    impl_->gxf_inband_saved_in_exception = c->gxf_saved_in_exception != 0u;
    if (!skip_sp) {
        impl_->sp_el0 = c->sp_el0;
        impl_->sp_el1 = c->sp_el1;
    }
    if (!skip_gxf) {
        for (unsigned i = 0; i < 32; i++) impl_->gxf_regs[i] = c->gxf_regs[i];
    }
    if (!skip_misc) {
        impl_->elr = c->elr_el1;
        impl_->spsr = c->spsr_el1 & P2Engine::Impl::kSpsrMask;
        impl_->esr = c->esr_el1;
        impl_->far = c->far_el1;
        impl_->vbar = c->vbar_el1;
        impl_->tpidr_el0 = c->tpidr_el0;
        impl_->tpidrro_el0 = c->tpidrro_el0;
        impl_->tpidr_el1 = c->tpidr_el1;
    }
    if (!skip_fpsr) impl_->fpsr = c->cached_fpsr;
}

void P2Engine::import_hwmmu_excl(uint64_t va, uint32_t size, uint64_t val)
{
    uint64_t pa = va;
    if ((impl_->sctlr & 1) != 0 && !impl_->mmu_excl_pa(va, &pa)) {
        impl_->excl.clear();
        impl_->hwmmu_excl_size = 0u;
        return;
    }
    impl_->excl.reserve_val(pa, size, val, 0);
    impl_->hwmmu_excl_va = va;
    impl_->hwmmu_excl_pa = pa;
    impl_->hwmmu_excl_val = val;
    impl_->hwmmu_excl_size = size;
}

void P2Engine::apply_hwmmu_timer_cval(uint64_t cval)
{
    if (impl_->delegate_timer_write(0xdf1au, cval)) return;
    impl_->cntv_cval = cval;
    impl_->timer_rearm(27);
}

void P2Engine::sync_hwmmu_active_sp()
{
    impl_->save_active_sp();
    impl_->sync_active_sp_slot();
}

void P2Engine::sync_remote_invalidations()
{
    impl_->sync_remote_invalidations();
}

void P2Engine::wait_remote_shadow_acks()
{
    impl_->wait_remote_shadow_acks();
}

void P2Engine::request_remote_tlbi()
{
    impl_->request_remote_tlbi();
}

void P2Engine::request_remote_tlbi_va(uint64_t va, uint64_t asid, bool all_asids,
                                      unsigned page_shift)
{
    impl_->request_remote_tlbi_va(va, asid, all_asids, page_shift);
}

void P2Engine::request_remote_tlbi_asid(uint64_t asid)
{
    impl_->request_remote_tlbi_asid(asid);
}

void P2Engine::request_remote_tlbi_range(uint64_t range_descriptor, uint64_t asid, bool all_asids)
{
    impl_->request_remote_tlbi_range(range_descriptor, asid, all_asids);
}

void P2Engine::request_remote_ic()
{
    impl_->request_remote_ic();
}

void P2Engine::request_remote_ic_va(uint64_t va_page, uint64_t pa_page)
{
    impl_->request_remote_ic_va(va_page, pa_page);
}

bool P2Engine::remote_bloom_test(uint64_t page) const
{
    return impl_->remote_bloom_test(page);
}

bool P2Engine::remote_pa_bloom_test(uint64_t page) const
{
    return impl_->remote_pa_bloom_test(page);
}

bool P2Engine::mmu_slow_read(uint64_t address, unsigned size, uint64_t pc, uint64_t *value)
{
    return impl_->mmu_slow_read(address, size, pc, value);
}

void P2Engine::shadow_check_vecld(CpuRegs *regs, uint64_t pc, uint64_t addr, uint64_t meta,
                                  uint64_t r12, uint64_t r13)
{
    impl_->shadow_check_vecld(regs, pc, addr, meta, r12, r13);
}

bool P2Engine::mmu_slow_write(uint64_t address, unsigned size, uint64_t pc, uint64_t value)
{
    return impl_->mmu_slow_write(address, size, pc, value);
}

bool P2Engine::mmu_translate_fetch(uint64_t pc, uint64_t *pa, uint32_t *fsc)
{
    return impl_->translate(pc, false, true, pa, fsc);
}

bool P2Engine::ram_read(uint64_t addr, unsigned size, uint64_t *value) const
{
    return impl_->ram_read(addr, size, value);
}

bool P2Engine::ram_write(uint64_t addr, unsigned size, uint64_t value)
{
    return impl_->ram_write(addr, size, value);
}

bool P2Engine::ram_window_ptr(uint64_t addr, unsigned size, const uint8_t **host_out) const
{
    return impl_->ram_window_ptr(addr, size, host_out);
}

bool P2Engine::read_phys_u32(uint64_t pa, uint32_t *word) const
{
    uint8_t bytes[4] = {};
    if (impl_->read_phys(pa, 4, bytes) != 4)
        return false;
    *word = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
            (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
    return true;
}

void P2Engine::deliver_insn_abort(uint64_t pc, uint32_t fsc)
{
    impl_->deliver_fault(true, pc, pc, false, fsc);
}

JitExitReason P2Engine::exit_reason() const
{
    return impl_->exit_reason;
}

void P2Engine::set_kernel_entry(uint64_t pc)
{
    /* Host-provided kernel entry (KASLR slide source); the first high-VA block would
     * otherwise anchor on whatever the guest reaches first. */
    impl_->kernel_anchor_ = pc;
}

void P2Engine::note_block_pc(uint64_t pc)
{
    impl_->note_block_pc(pc);
    {
        static int dbg_pc_n = 0;
        static int dbg_high_n = 0;
        if (impl_->dbg_pc_) {
            if (dbg_pc_n < 5) {
                std::fprintf(stderr, "xlt: DISP pc=%llx\n", (unsigned long long)pc);
                ++dbg_pc_n;
            }
            if (dbg_high_n < 3 && pc >= 0xfffffe0000000000ull) {
                std::fprintf(stderr, "xlt: DISPHIGH pc=%llx\n", (unsigned long long)pc);
                ++dbg_high_n;
            }
        }
    }
    impl_->maybe_dump(pc);
    if (impl_->kernel_anchor_ == 0 && impl_->is_kernel_entry_pc(pc)) {
        impl_->set_kernel_anchor(impl_->host != nullptr && impl_->host->kernel_entry_pc != 0
                                     ? impl_->host->kernel_entry_pc : pc);
    }
}

P2Engine::DispatchFastHooks P2Engine::fast_dispatch_hooks() const
{
    DispatchFastHooks h{};
    h.cur_pc = &impl_->cur_pc;
    h.block_pc_hint = &impl_->block_pc_hint;
    h.kernel_anchor = &impl_->kernel_anchor_;
    h.exit_reason = &impl_->exit_reason;
    const bool dump_any =
        impl_->dump_at_pc_env_ || impl_->stop_dump_env_ || impl_->dump_va_state_.on;
    h.fast_eligible = !impl_->dbg_pc_ && !dump_any && !impl_->fr_cfg_.on &&
                      !impl_->regs_trace_cfg_.on && !impl_->insn_trace_en_ &&
                      !impl_->disp_ring_en_ && impl_->watch_reg < 0;
    return h;
}

uint64_t P2Engine::dump_split_va() const
{
    return impl_->dump_split_va();
}

void P2Engine::call_trace_arm(uint64_t pc, uint64_t target)
{
    impl_->call_trace_arm(pc, target);
}

void P2Engine::store_trace(uint64_t pc, uint64_t addr, unsigned size, uint64_t value)
{
    impl_->store_trace(pc, addr, size, value);
}

void P2Engine::call_trace_check(uint64_t pc)
{
    impl_->call_trace_check(pc);
}

void P2Engine::note_dump_pc(uint64_t pc)
{
    impl_->maybe_dump(pc);
}

bool P2Engine::force_interp_for_dump() const
{
    static const bool on = [] {
        const char *e = std::getenv("XLT_DUMP_AT_PC");
        return e != nullptr && e[0] != '\0';
    }();
    return on;
}

void P2Engine::note_dispatch(uint64_t pc, uint64_t next)
{
    impl_->note_dispatch(pc, next);
}

uint64_t P2Engine::kernel_anchor() const
{
    return impl_->kernel_anchor_for_host();
}

bool P2Engine::regs_trace_window(uint64_t pc) const {
    return impl_->in_regs_trace(pc);
}

uint64_t P2Engine::regs_split_lo() const {
    return impl_->regs_split_va(false);
}

uint64_t P2Engine::regs_split_hi() const {
    return impl_->regs_split_va(true);
}

bool P2Engine::insn_trace_window(uint64_t pc) const {
    return impl_->in_insn_trace_window(pc);
}

bool P2Engine::insn_trace_off_active() const {
    static const bool on = [] {
        const char *e = std::getenv("XLT_INSN_TRACE_PC_OFF");
        return e != nullptr && e[0] != '\0';
    }();
    return on;
}

bool P2Engine::insn_trace_off_in_window(uint64_t pc) const {
    if (!insn_trace_off_active()) {
        return false;
    }
    static const uint64_t lo = [] {
        const char *e = std::getenv("XLT_INSN_TRACE_PC_OFF");
        return e != nullptr ? (std::strtoull(e, nullptr, 0) & 0x3fffull) : 0ull;
    }();
    static const uint64_t hi = [] {
        const char *e = std::getenv("XLT_INSN_TRACE_PC_OFF");
        if (e == nullptr) return 0ull;
        const char *c = std::strchr(e, ':');
        return c != nullptr ? (std::strtoull(c + 1, nullptr, 0) & 0x3fffull) : 0ull;
    }();
    if (hi == 0) {
        return false;
    }
    const uint64_t page_off = pc & 0x3fffull;
    return page_off >= lo && page_off < hi;
}

void P2Engine::clear_exit_reason()
{
    impl_->exit_reason = JitExitReason::kNormal;
}

void P2Engine::request_p2_step()
{
    impl_->exit_reason = JitExitReason::kStepInP2;
}

void P2Engine::record_sync_fault(uint32_t ec, uint32_t iss, uint64_t elr, uint64_t far,
                                 bool set_far)
{
    impl_->record_sync_fault(ec, iss, elr, far, set_far);
}

void P2Engine::record_align_fault(uint64_t pc, uint64_t addr, bool is_write)
{
    impl_->record_align_fault(pc, addr, is_write);
}

void P2Engine::commit_pending_fault()
{
    impl_->commit_pending_fault();
}

int P2Engine::step_one(std::string *error)
{
    return impl_->step_one(error);
}

int P2Engine::step_block(uint64_t max_steps, uint64_t *executed, std::string *error)
{
    if (impl_->regs != nullptr &&
        force_ret_take(impl_->fr_cfg_, impl_->regs, impl_->regs->pc, impl_->kernel_anchor_)) {
        if (executed != nullptr)
            *executed = 1;
        return 0;
    }
    return impl_->step_block(max_steps, executed, error);
}

bool P2Engine::has_illegal_state() const
{
    return (impl_->pstate & (1u << 20)) != 0;
}

bool P2Engine::poll_irq(bool check_timer)
{
    return impl_->poll_irq(check_timer);
}

bool P2Engine::mmu_excl_pa(uint64_t va, uint64_t *pa)
{
    return impl_->mmu_excl_pa(va, pa);
}

void P2Engine::mmu_excl_reserve_val(uint64_t va, uint32_t size, uint64_t val_lo, uint64_t val_hi)
{
    impl_->mmu_excl_reserve_val(va, size, val_lo, val_hi);
}

uint32_t P2Engine::mmu_ldxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t *v0_out,
                            uint64_t *v1_out, bool jit_caller)
{
    return impl_->mmu_ldxp(pc, va, size, v0_out, v1_out, jit_caller);
}

uint32_t P2Engine::mmu_stxr(uint64_t pc, uint64_t va, uint32_t size, uint64_t val, bool jit_caller)
{
    return impl_->mmu_stxr(pc, va, size, val, jit_caller);
}

uint32_t P2Engine::mmu_stxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t v0, uint64_t v1,
                            bool jit_caller)
{
    return impl_->mmu_stxp(pc, va, size, v0, v1, jit_caller);
}

uint64_t P2Engine::ptw_walks() const
{
    return impl_->ptw_walk_count;
}

void p2_set_gic_mirror(P2GicMirror mirror, void *opaque)
{
    g_gic_mirror = mirror;
    g_gic_mirror_opaque = opaque;
}

void P2Engine::mirror_gic_write(uint64_t addr, unsigned size, uint32_t value)
{
    const bool was_active = g_gic_mirror_active;
    g_gic_mirror_active = true;
    impl_->gic_write(addr, size, value);
    g_gic_mirror_active = was_active;
}

void p2_set_sgi_router(P2SgiRouter router, void *opaque)
{
    g_sgi_router = router;
    g_sgi_opaque = opaque;
}

/* M1.6: opt-in isolated registry.  Must be called before any engine is created (LibXlt's
 * constructor, or an accel host before its first engine).  Isolated engines are not published
 * in g_engines, so cross-CPU broadcasts (SEV, TLBI-IS, IC IALLU) never touch an engine that
 * another host thread may be executing. */
void p2_set_isolated_engines(bool isolated)
{
    g_isolated_engines = isolated;
}

bool p2_isolated_engines()
{
    return g_isolated_engines;
}

void p2_set_psci_hooks(P2PsciCpuOn cpu_on, P2PsciAffinity affinity, void *opaque)
{
    g_psci_cpu_on = cpu_on;
    g_psci_affinity = affinity;
    g_psci_opaque = opaque;
}

int p2_hvc_dispatch(CpuRegs *regs, uint32_t imm, uint64_t pc)
{
    return g_engine != nullptr ? g_engine->handle_hypercall(regs, imm, pc, false) : 0;
}

bool p2_sysreg_read(uint32_t reg, uint64_t *value)
{
    return g_engine != nullptr && g_engine->sysreg_read(reg, value);
}

/* M1.22: the host's cpreg access check.  Returns non-zero when the access must trap; the
 * caller (interpreter or JIT trampoline) then raises EC=0x00 at `pc` and performs nothing. */
bool p2_sysreg_trap(uint32_t reg, int is_write, uint64_t pc)
{
    return g_engine != nullptr && g_engine->sysreg_trap_check(reg, is_write, pc);
}

/* M1.27: XLT_CALL_TRACE JIT hooks (see Impl::call_trace_arm/call_trace_check). */
void xlt_call_trace_arm(uint64_t pc, uint64_t target)
{
    if (g_engine != nullptr)
        g_engine->call_trace_arm(pc, target);
}

void xlt_call_trace_check(uint64_t pc)
{
    if (g_engine != nullptr)
        g_engine->call_trace_check(pc);
}

/* M1.29: XLT_STORE_TRACE JIT hook (lift emits a call before every guest store when the
 * knob is set).  No-op when the window is unset or the store is outside it. */
void xlt_store_trace(uint64_t pc, uint64_t addr, uint64_t size, uint64_t val)
{
    if (g_engine != nullptr)
        g_engine->store_trace(pc, addr, (unsigned)size, val);
}

void p2_set_sysreg_trapped(bool value)
{
    g_sysreg_trapped = value;
}

bool p2_sysreg_trapped()
{
    return g_sysreg_trapped;
}

ExclusiveMonitor *xlt_engine_exclusive_monitor()
{
    return g_engine != nullptr ? &g_engine->excl() : nullptr;
}

bool p2_sysreg_write(uint32_t reg, uint64_t value)
{
    return g_engine != nullptr && g_engine->sysreg_write(reg, value);
}

bool p2_pstate_write(uint32_t pstate, uint64_t immediate)
{
    return g_engine != nullptr && g_engine->pstate_write(pstate, immediate);
}

void p2_fpsr_or(uint32_t value)
{
    if (g_engine != nullptr)
        g_engine->fpsr_or(value);
}

void p2_sp_write(uint64_t value)
{
    if (g_engine != nullptr)
        g_engine->sp_write(value);
}

extern "C" void *xlt_current_tlb_table(uint32_t mmu_mode)
{
    if (g_engine == nullptr)
        return nullptr;
    JitTlbState *st = g_engine->soft_tlb();
    if (st == nullptr)
        return nullptr;
    const uint32_t idx = (mmu_mode >= 1u && mmu_mode <= 3u) ? (mmu_mode - 1u) : 0u;
    return &st->tables[idx][0];
}

bool p2_mmio_read(uint64_t addr, unsigned size, uint64_t *value)
{
    return g_engine != nullptr && g_engine->mmio_read(addr, size, value);
}

bool p2_mmio_write(uint64_t addr, unsigned size, uint64_t value)
{
    return g_engine != nullptr && g_engine->mmio_write(addr, size, value);
}

bool p2_set_irq(unsigned intid, bool level)
{
    return g_engine != nullptr && g_engine->set_irq(intid, level);
}

bool p2_set_irq_level(bool fiq, bool level)
{
    if (g_engine == nullptr)
        return false;
    g_engine->set_irq_level(fiq, level);
    return true;
}

bool P2Engine::is_device_window(uint64_t addr, unsigned size)
{
    return xlt_device_window(addr, size);
}

bool P2Engine::device_window(uint64_t addr, unsigned size) const
{
    return impl_->is_device_window(addr, size);
}

bool p2_device_window(uint64_t addr, unsigned size)
{
    /* The flat (MMU-off) trampolines must use the same device map as the P2 slow path:
     * a host that installed xlt_host_ops.mmio_regions replaces the built-in -M xlt map. */
    if (g_engine != nullptr) {
        return g_engine->device_window(addr, size);
    }
    return xlt_device_window(addr, size);
}

void p2_flat_data_abort(uint64_t addr, unsigned size, uint64_t pc, bool write)
{
    if (g_engine != nullptr)
        g_engine->flat_data_abort(addr, size, pc, write);
}

bool p2_has_pending_fault()
{
    return g_engine != nullptr && g_engine->has_pending_fault();
}

bool p2_mmu_slow_ld(uint64_t addr, unsigned size, uint64_t pc, uint64_t *value)
{
    return g_engine != nullptr && g_engine->mmu_slow_read(addr, size, pc, value);
}

void p2_shadow_check_vecld(CpuRegs *regs, uint64_t pc, uint64_t addr, uint64_t meta,
                           uint64_t r12, uint64_t r13)
{
    if (g_engine != nullptr)
        g_engine->shadow_check_vecld(regs, pc, addr, meta, r12, r13);
}

bool p2_mmu_slow_st(uint64_t addr, unsigned size, uint64_t pc, uint64_t value)
{
    return g_engine != nullptr && g_engine->mmu_slow_write(addr, size, pc, value);
}

bool p2_lse_atomic_rmw(uint64_t addr, unsigned size, unsigned op, unsigned order, uint64_t src,
                       uint64_t pc, uint64_t *old_out)
{
    return g_engine != nullptr &&
           g_engine->lse_atomic_rmw(addr, size, op, order, src, pc, old_out);
}

bool p2_lse_atomic_cas(uint64_t addr, unsigned size, unsigned order, uint64_t cmp, uint64_t newv,
                       uint64_t pc, uint64_t *old_out, uint32_t *wrote_out)
{
    return g_engine != nullptr &&
           g_engine->lse_atomic_cas(addr, size, order, cmp, newv, pc, old_out, wrote_out);
}

bool p2_lse_atomic_casp(uint64_t addr, unsigned size, unsigned order, uint64_t cmp_lo,
                        uint64_t cmp_hi, uint64_t new_lo, uint64_t new_hi, uint64_t pc,
                        uint64_t *old_lo_out, uint64_t *old_hi_out, uint32_t *wrote_out)
{
    return g_engine != nullptr && g_engine->lse_atomic_casp(addr, size, order, cmp_lo, cmp_hi,
                                                           new_lo, new_hi, pc, old_lo_out,
                                                           old_hi_out, wrote_out);
}

bool p2_ram_read(uint64_t addr, unsigned size, uint64_t *value)
{
    return g_engine != nullptr && g_engine->ram_read(addr, size, value);
}

bool p2_ram_write(uint64_t addr, unsigned size, uint64_t value)
{
    return g_engine != nullptr && g_engine->ram_write(addr, size, value);
}

bool p2_ram_window(uint64_t addr, unsigned size, const uint8_t **host_out)
{
    return g_engine != nullptr && g_engine->ram_window_ptr(addr, size, host_out);
}

bool p2_read_phys_u32(uint64_t pa, uint32_t *word)
{
    return g_engine != nullptr && g_engine->read_phys_u32(pa, word);
}

void p2_record_sync_fault(uint32_t ec, uint32_t iss, uint64_t elr, uint64_t far, bool set_far)
{
    if (g_engine != nullptr)
        g_engine->record_sync_fault(ec, iss, elr, far, set_far);
}

void p2_record_align_fault(uint64_t pc, uint64_t addr, bool is_write)
{
    if (g_engine != nullptr)
        g_engine->record_align_fault(pc, addr, is_write);
}

namespace {

/* Port of include/qemu/xxhash.h (XXH64 component functions) exactly as QEMU 10.2
 * ships them; pauth_computepac() with the impdef/noop configuration is
 * qemu_xxhash64_4(data, modifier, key.lo, key.hi). */
/* QEMU target/arm/tcg/pauth_helper.c pauth_original_ptr():
 *
 *     uint64_t mask = pauth_ptr_mask(param);
 *     if (extract64(ptr, 55, 1)) return ptr | mask;
 *     else                      return ptr & ~mask;
 *
 * For a 55-bit VA the mask covers bits [63:55], so a pointer whose top 9 bits are
 * already 0 or all ones is canonical and passes through unchanged (the bootROM's
 * raw==authed blraaz targets, e.g. 0x700d9aa8).  Only pointers with PAC bits in
 * [63:55] get the strip: sextract64(ptr, 0, 55), which clears them and re-sign-
 * extends from bit 54.  The first version stripped unconditionally and broke the
 * canonical bootROM pointers (2439B "load failed" regression). */
uint64_t pac_authed_target(const Insn &insn, uint64_t raw, uint64_t pc)
{
    if (!insn.pac_auth)
        return raw;
    const uint64_t top9 = raw >> 55;
    uint64_t authed = raw;
    if (top9 != 0ull && top9 != 0x1ffull)
        authed = static_cast<uint64_t>(static_cast<int64_t>(raw << 9) >> 9);
    static const bool trace = [] {
        const char *e = std::getenv("XLT_PAC_TRACE");
        return e != nullptr && e[0] != '0';
    }();
    if (trace)
        /* No mnemonic here: the interpreter's Insn can be a different instruction than the
         * pc being branched (bringup showed mnem=blraa against a csel pc), which only
         * misleads.  The pc/raw/authed triple is the fact that matters. */
        std::fprintf(stderr,
                     "xlt: PAC_TRACE pc=%llx raw=%llx top48=%llx authed=%llx top48=%llx\n",
                     (unsigned long long)pc, (unsigned long long)raw,
                     (unsigned long long)(raw >> 48), (unsigned long long)authed,
                     (unsigned long long)(authed >> 48));
    return authed;
}

constexpr uint64_t kXxhSeed = 1;
constexpr uint64_t kXxhPrime64_1 = 0x9E3779B185EBCA87ull;
constexpr uint64_t kXxhPrime64_2 = 0xC2B2AE3D27D4EB4Full;
constexpr uint64_t kXxhPrime64_3 = 0x165667B19E3779F9ull;
constexpr uint64_t kXxhPrime64_4 = 0x85EBCA77C2B2AE63ull;

constexpr uint64_t xxh_rol64(uint64_t v, unsigned n)
{
    return (v << n) | (v >> (64 - n));
}

constexpr uint64_t xxh_round(uint64_t acc, uint64_t input)
{
    return xxh_rol64(acc + input * kXxhPrime64_2, 31) * kXxhPrime64_1;
}

constexpr uint64_t xxh_mergeround(uint64_t acc, uint64_t value)
{
    return (acc ^ xxh_round(0, value)) * kXxhPrime64_1 + kXxhPrime64_4;
}

constexpr uint64_t xxh_avalanche(uint64_t h)
{
    h ^= h >> 33;
    h *= kXxhPrime64_2;
    h ^= h >> 29;
    h *= kXxhPrime64_3;
    h ^= h >> 32;
    return h;
}

constexpr uint64_t xxh64_4(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    const uint64_t v1 = xxh_round(kXxhSeed + kXxhPrime64_1 + kXxhPrime64_2, a);
    const uint64_t v2 = xxh_round(kXxhSeed + kXxhPrime64_2, b);
    const uint64_t v3 = xxh_round(kXxhSeed, c);
    const uint64_t v4 = xxh_round(kXxhSeed - kXxhPrime64_1, d);
    uint64_t h = xxh_rol64(v1, 1) + xxh_rol64(v2, 7) + xxh_rol64(v3, 12) + xxh_rol64(v4, 18);
    h = xxh_mergeround(h, v1);
    h = xxh_mergeround(h, v2);
    h = xxh_mergeround(h, v3);
    h = xxh_mergeround(h, v4);
    return xxh_avalanche(h);
}

} // namespace

uint64_t xlt_pacga(uint64_t data, uint64_t modifier)
{
    /* helper_pacga() returns pac & 0xffffffff00000000: Xd keeps only the high half. */
    return xxh64_4(data, modifier, 0, 0) & 0xffffffff00000000ull;
}

void p2_request_step()
{
    if (g_engine != nullptr)
        g_engine->request_p2_step();
}

void p2_tlbi_op(uint32_t raw)
{
    if (g_engine != nullptr)
        g_engine->tlbi_op(raw);
}

void p2_tlbi()
{
    /* TLBI is system-wide.  Each vCPU owns a private SoftTLB epoch namespace
     * (cpu_index << 40 | counter) so a translation cached by one vCPU survives a
     * flush performed by another; every engine must therefore advance. */
    if (g_isolated_engines) {
        if (g_engine != nullptr) {
            g_engine->tlbi();
            std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
            for (P2Engine *peer : g_excl_engines) {
                if (peer != g_engine)
                    peer->request_remote_tlbi();
            }
        }
        return;
    }
    for_each_engine([](P2Engine *engine) { engine->tlbi(); });
}

void p2_ic_invalidate()
{
    /* Instruction-cache invalidation (IC IALLUIS / IALLU) must invalidate every vCPU's
     * compiled-page cache.  In isolated multi-threaded mode broadcast lock-free via
     * request_remote_ic() across g_excl_engines. */
    if (g_isolated_engines) {
        if (g_engine != nullptr) {
            (void)g_engine->ic_iallu();
            std::shared_lock<std::shared_mutex> lock(g_engines_mutex);
            for (P2Engine *peer : g_excl_engines) {
                if (peer != g_engine)
                    peer->request_remote_ic();
            }
        }
        return;
    }
    for_each_engine([](P2Engine *engine) { (void)engine->ic_iallu(); });
}

uint32_t p2_ic_ivau(uint64_t va)
{
    return (g_engine != nullptr && g_engine->ic_ivau(va)) ? 1u : 0u;
}

void p2_register_compiled_page(uint64_t va_page, uint64_t pa_page)
{
    if (g_engine != nullptr)
        g_engine->register_compiled_page(va_page, pa_page);
}

void p2_mmu_excl_reserve(uint64_t va, uint32_t size)
{
    uint64_t pa = va;
    if (g_engine != nullptr)
        (void)g_engine->mmu_excl_pa(va, &pa);
    xlt_excl_reserve(pa, size);
}

void p2_mmu_excl_reserve_val(uint64_t va, uint32_t size, uint64_t val_lo, uint64_t val_hi)
{
    if (g_engine != nullptr) {
        g_engine->mmu_excl_reserve_val(va, size, val_lo, val_hi);
        return;
    }
    xlt_excl_reserve(va, size);
}

uint32_t p2_mmu_excl_claim(uint64_t va, uint32_t size)
{
    uint64_t pa = va;
    if (g_engine != nullptr && !g_engine->mmu_excl_pa(va, &pa))
        return 0u;
    return xlt_excl_claim(pa, size);
}

uint32_t p2_mmu_excl_claim_pair(uint64_t va, uint32_t size)
{
    uint64_t pa = va;
    if (g_engine != nullptr && !g_engine->mmu_excl_pa(va, &pa))
        return 0u;
    return xlt_excl_claim_pair(pa, size);
}

uint32_t p2_mmu_ldxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t *v0_out, uint64_t *v1_out)
{
    if (g_engine == nullptr)
        return 1u;
    return g_engine->mmu_ldxp(pc, va, size, v0_out, v1_out, true);
}

uint32_t p2_mmu_stxr(uint64_t pc, uint64_t va, uint32_t size, uint64_t val)
{
    if (g_engine == nullptr)
        return 1u;
    return g_engine->mmu_stxr(pc, va, size, val, true);
}

uint32_t p2_mmu_stxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t v0, uint64_t v1)
{
    if (g_engine == nullptr)
        return 1u;
    return g_engine->mmu_stxp(pc, va, size, v0, v1, true);
}

bool P2Engine::Impl::execute(const Insn &insn, bool *pc_written)
{
    *pc_written = false;
    pc_ring[pc_ring_pos++ & 15u] = regs->pc;
    const bool w = is_reg(insn, 0) && op(insn, 0).reg.width == 32;
    const unsigned n = insn.operand_count;
    auto read = [&](unsigned i) { return read_reg(op(insn, i).reg); };
    auto write = [&](unsigned i, uint64_t value) { write_reg(op(insn, i).reg, value); };
    auto carry = [&]() { return read_flag_c(); };

    switch (insn.opcode) {
    case Opcode::kNop:
        /* HINT #0 (and unallocated HINTs) are true no-ops: they must not park the vCPU.
         * Grouping them with WFI made every NOP a slice-terminating stall under the
         * QEMU accel's cooperative slice mode (found in AVPBooter bring-up). */
        return true;
    case Opcode::kWfi:
        wait_yield = true;
        wait_is_wfe = false;
        return true;
    case Opcode::kWfe:
        /* WFE only waits when the event register is clear; SEV/SEVL (or a wake-up from the
         * GIC path) sets it. Consuming it must not change any guest-visible state. */
        if (event_flag) {
            event_flag = false;
            return true;
        }
        wait_yield = true;
        wait_is_wfe = true;
        return true;
    case Opcode::kSev:
        /* SEV signals the event register of every PE in the system. */
        P2Engine::broadcast_event();
        return true;
    case Opcode::kSevl:
        event_flag = true;
        return true;
    case Opcode::kYield:
    case Opcode::kIsb:
        return true;
    case Opcode::kDsb:
    case Opcode::kDmb:
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return true;

    case Opcode::kB:
        regs->pc = insn.target;
        *pc_written = true;
        return true;
    case Opcode::kBCond: {
        const bool taken = condition(insn.cond);
        if (branch_trace_enabled()) {
            const uint64_t nzcv = (regs->nzcv & 0xf0000000u);
            std::fprintf(stderr,
                         "xlt: BR pc=%llx cond=%u nzcv=%llx taken=%d target=%llx "
                         "x0=%016llx x1=%016llx x2=%016llx x29=%016llx x30=%016llx\n",
                         (unsigned long long)cur_pc, static_cast<unsigned>(insn.cond),
                         (unsigned long long)nzcv, taken ? 1 : 0,
                         (unsigned long long)insn.target,
                         (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                         (unsigned long long)regs->x[2], (unsigned long long)regs->x[29],
                         (unsigned long long)regs->x[30]);
        }
        regs->pc = taken ? insn.target : cur_pc + 4;
        *pc_written = true;
        return true;
    }
    case Opcode::kBl:
        call_trace_arm(cur_pc, (uint64_t)insn.target);
        regs->x[30] = cur_pc + 4;
        regs->pc = insn.target;
        *pc_written = true;
        return true;
    case Opcode::kBr:
        regs->pc = pac_authed_target(insn, read(0), cur_pc);
        *pc_written = true;
        return true;
    case Opcode::kBlr:
        call_trace_arm(cur_pc, (uint64_t)read(0));
        regs->x[30] = cur_pc + 4;
        regs->pc = pac_authed_target(insn, read(0), cur_pc);
        *pc_written = true;
        return true;
    case Opcode::kRet:
        regs->pc = n > 0 ? read(0) : regs->x[30];
        *pc_written = true;
        return true;
    case Opcode::kCbz:
    case Opcode::kCbnz: {
        const uint64_t value = read(0);
        bool zero = w ? static_cast<uint32_t>(value) == 0 : value == 0;
        if (insn.opcode == Opcode::kCbnz)
            zero = !zero;
        regs->pc = zero ? insn.target : cur_pc + 4;
        *pc_written = true;
        return true;
    }
    case Opcode::kTbz:
    case Opcode::kTbnz: {
        const uint64_t value = read(0);
        const unsigned bit = static_cast<unsigned>(op(insn, 1).imm);
        const bool set = ((value >> bit) & 1) != 0;
        const bool take = insn.opcode == Opcode::kTbz ? !set : set;
        regs->pc = take ? insn.target : cur_pc + 4;
        *pc_written = true;
        return true;
    }
    case Opcode::kAdr:
    case Opcode::kAdrp:
        write(0, op(insn, 1).imm);
        return true;

    case Opcode::kMov:
        write(0, eval(op(insn, 1), w));
        return true;
    case Opcode::kMovz:
    case Opcode::kMovn:
    case Opcode::kMovk: {
        const uint64_t imm = op(insn, 1).imm << op(insn, 1).shift_amount;
        uint64_t value;
        if (insn.opcode == Opcode::kMovz)
            value = imm;
        else if (insn.opcode == Opcode::kMovn)
            value = ~imm;
        else {
            const uint64_t keep = ~(0xffffULL << op(insn, 1).shift_amount);
            value = (read(0) & keep) | imm;
        }
        write(0, value);
        return true;
    }

    case Opcode::kCmp:
    case Opcode::kCmn: {
        const uint64_t a = read(0);
        const uint64_t b = eval(op(insn, 1), w);
        uint64_t result = 0;
        add_flags(a, b, insn.opcode == Opcode::kCmp, false, false, w, &result);
        return true;
    }
    case Opcode::kAdd:
    case Opcode::kSub: {
        const uint64_t a = read(1);
        const uint64_t b = eval(op(insn, 2), w);
        uint64_t result = 0;
        if (insn.sets_flags) {
            add_flags(a, b, insn.opcode == Opcode::kSub, false, false, w, &result);
        } else {
            result = insn.opcode == Opcode::kSub ? a - b : a + b;
            if (w)
                result = static_cast<uint32_t>(result);
        }
        write(0, result);
        return true;
    }
    case Opcode::kNeg: {
        const uint64_t a = eval(op(insn, 1), w);
        uint64_t result = 0;
        if (insn.sets_flags)
            add_flags(0, a, true, false, false, w, &result);
        else
            result = static_cast<uint64_t>(-static_cast<int64_t>(a));
        write(0, result);
        return true;
    }
    case Opcode::kAdc:
    case Opcode::kSbc: {
        const uint64_t a = read(1);
        const uint64_t b = read(2);
        const bool sub = insn.opcode == Opcode::kSbc;
        const uint64_t result = sub ? a - b - (carry() ? 0 : 1) : a + b + (carry() ? 1 : 0);
        if (insn.sets_flags) {
            uint64_t flags_result = 0;
            /* add_flags() subtracts its carry_in argument, i.e. it wants the BORROW for
             * subtraction (borrow = !C).  Passing C here inverts it: SBC with C=1 would
             * subtract an extra 1 and set Z wrongly.  ADC keeps the architectural carry. */
            add_flags(a, b, sub, true, sub ? !carry() : carry(), w, &flags_result);
        }
        write(0, result);
        return true;
    }

    case Opcode::kAnd:
    case Opcode::kOrr:
    case Opcode::kEor:
    case Opcode::kOrn:
    case Opcode::kBic:
    case Opcode::kEon: {
        const uint64_t a = read(1);
        const uint64_t b = eval(op(insn, 2), w);
        uint64_t result;
        switch (insn.opcode) {
        case Opcode::kAnd:
            result = a & b;
            break;
        case Opcode::kOrr:
            result = a | b;
            break;
        case Opcode::kEor:
            result = a ^ b;
            break;
        case Opcode::kOrn:
            result = a | ~b;
            break;
        case Opcode::kEon:
            result = a ^ ~b;
            break;
        default:
            result = a & ~b;
            break;
        }
        if (insn.sets_flags)
            set_flags(((result >> (w ? 31 : 63)) & 1) != 0, result == 0, false, false);
        write(0, result);
        return true;
    }
    case Opcode::kMvn:
        if (insn.vec_lanes) {
            uint64_t dlo, dhi;
            xlt_vec_int_op(0, insn.access_width, regs->v[op(insn, 1).vec].lo,
                           regs->v[op(insn, 1).vec].hi, static_cast<uint32_t>(fpcr), &dlo, &dhi);
            regs->v[op(insn, 0).vec].lo = dlo;
            regs->v[op(insn, 0).vec].hi = dhi;
            return true;
        }
        write(0, ~read(1));
        return true;
    case Opcode::kTst: {
        const uint64_t a = read(0);
        const uint64_t b = eval(op(insn, 1), w);
        const uint64_t result = a & b;
        set_flags(((result >> (w ? 31 : 63)) & 1) != 0, result == 0, false, false);
        return true;
    }

    case Opcode::kLsl:
    case Opcode::kLsr:
    case Opcode::kAsr:
    case Opcode::kRor: {
        const uint64_t a = read(1);
        unsigned amount = static_cast<unsigned>(is_imm(insn, 2) ? op(insn, 2).imm : read(2));
        amount &= w ? 31 : 63;
        ShiftType type = ShiftType::kLsl;
        if (insn.opcode == Opcode::kLsr)
            type = ShiftType::kLsr;
        else if (insn.opcode == Opcode::kAsr)
            type = ShiftType::kAsr;
        else if (insn.opcode == Opcode::kRor)
            type = ShiftType::kRor;
        const uint64_t result = apply_shift(a, type, amount, w);
        if (insn.sets_flags)
            set_flags(((result >> (w ? 31 : 63)) & 1) != 0, result == 0, false, false);
        write(0, result);
        return true;
    }

    case Opcode::kUbfm:
    case Opcode::kSbfm:
    case Opcode::kBfm: {
        const uint64_t src = read(1);
        const unsigned bits = w ? 32 : 64;
        const unsigned immr = static_cast<unsigned>(op(insn, 2).imm) & (bits - 1);
        const unsigned imms = static_cast<unsigned>(op(insn, 3).imm) & (bits - 1);
        const uint64_t mask = bits == 32 ? 0xffffffffULL : ~0ULL;
        uint64_t result = 0;
        if (insn.opcode == Opcode::kBfm) {
            /* Decode presents the BFI/BFXIL aliases as lsb/width. */
            const uint64_t dst = read(0);
            const unsigned lsb = static_cast<unsigned>(op(insn, 2).imm) & (bits - 1);
            const unsigned width = static_cast<unsigned>(op(insn, 3).imm);
            result = (dst & ~(mask_width(width) << lsb)) | ((src & mask_width(width)) << lsb);
        } else if (insn.bitfield_insert) {
            /* SBFIZ/UBFIZ/SXT*: insert a field in zeros. operands 2/3 are
             * the alias lsb/width produced by decode. */
            const unsigned lsb = static_cast<unsigned>(op(insn, 2).imm) & (bits - 1);
            const unsigned width = static_cast<unsigned>(op(insn, 3).imm);
            result = src & mask_width(width);
            if (insn.opcode == Opcode::kSbfm)
                result = sext(result, width);
            result = (result << lsb) & mask;
        } else {
            unsigned width;
            if (imms >= immr) {
                width = imms - immr + 1;
                result = (src >> immr) & mask_width(width);
            } else {
                width = imms + 1;
                result = (src & mask_width(width)) << (bits - immr);
            }
            if (insn.opcode == Opcode::kSbfm)
                result = sext(result, width);
        }
        write(0, result & mask);
        return true;
    }
    case Opcode::kUbfx:
    case Opcode::kSbfx: {
        const uint64_t src = read(1);
        const unsigned lsb = static_cast<unsigned>(op(insn, 2).imm);
        const unsigned width = static_cast<unsigned>(op(insn, 3).imm);
        uint64_t result = (src >> lsb) & mask_width(width);
        if (insn.opcode == Opcode::kSbfx)
            result = sext(result, width);
        write(0, result);
        return true;
    }
    case Opcode::kBfxil: {
        const uint64_t src = read(1);
        const uint64_t dst = read(0);
        const unsigned lsb = static_cast<unsigned>(op(insn, 2).imm);
        const unsigned width = static_cast<unsigned>(op(insn, 3).imm);
        /* BFXIL places source bits [lsb+width-1:lsb] into the low width bits. */
        write(0, (dst & ~mask_width(width)) | ((src >> lsb) & mask_width(width)));
        return true;
    }
    case Opcode::kExtr: {
        const uint64_t a = read(1);
        const uint64_t b = read(2);
        const unsigned lsb = static_cast<unsigned>(op(insn, 3).imm) & (w ? 31 : 63);
        const unsigned bits = w ? 32 : 64;
        const uint64_t mask = mask_width(bits);
        /* EXTR Rd,Rn,Rm,#lsb = concat(Rn:Rm) >> lsb = (Rm >> lsb) | (Rn << (N-lsb)); at lsb 0
         * that is Rm (operand 2).  Rn (operand 1) is the high half. */
        const uint64_t result = lsb == 0 ? b : (((b & mask) >> lsb) | ((a & mask) << (bits - lsb)));
        write(0, result & mask);
        return true;
    }

    case Opcode::kMul: {
        uint64_t a = read(1), b = read(2);
        if (op(insn, 0).reg.width == 64 && op(insn, 1).reg.width == 32 && op(insn, 2).reg.width == 32 &&
            insn.mul_signed) {
            a = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a)));
            b = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(b)));
        }
        write(0, a * b);
        return true;
    }
    case Opcode::kMadd:
    case Opcode::kMsub: {
        uint64_t a = read(1), b = read(2);
        if (op(insn, 0).reg.width == 64 && op(insn, 1).reg.width == 32 && op(insn, 2).reg.width == 32 &&
            insn.mul_signed) {
            a = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a)));
            b = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(b)));
        }
        const uint64_t product = a * b;
        const uint64_t add = read(3);
        write(0, insn.opcode == Opcode::kMadd ? product + add : add - product);
        return true;
    }
    case Opcode::kSmulh:
    case Opcode::kUmulh: {
        const int128_t product = insn.opcode == Opcode::kSmulh
                                     ? static_cast<int128_t>(static_cast<int64_t>(read(1))) *
                                           static_cast<int128_t>(static_cast<int64_t>(read(2)))
                                     : static_cast<int128_t>(static_cast<uint128_t>(read(1)) *
                                                             static_cast<uint128_t>(read(2)));
        write(0, static_cast<uint64_t>(product >> 64));
        return true;
    }
    case Opcode::kSdiv:
    case Opcode::kUdiv: {
        /* W-form divides the low 32 bits and writes the quotient zero-extended,
         * X-form uses all 64; masking keeps the high halves of the source
         * registers from changing the result. */
        const unsigned bits = w ? 32u : 64u;
        const uint64_t mask = mask_width(bits);
        const uint64_t a = read(1) & mask;
        const uint64_t b = read(2) & mask;
        uint64_t result = 0;
        if (b != 0) {
            if (insn.opcode == Opcode::kUdiv) {
                result = a / b;
            } else {
                const int64_t sa = static_cast<int64_t>(sext(a, bits));
                const int64_t sb = static_cast<int64_t>(sext(b, bits));
                const int64_t minv = bits == 32 ? std::numeric_limits<int32_t>::min()
                                                : std::numeric_limits<int64_t>::min();
                if (sa == minv && sb == -1)
                    result = a;
                else
                    result = static_cast<uint64_t>(sa / sb) & mask;
            }
        }
        write(0, result);
        return true;
    }

    case Opcode::kCsel:
    case Opcode::kCsinc:
    case Opcode::kCsinv:
    case Opcode::kCsneg: {
        const uint64_t t = read(1);
        uint64_t f = read(2);
        if (!condition(insn.cond)) {
            if (insn.opcode == Opcode::kCsinc)
                f += 1;
            else if (insn.opcode == Opcode::kCsinv)
                f = ~f;
            else if (insn.opcode == Opcode::kCsneg)
                f = static_cast<uint64_t>(-static_cast<int64_t>(f));
        }
        write(0, condition(insn.cond) ? t : f);
        return true;
    }
    case Opcode::kCset:
        write(0, condition(insn.cond) ? 1 : 0);
        return true;
    case Opcode::kCsetm:
        write(0, condition(insn.cond) ? ~0ULL : 0);
        return true;
    case Opcode::kCinc:
    case Opcode::kCinv:
    case Opcode::kCneg: {
        uint64_t value = read(1);
        if (condition(insn.cond)) {
            if (insn.opcode == Opcode::kCinc)
                value += 1;
            else if (insn.opcode == Opcode::kCinv)
                value = ~value;
            else
                value = static_cast<uint64_t>(-static_cast<int64_t>(value));
        }
        write(0, value);
        return true;
    }
    case Opcode::kCcmp:
    case Opcode::kCcmn: {
        const uint64_t a = read(0);
        const uint64_t b = eval(op(insn, 1), w);
        if (condition(insn.cond)) {
            uint64_t result = 0;
            add_flags(a, b, insn.opcode == Opcode::kCcmp, false, false, w, &result);
        } else if (is_imm(insn, 2)) {
            regs->nzcv = static_cast<uint32_t>(op(insn, 2).imm & 0xfu) << 28;
        }
        return true;
    }

    case Opcode::kClz: {
        if (insn.vec_lanes) {
            uint64_t dlo, dhi;
            xlt_vec_int_op(1, insn.access_width, regs->v[op(insn, 1).vec].lo,
                           regs->v[op(insn, 1).vec].hi, static_cast<uint32_t>(fpcr), &dlo, &dhi);
            regs->v[op(insn, 0).vec].lo = dlo;
            regs->v[op(insn, 0).vec].hi = dhi;
            return true;
        }
        uint64_t value = read(1) & (w ? 0xffffffffULL : ~0ULL);
        unsigned count = 0;
        const unsigned bits = w ? 32 : 64;
        while (count < bits && ((value >> (bits - 1 - count)) & 1) == 0)
            count++;
        write(0, count);
        return true;
    }
    case Opcode::kCls: {
        const unsigned bits = w ? 32 : 64;
        const uint64_t mask = w ? 0xffffffffULL : ~0ULL;
        const uint64_t value = read(1) & mask;
        const uint64_t sign = (value >> (bits - 1)) & 1ULL;
        unsigned count = 0;
        while (count + 1 < bits && ((value >> (bits - 2 - count)) & 1ULL) == sign)
            count++;
        write(0, count);
        return true;
    }
    case Opcode::kRbit: {
        uint64_t value = read(1);
        uint64_t result = 0;
        const unsigned bits = w ? 32 : 64;
        for (unsigned i = 0; i < bits; i++)
            result |= ((value >> i) & 1) << (bits - 1 - i);
        write(0, result);
        return true;
    }
    case Opcode::kRev: {
        uint64_t value = read(1);
        uint64_t result = 0;
        const unsigned bytes = w ? 4 : 8;
        for (unsigned i = 0; i < bytes; i++)
            result |= ((value >> (8 * i)) & 0xff) << (8 * (bytes - 1 - i));
        write(0, result);
        return true;
    }
    case Opcode::kRev16: {
        const uint64_t value = read(1);
        write(0, ((value & 0xff00ff00ff00ff00ULL) >> 8) | ((value & 0x00ff00ff00ff00ffULL) << 8));
        return true;
    }
    case Opcode::kRev32: {
        const uint64_t value = read(1);
        const uint64_t result =
            ((value & 0xff000000ff000000ULL) >> 24) | ((value & 0x00ff000000ff0000ULL) >> 8) |
            ((value & 0x0000ff000000ff00ULL) << 8) | ((value & 0x000000ff000000ffULL) << 24);
        write(0, result);
        return true;
    }

    case Opcode::kLdxr:
    case Opcode::kLdaxr:
    case Opcode::kStxr:
    case Opcode::kStlxr:
    case Opcode::kLdxp:
    case Opcode::kLdaxp:
    case Opcode::kStxp:
    case Opcode::kStlxp: {
        int mem_index = -1;
        for (unsigned i = 0; i < n; i++) {
            if (is_mem(insn, i)) {
                mem_index = static_cast<int>(i);
                break;
            }
        }
        if (mem_index < 0)
            return false;
        const Operand &mem = op(insn, static_cast<unsigned>(mem_index));
        const uint64_t addr = mem_addr(mem);
        unsigned size = insn.access_width;
        if (size == 0)
            size = is_reg(insn, 1) && op(insn, 1).reg.width == 32 ? 4 : 8;
        const bool load = insn.opcode == Opcode::kLdxr || insn.opcode == Opcode::kLdaxr ||
                          insn.opcode == Opcode::kLdxp || insn.opcode == Opcode::kLdaxp;
        const bool pair = insn.opcode == Opcode::kLdxp || insn.opcode == Opcode::kLdaxp ||
                          insn.opcode == Opcode::kStxp || insn.opcode == Opcode::kStlxp;
        const unsigned align = pair ? size * 2 : size;
        if (load) {
            if (pair) {
                uint64_t v0 = 0;
                uint64_t v1 = 0;
                if (mmu_ldxp(cur_pc, addr, size, &v0, &v1, false) != 0u) {
                    *pc_written = true;
                    return true;
                }
                write_reg(op(insn, 0).reg, v0);
                write_reg(op(insn, 1).reg, v1);
                return true;
            }
            if (alignment_fault(addr, align, false)) {
                *pc_written = true;
                return true;
            }
            uint64_t v0 = 0;
            if (!read_data(addr, size, &v0)) {
                *pc_written = true;
                return true;
            }
            write_reg(op(insn, 0).reg, v0);
            excl.reserve_val(excl_key(addr), size, v0, 0);
            return true;
        }
        const uint32_t st = pair ? mmu_stxp(cur_pc, addr, size, read(1), read(2), false)
                                 : mmu_stxr(cur_pc, addr, size, read(1), false);
        if (st == 2u) {
            *pc_written = true;
            return true;
        }
        write_reg(op(insn, 0).reg, st);
        return true;
    }

    case Opcode::kLdar:
    case Opcode::kLdapr:
    case Opcode::kStlr: {
        int mem_index = -1;
        for (unsigned i = 0; i < n; i++) {
            if (is_mem(insn, i)) {
                mem_index = static_cast<int>(i);
                break;
            }
        }
        if (mem_index < 0)
            return false;
        const Operand &mem = op(insn, static_cast<unsigned>(mem_index));
        const uint64_t addr = mem_addr(mem);
        unsigned size = insn.access_width;
        if (size == 0)
            size = is_reg(insn, 0) && op(insn, 0).reg.width == 32 ? 4 : 8;
        if (insn.opcode != Opcode::kStlr) {
            uint64_t value = 0;
            if (!read_data(addr, size, &value)) {
                *pc_written = true;
                return true;
            }
            write_reg(op(insn, 0).reg, value);
        } else {
            xlt_excl_invalidate(excl_key(addr), size);
            if (!write_data(addr, size, read(0))) {
                *pc_written = true;
                return true;
            }
        }
        return true;
    }

    case Opcode::kClrex:
        xlt_excl_clrex();
        return true;

    case Opcode::kLseAt: {
        if (n < 3)
            return false;
        const uint64_t addr = mem_addr(op(insn, 1));
        const unsigned size = insn.access_width;
        if (size == 0)
            return false;
        if (alignment_fault(addr, size, false)) {
            /* LSE atomics require natural alignment: alignment fault (DFSC 0x21). */
            *pc_written = true;
            return true;
        }
        if (insn.lse_order != 0)
            xlt_lse_fence(insn.lse_order);
        /* M1.32cg (t171): the read and the write are one host atomic (lse_atomic_rmw), so
         * a concurrent LSE access from another vCPU can no longer be lost. */
        uint64_t old = 0;
        if (!lse_atomic_rmw(addr, size, insn.lse_op, insn.lse_order, read(0), &old)) {
            *pc_written = true;
            return true;
        }
        if (op(insn, 2).reg.valid() && !op(insn, 2).reg.is_zero())
            write(2, old);
        if (insn.lse_order != 0)
            xlt_lse_fence(insn.lse_order);
        return true;
    }
    case Opcode::kLseCas: {
        if (n < 3)
            return false;
        const uint64_t addr = mem_addr(op(insn, 2));
        const unsigned size = insn.access_width;
        if (size == 0)
            return false;
        if (alignment_fault(addr, size, false)) {
            *pc_written = true;
            return true;
        }
        if (insn.lse_order != 0)
            xlt_lse_fence(insn.lse_order);
        uint64_t old = 0;
        uint32_t wrote = 0;
        if (!lse_atomic_cas(addr, size, insn.lse_order, read(0), read(1), &old, &wrote)) {
            *pc_written = true;
            return true;
        }
        /* XLT_LSE_CAS_LOG: log every CAS with the VA, the walked PA (TLB bypassed) and the
         * TLB PA, the old value, the expected/new operands and the match decision (t121). */
        static const bool lse_cas_log = [] {
            const char *e = std::getenv("XLT_LSE_CAS_LOG");
            return e != nullptr && e[0] != '\0';
        }();
        uint64_t cas_pa = 0;
        uint32_t cas_fsc = 0;
        if (lse_cas_log) {
            const bool cas_walk_ok =
                translate(addr, false, false, &cas_pa, &cas_fsc, -1, nullptr, false);
            uint64_t cas_tlb_pa = 0;
            uint32_t cas_tlb_fsc = 0;
            const bool cas_tlb_ok =
                translate(addr, false, false, &cas_tlb_pa, &cas_tlb_fsc, -1, nullptr, true);
            std::fprintf(stderr,
                         "xlt: LCAS pc=%llx addr=%llx size=%u old=%llx exp=%llx new=%llx "
                         "walk_ok=%u pa=%llx tlb_ok=%u tpa=%llx el=%u g=%u\n",
                         (unsigned long long)cur_pc, (unsigned long long)addr, size,
                         (unsigned long long)old, (unsigned long long)read(0),
                         (unsigned long long)read(1), cas_walk_ok ? 1u : 0u,
                         (unsigned long long)cas_pa, cas_tlb_ok ? 1u : 0u,
                         (unsigned long long)cas_tlb_pa, current_el(),
                         current_guarded() ? 1u : 0u);
            if (wrote) {
                std::fprintf(stderr,
                             "xlt: LCASW pc=%llx addr=%llx size=%u new=%llx pa=%llx wrote=1\n",
                             (unsigned long long)cur_pc, (unsigned long long)addr, size,
                             (unsigned long long)read(1), (unsigned long long)cas_pa);
                cas_shadow_note(cas_pa, read(1), cur_pc, addr);
            } else {
                std::fprintf(stderr, "xlt: LCASW pc=%llx addr=%llx size=%u match=0 wrote=0\n",
                             (unsigned long long)cur_pc, (unsigned long long)addr, size);
            }
        }
        write(0, old);
        if (insn.lse_order != 0)
            xlt_lse_fence(insn.lse_order);
        return true;
    }
    case Opcode::kLseCasP: {
        if (n != 5)
            return false;
        const uint64_t addr = mem_addr(op(insn, 4));
        const unsigned size = insn.access_width; /* bytes per half: 4 or 8 */
        if (size == 0 || size > 8)
            return false;
        /* CASP performs the compare read before the store, and the reference
         * TCG model reports the alignment abort with WnR=0 (a read fault). */
        if (alignment_fault(addr, 2 * size, false)) {
            *pc_written = true;
            return true;
        }
        if (insn.lse_order != 0)
            xlt_lse_fence(insn.lse_order);
        /* M1.32cg (t171): the pair compare-swap is one single-copy atomic access. */
        uint64_t oldlo = 0;
        uint64_t oldhi = 0;
        uint32_t wrote = 0;
        if (!lse_atomic_casp(addr, size, insn.lse_order, read(0), read(1), read(2), read(3),
                             &oldlo, &oldhi, &wrote)) {
            *pc_written = true;
            return true;
        }
        (void)wrote;
        write(0, oldlo);
        write(1, oldhi);
        if (insn.lse_order != 0)
            xlt_lse_fence(insn.lse_order);
        return true;
    }
    case Opcode::kLse:
        xlt_lse_unsupported(regs->pc, insn.raw);
        return true;

    case Opcode::kFmov: {
        if (n != 2)
            return false;
        if (op(insn, 0).kind == OperandKind::kVec && op(insn, 1).kind == OperandKind::kReg) {
            write_fp(op(insn, 0), read_reg(op(insn, 1).reg));
            return true;
        }
        if (op(insn, 0).kind == OperandKind::kReg && op(insn, 1).kind == OperandKind::kVec) {
            write_reg(op(insn, 0).reg, read_fp(op(insn, 1)));
            return true;
        }
        if (op(insn, 0).kind == OperandKind::kVec && op(insn, 1).kind == OperandKind::kVec) {
            write_fp(op(insn, 0), read_fp(op(insn, 1)));
            return true;
        }
        if (op(insn, 0).kind == OperandKind::kVec && op(insn, 1).kind == OperandKind::kImm) {
            write_fp(op(insn, 0), xlt_fp_fmov_imm(op(insn, 1).imm, fp_prec(op(insn, 0).vec_width)));
            return true;
        }
        return false;
    }
    case Opcode::kScvtf:
    case Opcode::kUcvtf: {
        const uint32_t fbits =
            (n == 3 && op(insn, 2).kind == OperandKind::kImm)
                ? static_cast<uint32_t>(op(insn, 2).imm)
                : 0u;
        if (insn.vec_scalar) {
            /* Scalar SIMD S/D conversion: write_fp zeros the upper bits of vD. */
            const uint32_t bits = insn.access_width * 8u;
            const uint32_t prec = fp_prec(insn.access_width);
            write_fp(op(insn, 0),
                     xlt_fp_from_fixed(read_fp(op(insn, 1)),
                                       insn.opcode == Opcode::kScvtf, bits, prec, fbits));
            return true;
        }
        if (insn.vec_lanes) {
            uint64_t dlo, dhi;
            xlt_vec_fixed_conv(insn.opcode == Opcode::kScvtf ? 0u : 1u, insn.access_width,
                               vec_is_64(op(insn, 0).vas) ? 1u : 0u, fbits,
                               regs->v[op(insn, 1).vec].lo, regs->v[op(insn, 1).vec].hi,
                               &dlo, &dhi);
            regs->v[op(insn, 0).vec].lo = dlo;
            regs->v[op(insn, 0).vec].hi = dhi;
            return true;
        }
        if ((n != 2 && n != 3) || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kReg)
            return false;
        write_fp(op(insn, 0),
                 xlt_fp_from_fixed(read_reg(op(insn, 1).reg), insn.opcode == Opcode::kScvtf,
                                   op(insn, 1).reg.width, fp_prec(op(insn, 0).vec_width), fbits));
        return true;
    }
    case Opcode::kFcvtzs:
    case Opcode::kFcvtzu: {
        const uint32_t rmode = insn.vec_op;
        const uint32_t fbits =
            (n == 3 && op(insn, 2).kind == OperandKind::kImm)
                ? static_cast<uint32_t>(op(insn, 2).imm)
                : 0u;
        if (insn.vec_scalar) {
            const uint32_t bits = insn.access_width * 8u;
            const uint32_t prec = fp_prec(insn.access_width);
            const uint64_t res =
                rmode != 0
                    ? xlt_fp_to_int_rmode(read_fp(op(insn, 1)), prec,
                                          insn.opcode == Opcode::kFcvtzs, bits, rmode)
                    : xlt_fp_to_fixed(read_fp(op(insn, 1)), prec,
                                      insn.opcode == Opcode::kFcvtzs, bits, fbits);
            write_fp(op(insn, 0), res);
            return true;
        }
        if (insn.vec_lanes) {
            uint64_t dlo, dhi;
            const uint32_t vop = (rmode << 2) | (insn.opcode == Opcode::kFcvtzs ? 2u : 3u);
            xlt_vec_fixed_conv(vop, insn.access_width,
                               vec_is_64(op(insn, 0).vas) ? 1u : 0u, fbits,
                               regs->v[op(insn, 1).vec].lo, regs->v[op(insn, 1).vec].hi,
                               &dlo, &dhi);
            regs->v[op(insn, 0).vec].lo = dlo;
            regs->v[op(insn, 0).vec].hi = dhi;
            return true;
        }
        if ((n != 2 && n != 3) || op(insn, 0).kind != OperandKind::kReg ||
            op(insn, 1).kind != OperandKind::kVec)
            return false;
        const uint64_t res =
            rmode != 0
                ? xlt_fp_to_int_rmode(read_fp(op(insn, 1)), fp_prec(op(insn, 1).vec_width),
                                      insn.opcode == Opcode::kFcvtzs, op(insn, 0).reg.width, rmode)
                : xlt_fp_to_fixed(read_fp(op(insn, 1)), fp_prec(op(insn, 1).vec_width),
                                  insn.opcode == Opcode::kFcvtzs, op(insn, 0).reg.width, fbits);
        write_reg(op(insn, 0).reg, res);
        return true;
    }
    case Opcode::kFcvt: {
        if (n != 2 || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kVec)
            return false;
        if (insn.vec_lanes) {
            if (op(insn, 0).vec_width == 4 && op(insn, 1).vec_width == 8) {
                const uint64_t slo = regs->v[op(insn, 1).vec].lo;
                const uint64_t shi = regs->v[op(insn, 1).vec].hi;
                const uint64_t r0 =
                    xlt_fp_convert(slo, 1, 0, static_cast<uint32_t>(fpcr)) & 0xffffffffull;
                const uint64_t r1 =
                    xlt_fp_convert(shi, 1, 0, static_cast<uint32_t>(fpcr)) & 0xffffffffull;
                const uint64_t packed = r0 | (r1 << 32);
                if (insn.vec_upper) {
                    regs->v[op(insn, 0).vec].hi = packed;
                } else {
                    regs->v[op(insn, 0).vec].lo = packed;
                    regs->v[op(insn, 0).vec].hi = 0;
                }
                return true;
            }
            if (op(insn, 0).vec_width == 2 && op(insn, 1).vec_width == 4) {
                /* FCVTN/FCVTN2 Vd.4H/8H, Vn.4S */
                const uint64_t slo = regs->v[op(insn, 1).vec].lo;
                const uint64_t shi = regs->v[op(insn, 1).vec].hi;
                const uint32_t f = static_cast<uint32_t>(fpcr);
                const uint64_t h0 = xlt_fp_convert(slo & 0xffffffffull, 0, 2, f) & 0xffffull;
                const uint64_t h1 = xlt_fp_convert((slo >> 32) & 0xffffffffull, 0, 2, f) & 0xffffull;
                const uint64_t h2 = xlt_fp_convert(shi & 0xffffffffull, 0, 2, f) & 0xffffull;
                const uint64_t h3 = xlt_fp_convert((shi >> 32) & 0xffffffffull, 0, 2, f) & 0xffffull;
                const uint64_t packed = h0 | (h1 << 16) | (h2 << 32) | (h3 << 48);
                if (insn.vec_upper) {
                    regs->v[op(insn, 0).vec].hi = packed;
                } else {
                    regs->v[op(insn, 0).vec].lo = packed;
                    regs->v[op(insn, 0).vec].hi = 0;
                }
                return true;
            }
            if (op(insn, 0).vec_width == 4 && op(insn, 1).vec_width == 2) {
                /* FCVTL/FCVTL2 Vd.4S, Vn.4H/8H */
                const uint64_t src =
                    insn.vec_upper ? regs->v[op(insn, 1).vec].hi : regs->v[op(insn, 1).vec].lo;
                const uint32_t f = static_cast<uint32_t>(fpcr);
                const uint64_t s0 = xlt_fp_convert(src & 0xffffull, 2, 0, f) & 0xffffffffull;
                const uint64_t s1 = xlt_fp_convert((src >> 16) & 0xffffull, 2, 0, f) & 0xffffffffull;
                const uint64_t s2 = xlt_fp_convert((src >> 32) & 0xffffull, 2, 0, f) & 0xffffffffull;
                const uint64_t s3 = xlt_fp_convert((src >> 48) & 0xffffull, 2, 0, f) & 0xffffffffull;
                regs->v[op(insn, 0).vec].lo = s0 | (s1 << 32);
                regs->v[op(insn, 0).vec].hi = s2 | (s3 << 32);
                return true;
            }
            const uint64_t src =
                insn.vec_upper ? regs->v[op(insn, 1).vec].hi : regs->v[op(insn, 1).vec].lo;
            const uint64_t d0 =
                xlt_fp_convert(src & 0xffffffffull, 0, 1, static_cast<uint32_t>(fpcr));
            const uint64_t d1 =
                xlt_fp_convert((src >> 32) & 0xffffffffull, 0, 1, static_cast<uint32_t>(fpcr));
            regs->v[op(insn, 0).vec].lo = d0;
            regs->v[op(insn, 0).vec].hi = d1;
            return true;
        }
        write_fp(op(insn, 0),
                 xlt_fp_convert(read_fp(op(insn, 1)), fp_prec(op(insn, 1).vec_width),
                                fp_prec(op(insn, 0).vec_width), static_cast<uint32_t>(fpcr)));
        return true;
    }
    case Opcode::kFadd:
    case Opcode::kFsub:
    case Opcode::kFmul:
    case Opcode::kFdiv:
        if (insn.vec_lanes) {
            const uint32_t op_id = insn.opcode == Opcode::kFadd   ? 0
                                   : insn.opcode == Opcode::kFsub ? 1
                                   : insn.opcode == Opcode::kFmul ? 2
                                                                  : 3;
            uint64_t dlo, dhi;
            xlt_vec_fp_binop(op_id, insn.access_width, regs->v[op(insn, 1).vec].lo,
                             regs->v[op(insn, 1).vec].hi, regs->v[op(insn, 2).vec].lo,
                             regs->v[op(insn, 2).vec].hi, static_cast<uint32_t>(fpcr), &dlo, &dhi);
            regs->v[op(insn, 0).vec].lo = dlo;
            regs->v[op(insn, 0).vec].hi = vec_is_64(op(insn, 0).vas) ? 0ull : dhi;
            return true;
        }
    case Opcode::kFmin:
    case Opcode::kFmax:
    case Opcode::kFminnm:
    case Opcode::kFmaxnm: {
        if (n != 3 || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kVec || op(insn, 2).kind != OperandKind::kVec)
            return false;
        if (insn.opcode == Opcode::kFmin || insn.opcode == Opcode::kFmax ||
            insn.opcode == Opcode::kFminnm || insn.opcode == Opcode::kFmaxnm) {
            const uint32_t mmop = insn.opcode == Opcode::kFmin    ? 0u
                                  : insn.opcode == Opcode::kFmax  ? 1u
                                  : insn.opcode == Opcode::kFminnm ? 2u
                                                                   : 3u;
            write_fp(op(insn, 0),
                     xlt_fp_minmax(mmop, read_fp(op(insn, 1)), read_fp(op(insn, 2)),
                                   fp_prec(op(insn, 0).vec_width), static_cast<uint32_t>(fpcr)));
            return true;
        }
        uint32_t fop = insn.opcode == Opcode::kFadd   ? 0
                       : insn.opcode == Opcode::kFsub ? 1
                       : insn.opcode == Opcode::kFmul ? 2
                                                      : 3;
        write_fp(op(insn, 0),
                 xlt_fp_binary(fop, read_fp(op(insn, 1)), read_fp(op(insn, 2)),
                               fp_prec(op(insn, 0).vec_width), static_cast<uint32_t>(fpcr)));
        return true;
    }
    case Opcode::kFnmul: {
        if (n != 3 || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kVec || op(insn, 2).kind != OperandKind::kVec)
            return false;
        const uint32_t prec = fp_prec(op(insn, 0).vec_width);
        const uint32_t f = static_cast<uint32_t>(fpcr);
        const uint64_t prod = xlt_fp_binary(2, read_fp(op(insn, 1)), read_fp(op(insn, 2)), prec, f);
        write_fp(op(insn, 0), xlt_fp_unary(5, prod, prec, f));
        return true;
    }
    case Opcode::kFmadd:
    case Opcode::kFmsub:
    case Opcode::kFnmadd:
    case Opcode::kFnmsub: {
        /* ARM64 FP 4-register form (single rounding):
         *   FMADD  d,n,m,a:  +a + (+n)*m   (op 0)
         *   FMSUB  d,n,m,a:  +a + (-n)*m   (op 1)
         *   FNMADD d,n,m,a:  -a + (-n)*m   (op 2)
         *   FNMSUB d,n,m,a:  -a + (+n)*m   (op 3) */
        if (n != 4 || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kVec || op(insn, 2).kind != OperandKind::kVec ||
            op(insn, 3).kind != OperandKind::kVec)
            return false;
        const uint32_t prec = fp_prec(op(insn, 0).vec_width);
        const uint32_t fma_op = insn.opcode == Opcode::kFmadd   ? 0u
                                : insn.opcode == Opcode::kFmsub ? 1u
                                : insn.opcode == Opcode::kFnmadd ? 2u
                                                                 : 3u;
        const uint32_t f = static_cast<uint32_t>(fpcr);
        const uint64_t res = xlt_fp_fma(read_fp(op(insn, 1)), read_fp(op(insn, 2)),
                                        read_fp(op(insn, 3)), prec, fma_op, f);
        write_fp(op(insn, 0), res);
        return true;
    }
    case Opcode::kFabs:
    case Opcode::kFneg:
    case Opcode::kFsqrt:
    case Opcode::kFrinta:
    case Opcode::kFrintn:
    case Opcode::kFrintp:
    case Opcode::kFrintm:
    case Opcode::kFrintz:
    case Opcode::kFrintx:
    case Opcode::kFrinti:
    case Opcode::kFrint32z:
    case Opcode::kFrint32x:
    case Opcode::kFrint64z:
    case Opcode::kFrint64x: {
        if (n != 2 || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kVec)
            return false;
        const bool is_round = insn.opcode >= Opcode::kFrinta && insn.opcode <= Opcode::kFrint64x;
        const uint32_t rop = insn.opcode == Opcode::kFrinta     ? 0
                             : insn.opcode == Opcode::kFrintn   ? 1
                             : insn.opcode == Opcode::kFrintp   ? 2
                             : insn.opcode == Opcode::kFrintm   ? 3
                             : insn.opcode == Opcode::kFrintz   ? 4
                             : insn.opcode == Opcode::kFrint32z ? 6
                             : insn.opcode == Opcode::kFrint32x ? 7
                             : insn.opcode == Opcode::kFrint64z ? 8
                             : insn.opcode == Opcode::kFrint64x ? 9
                                                                : 5;
        if (!insn.vec_lanes && is_round) {
            write_fp(op(insn, 0),
                     xlt_fp_round(rop, read_fp(op(insn, 1)), fp_prec(op(insn, 0).vec_width),
                                  static_cast<uint32_t>(fpcr)));
            return true;
        }
        if (insn.vec_lanes) {
            /* Whole-vector SIMD 2-reg misc: fabs/fneg are bit ops on every lane;
             * fsqrt/frint run the scalar helper once per lane. */
            const uint8_t eb = op(insn, 0).vec_width;
            const bool is64 = vec_is_64(op(insn, 0).vas);
            auto &src = regs->v[op(insn, 1).vec];
            auto &v = regs->v[op(insn, 0).vec];
            if (insn.opcode == Opcode::kFabs || insn.opcode == Opcode::kFneg) {
                const uint64_t mask = eb == 8   ? 0x8000000000000000ULL
                                      : eb == 2 ? 0x8000800080008000ULL
                                                : 0x8000000080000000ULL;
                const uint64_t slo = src.lo, shi = src.hi;
                if (insn.opcode == Opcode::kFneg) {
                    v.lo = slo ^ mask;
                    v.hi = is64 ? 0ull : (shi ^ mask);
                } else {
                    v.lo = slo & ~mask;
                    v.hi = is64 ? 0ull : (shi & ~mask);
                }
            } else {
                const uint32_t prec = fp_prec(eb);
                auto lane = [&](uint64_t x) -> uint64_t {
                    if (is_round)
                        return xlt_fp_round(rop, x, prec, static_cast<uint32_t>(fpcr));
                    return xlt_fp_unary(6, x, prec, static_cast<uint32_t>(fpcr));
                };
                const uint64_t slo = src.lo, shi = src.hi;
                if (eb == 8) {
                    v.lo = lane(slo);
                    v.hi = is64 ? 0ull : lane(shi);
                } else if (eb == 2) {
                    auto four = [&](uint64_t x) -> uint64_t {
                        uint64_t res = 0;
                        for (unsigned i = 0; i < 4; ++i)
                            res |= (lane((x >> (i * 16)) & 0xffffULL) & 0xffffULL) << (i * 16);
                        return res;
                    };
                    v.lo = four(slo);
                    v.hi = is64 ? 0ull : four(shi);
                } else {
                    const uint64_t m32 = 0xffffffffULL;
                    auto two = [&](uint64_t x) -> uint64_t {
                        return (lane(x & m32) & m32) | ((lane((x >> 32) & m32) & m32) << 32);
                    };
                    v.lo = two(slo);
                    v.hi = is64 ? 0ull : two(shi);
                }
            }
            return true;
        }
        uint32_t fop = insn.opcode == Opcode::kFabs ? 4 : insn.opcode == Opcode::kFneg ? 5 : 6;
        write_fp(op(insn, 0), xlt_fp_unary(fop, read_fp(op(insn, 1)), fp_prec(op(insn, 0).vec_width),
                                           static_cast<uint32_t>(fpcr)));
        return true;
    }
    case Opcode::kFjcvtzs: {
        const uint64_t packed = xlt_fp_fjcvtzs(read_fp(op(insn, 1)));
        write_reg(op(insn, 0).reg, packed & 0xffffffffull);
        regs->nzcv = ((packed >> 32) & 1ull) ? 0x40000000u : 0u;
        return true;
    }
    case Opcode::kCfinv:
        regs->nzcv ^= (1u << 29);
        return true;
    case Opcode::kAxflag: {
        const uint32_t z = (regs->nzcv >> 30) & 1u;
        const uint32_t c = (regs->nzcv >> 29) & 1u;
        const uint32_t v = (regs->nzcv >> 28) & 1u;
        regs->nzcv = ((z | v) << 30) | ((c & (v ^ 1u)) << 29);
        return true;
    }
    case Opcode::kXaflag: {
        const uint32_t z = (regs->nzcv >> 30) & 1u;
        const uint32_t c = (regs->nzcv >> 29) & 1u;
        const uint32_t nn = (c ^ 1u) & (z ^ 1u);
        const uint32_t nz = z & c;
        const uint32_t nc = c | z;
        const uint32_t nv = (c ^ 1u) & z;
        regs->nzcv = (nn << 31) | (nz << 30) | (nc << 29) | (nv << 28);
        return true;
    }
    case Opcode::kSetf8:
    case Opcode::kSetf16: {
        const unsigned msb = insn.opcode == Opcode::kSetf16 ? 15u : 7u;
        const uint64_t val = read(0);
        const uint32_t nbit = static_cast<uint32_t>((val >> msb) & 1u);
        const uint32_t zbit = (val & ((1ull << (msb + 1u)) - 1ull)) == 0 ? 1u : 0u;
        const uint32_t vbit = static_cast<uint32_t>(((val >> (msb + 1u)) ^ (val >> msb)) & 1u);
        const uint32_t cbit = (regs->nzcv >> 29) & 1u;
        regs->nzcv = (nbit << 31) | (zbit << 30) | (cbit << 29) | (vbit << 28);
        return true;
    }
    case Opcode::kRmif: {
        const uint64_t val = read(0);
        const unsigned rot = static_cast<unsigned>(op(insn, 1).imm) & 63u;
        const uint32_t mask = static_cast<uint32_t>(op(insn, 2).imm) & 0xfu;
        const uint64_t r = rot == 0 ? val : ((val >> rot) | (val << (64u - rot)));
        const uint32_t bits = static_cast<uint32_t>(r & 0xfu);
        regs->nzcv = (regs->nzcv & ~(mask << 28)) | ((bits & mask) << 28);
        return true;
    }
    case Opcode::kFcmp:
    case Opcode::kFcmpe: {
        if (n != 2 || op(insn, 0).kind != OperandKind::kVec ||
            (op(insn, 1).kind != OperandKind::kVec && op(insn, 1).kind != OperandKind::kImm))
            return false;
        const uint64_t rhs =
            op(insn, 1).kind == OperandKind::kImm ? 0ULL : read_fp(op(insn, 1));
        const uint64_t flags =
            xlt_fp_compare(read_fp(op(insn, 0)), rhs, fp_prec(op(insn, 0).vec_width));
        set_flags((flags & 8u) != 0, (flags & 4u) != 0, (flags & 2u) != 0, (flags & 1u) != 0);
        return true;
    }
    case Opcode::kFccmp:
    case Opcode::kFccmpe: {
        if (n != 3 || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kVec || op(insn, 2).kind != OperandKind::kImm)
            return false;
        if (condition(insn.cond)) {
            const uint64_t flags = xlt_fp_compare(read_fp(op(insn, 0)), read_fp(op(insn, 1)),
                                                  fp_prec(op(insn, 0).vec_width));
            set_flags((flags & 8u) != 0, (flags & 4u) != 0, (flags & 2u) != 0, (flags & 1u) != 0);
        } else {
            regs->nzcv = static_cast<uint32_t>(op(insn, 2).imm & 0xfu) << 28;
        }
        return true;
    }
    case Opcode::kFcsel: {
        if (n != 3 || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kVec || op(insn, 2).kind != OperandKind::kVec)
            return false;
        write_fp(op(insn, 0), condition(insn.cond) ? read_fp(op(insn, 1)) : read_fp(op(insn, 2)));
        return true;
    }
    case Opcode::kIns: {
        if (n != 2 || op(insn, 0).kind != OperandKind::kVec || op(insn, 0).vec_index < 0)
            return false;
        const unsigned width = op(insn, 0).vec_width;
        if (width == 0 || width > 8)
            return false;
        const unsigned lanes = 8 / width;
        uint64_t src = 0;
        if (op(insn, 1).kind == OperandKind::kVec) {
            if (op(insn, 1).vec_index < 0 || op(insn, 1).vec_width != width)
                return false;
            src = static_cast<unsigned>(op(insn, 1).vec_index) < lanes ? regs->v[op(insn, 1).vec].lo
                                                : regs->v[op(insn, 1).vec].hi;
            src >>= (op(insn, 1).vec_index % lanes) * width * 8;
        } else if (op(insn, 1).kind == OperandKind::kReg) {
            src = read(1);
        } else {
            return false;
        }
        const uint64_t mask = width == 8 ? ~0ull : ((1ull << (width * 8)) - 1ull);
        uint64_t &dst = static_cast<unsigned>(op(insn, 0).vec_index) < lanes ? regs->v[op(insn, 0).vec].lo
                                                      : regs->v[op(insn, 0).vec].hi;
        const unsigned shift = (op(insn, 0).vec_index % lanes) * width * 8;
        dst = (dst & ~(mask << shift)) | ((src & mask) << shift);
        return true;
    }
    case Opcode::kUmov:
    case Opcode::kSmov: {
        if (n != 2 || op(insn, 0).kind != OperandKind::kReg ||
            op(insn, 1).kind != OperandKind::kVec || op(insn, 1).vec_index < 0)
            return false;
        const unsigned width = op(insn, 1).vec_width;
        if (width == 0 || width > 8)
            return false;
        const unsigned lanes = 8 / width;
        uint64_t v = static_cast<unsigned>(op(insn, 1).vec_index) < lanes ? regs->v[op(insn, 1).vec].lo
                                                   : regs->v[op(insn, 1).vec].hi;
        v >>= (op(insn, 1).vec_index % lanes) * width * 8;
        const unsigned bits = width * 8;
        if (insn.opcode == Opcode::kSmov) {
            if (bits < 64) {
                const int64_t mask = 1ll << (bits - 1);
                v &= (1ull << bits) - 1;
                v = (v ^ static_cast<uint64_t>(mask)) - static_cast<uint64_t>(mask);
            }
        } else {
            v &= bits == 64 ? ~0ull : ((1ull << bits) - 1);
        }
        write_reg(op(insn, 0).reg, v);
        return true;
    }
    case Opcode::kDup: {
        if (insn.vec_op == 1) {
            if (n != 2 || op(insn, 0).kind != OperandKind::kVec ||
                op(insn, 1).kind != OperandKind::kVec || op(insn, 1).vec_index < 0)
                return false;
            VecReg a = regs->v[op(insn, 1).vec], d{};
            xlt_vec_dup_elem(insn.access_width, insn.access_count,
                             static_cast<unsigned>(op(insn, 1).vec_index), a.lo, a.hi,
                             &d.lo, &d.hi);
            regs->v[op(insn, 0).vec] = d;
            return true;
        }
        const unsigned eb = insn.access_width;
        const unsigned lanes = insn.access_count;
        if (eb == 0 || lanes == 0 || lanes * eb > 16)
            return false;
        const uint64_t mask = eb == 8 ? ~0ull : ((1ull << (eb * 8)) - 1ull);
        uint64_t v = read(1) & mask;
        if (eb == 1) {
            v *= 0x0101010101010101ull;
        } else if (eb == 2) {
            v |= v << 16;
            v |= v << 32;
        } else if (eb == 4) {
            v |= v << 32;
        }
        VecReg &dst = regs->v[op(insn, 0).vec];
        dst.lo = v;
        dst.hi = lanes * eb > 8 ? v : 0;
        return true;
    }
    case Opcode::kVecMov:
        if (n != 2 || !is_reg(insn, 0) || !is_vec(insn, 1))
            return false;
        write_reg(op(insn, 0).reg, regs->v[op(insn, 1).vec].lo);
        return true;

    case Opcode::kVecMovi:
    case Opcode::kVecMvni:
        if (n != 2 || !is_vec(insn, 0) || op(insn, 1).kind != OperandKind::kImm)
            return false;
        {
            VecReg &dst = regs->v[op(insn, 0).vec];
            xlt_vec_movi_imm(&dst.lo, &dst.hi, op(insn, 1).imm, insn.access_width,
                             insn.access_count);
        }
        return true;
    case Opcode::kVecFmovImm:
        if (n != 2 || !is_vec(insn, 0) || op(insn, 1).kind != OperandKind::kImm)
            return false;
        {
            VecReg &dst = regs->v[op(insn, 0).vec];
            xlt_vec_fmov_imm(&dst.lo, &dst.hi, op(insn, 1).imm, insn.access_width,
                             insn.access_count);
        }
        return true;
    case Opcode::kVecBicImm:
        if (n != 2 || !is_vec(insn, 0) || op(insn, 1).kind != OperandKind::kImm)
            return false;
        {
            VecReg &dst = regs->v[op(insn, 0).vec];
            xlt_vec_bic_imm(&dst.lo, &dst.hi, dst.lo, dst.hi, op(insn, 1).imm,
                            insn.access_width, insn.access_count, op(insn, 1).shift_amount);
        }
        return true;
    case Opcode::kVecCopy:
        if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        regs->v[op(insn, 0).vec] = regs->v[op(insn, 1).vec];
        return true;
    case Opcode::kVecAnd:
    case Opcode::kVecOrr:
    case Opcode::kVecEor:
    case Opcode::kVecBic:
    case Opcode::kVecOrn: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        unsigned opv = 0;
        if (insn.opcode == Opcode::kVecOrr) opv = 1;
        else if (insn.opcode == Opcode::kVecEor) opv = 2;
        else if (insn.opcode == Opcode::kVecBic) opv = 3;
        else if (insn.opcode == Opcode::kVecOrn) opv = 4;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec];
        VecReg d{};
        xlt_vec_logic(opv, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi);
        if (insn.access_width == 8)
            d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecOrrImm: {
        if (n != 2 || !is_vec(insn, 0) || op(insn, 1).kind != OperandKind::kImm)
            return false;
        VecReg a = regs->v[op(insn, 0).vec], d{};
        xlt_vec_orr_imm(&d.lo, &d.hi, a.lo, a.hi, op(insn, 1).imm, insn.access_width,
                        insn.access_count, op(insn, 1).shift_amount);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecMul: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        const unsigned eb = op(insn, 0).vas != 0 ? vec_elem_size(op(insn, 0).vas) : insn.access_width;
        const unsigned lanes = insn.access_count;
        const int elem = (op(insn, 2).vec_index >= 0 && op(insn, 2).vas == 0) ? op(insn, 2).vec_index : -1;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], old = regs->v[op(insn, 0).vec], d{};
        xlt_vec_mul(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, old.lo, old.hi, eb, lanes, elem);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecMulWide: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        const bool scalar = op(insn, 0).vas == 0;
        const unsigned deb = scalar ? op(insn, 0).vec_width : vec_elem_size(op(insn, 0).vas);
        const unsigned seb = scalar ? op(insn, 1).vec_width : vec_elem_size(op(insn, 1).vas);
        const unsigned lanes = scalar ? 1u : (16u / deb);
        const unsigned so = (!scalar && insn.vec_upper) ? (16u / seb) / 2u : 0u;
        const int elem = op(insn, 2).vec_index >= 0 ? op(insn, 2).vec_index : -1;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], old = regs->v[op(insn, 0).vec], d{};
        xlt_vec_mul_wide(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, old.lo, old.hi,
                         deb, seb, lanes, 0, so, elem);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecWideAddSub: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        const unsigned deb = vec_elem_size(op(insn, 0).vas), seb = vec_elem_size(op(insn, 2).vas);
        const unsigned lanes = 16 / deb, so = insn.vec_upper ? (16 / seb) / 2 : 0;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d{};
        xlt_vec_wide_addsub(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, deb, seb, lanes, 0, so);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecWidenShift: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || op(insn, 2).kind != OperandKind::kImm)
            return false;
        const unsigned deb = vec_elem_size(op(insn, 0).vas), seb = vec_elem_size(op(insn, 1).vas);
        const unsigned lanes = 16 / deb, so = insn.vec_upper ? (16 / seb) / 2 : 0;
        VecReg a = regs->v[op(insn, 1).vec], d{};
        xlt_vec_widen_shift(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, deb, seb, lanes, 0, so,
                            static_cast<unsigned>(op(insn, 2).imm));
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecNarrow: {
        if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        const unsigned deb = vec_elem_size(op(insn, 0).vas), seb = vec_elem_size(op(insn, 1).vas);
        const unsigned lanes = 16 / seb, doff = insn.vec_upper ? (16 / deb) / 2 : 0;
        VecReg a = regs->v[op(insn, 1).vec], d = regs->v[op(insn, 0).vec];
        xlt_vec_narrow(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, d.lo, d.hi, deb, seb, lanes, doff);
        if (vec_is_64(op(insn, 0).vas)) d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecAddhn: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        const unsigned deb = vec_elem_size(op(insn, 0).vas), seb = vec_elem_size(op(insn, 1).vas);
        const unsigned lanes = 16 / seb, doff = insn.vec_upper ? (16 / deb) / 2 : 0;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d = regs->v[op(insn, 0).vec];
        xlt_vec_addhn(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, d.lo, d.hi, deb, seb, lanes, doff);
        if (vec_is_64(op(insn, 0).vas)) d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecShiftImm: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || op(insn, 2).kind != OperandKind::kImm)
            return false;
        const unsigned deb = vec_elem_size(op(insn, 0).vas), seb = vec_elem_size(op(insn, 1).vas);
        const bool narrow = seb > deb;
        const unsigned lanes = narrow ? 16 / seb : 16 / deb;
        const unsigned doff = (narrow && insn.vec_upper) ? (16 / deb) / 2 : 0;
        VecReg a = regs->v[op(insn, 1).vec], old = regs->v[op(insn, 0).vec], d = old;
        xlt_vec_shift_imm(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, old.lo, old.hi, deb, seb, lanes,
                          doff, static_cast<unsigned>(op(insn, 2).imm));
        if (vec_is_64(op(insn, 0).vas)) d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecShiftReg: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        const unsigned eb = vec_elem_size(op(insn, 0).vas);
        const unsigned lanes = (vec_is_64(op(insn, 0).vas) ? 8u : 16u) / eb;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d{};
        xlt_vec_shift_reg(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, eb, lanes);
        if (vec_is_64(op(insn, 0).vas)) d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecSat: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        const bool scalar = op(insn, 0).vas == 0 && insn.access_count == 1;
        const unsigned eb = scalar ? insn.access_width : vec_elem_size(op(insn, 0).vas);
        const unsigned lanes = scalar ? 1u : (vec_is_64(op(insn, 0).vas) ? 8u : 16u) / eb;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d{};
        xlt_vec_sat(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, eb, lanes);
        if (scalar || vec_is_64(op(insn, 0).vas)) d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecTbl: {
        if (n < 3 || n > 6 || !is_vec(insn, 0))
            return false;
        for (unsigned i = 1; i < n; ++i) {
            if (!is_vec(insn, i))
                return false;
        }
        uint64_t tlo[4] = {0, 0, 0, 0}, thi[4] = {0, 0, 0, 0};
        const unsigned count = n - 2;
        for (unsigned k = 0; k < count && k < 4; ++k) {
            tlo[k] = regs->v[op(insn, 1 + k).vec].lo;
            thi[k] = regs->v[op(insn, 1 + k).vec].hi;
        }
        const unsigned width = insn.access_width != 0 ? insn.access_width : 16;
        VecReg idx = regs->v[op(insn, n - 1).vec], old = regs->v[op(insn, 0).vec], d{};
        xlt_vec_tbl(insn.vec_op, width, count, idx.lo, idx.hi, old.lo, old.hi, tlo[0], thi[0],
                    tlo[1], thi[1], tlo[2], thi[2], tlo[3], thi[3], &d.lo, &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecZip: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d{};
        xlt_vec_zip(insn.vec_op, insn.access_width, insn.access_count, a.lo, a.hi, b.lo, b.hi,
                    &d.lo, &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecFpMinMax: {
        if (n != 3 || op(insn, 0).kind != OperandKind::kVec ||
            op(insn, 1).kind != OperandKind::kVec || op(insn, 2).kind != OperandKind::kVec)
            return false;
        const unsigned rd = op(insn, 0).vec;
        const unsigned rn = op(insn, 1).vec;
        const unsigned rm = op(insn, 2).vec;
        xlt_vec_fp_minmax(insn.vec_op, insn.access_width, insn.access_count, regs->v[rn].lo,
                          regs->v[rn].hi, regs->v[rm].lo, regs->v[rm].hi,
                          static_cast<uint32_t>(fpcr), &regs->v[rd].lo, &regs->v[rd].hi);
        return true;
    }
    case Opcode::kVecFpMul: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        const unsigned rd = op(insn, 0).vec, rn = op(insn, 1).vec, rm = op(insn, 2).vec;
        uint64_t dlo = 0, dhi = 0;
        xlt_vec_fp_mul(insn.vec_op, insn.access_width, insn.access_count, op(insn, 2).vec_index,
                       regs->v[rn].lo, regs->v[rn].hi, regs->v[rm].lo, regs->v[rm].hi,
                       regs->v[rd].lo, regs->v[rd].hi, static_cast<uint32_t>(fpcr), &dlo, &dhi);
        regs->v[rd].lo = dlo;
        regs->v[rd].hi = dhi;
        return true;
    }
    case Opcode::kVecFpCmp: {
        if ((n != 2 && n != 3) || !is_vec(insn, 0) || !is_vec(insn, 1) ||
            (n == 3 && !is_vec(insn, 2)))
            return false;
        const unsigned rd = op(insn, 0).vec, rn = op(insn, 1).vec;
        const uint64_t blo = n == 3 ? regs->v[op(insn, 2).vec].lo : 0ull;
        const uint64_t bhi = n == 3 ? regs->v[op(insn, 2).vec].hi : 0ull;
        uint64_t dlo = 0, dhi = 0;
        xlt_vec_fp_cmp(insn.vec_op, insn.access_width, insn.access_count, n == 2 ? 1u : 0u,
                       regs->v[rn].lo, regs->v[rn].hi, blo, bhi, static_cast<uint32_t>(fpcr),
                       &dlo, &dhi);
        regs->v[rd].lo = dlo;
        regs->v[rd].hi = dhi;
        return true;
    }
    case Opcode::kVecFpPair: {
        if ((n != 2 && n != 3) || !is_vec(insn, 0) || !is_vec(insn, 1) ||
            (n == 3 && !is_vec(insn, 2)))
            return false;
        const unsigned rd = op(insn, 0).vec, rn = op(insn, 1).vec;
        const uint32_t mode = n == 3 ? 0u : (insn.access_count >= 4 ? 2u : 1u);
        const uint64_t blo = n == 3 ? regs->v[op(insn, 2).vec].lo : 0ull;
        const uint64_t bhi = n == 3 ? regs->v[op(insn, 2).vec].hi : 0ull;
        uint64_t dlo = 0, dhi = 0;
        xlt_vec_fp_pair(insn.vec_op, insn.access_width, insn.access_count, mode,
                        regs->v[rn].lo, regs->v[rn].hi, blo, bhi, static_cast<uint32_t>(fpcr),
                        &dlo, &dhi);
        regs->v[rd].lo = dlo;
        regs->v[rd].hi = dhi;
        return true;
    }
    case Opcode::kVecFpRecip: {
        if ((n != 2 && n != 3) || !is_vec(insn, 0) || !is_vec(insn, 1) ||
            (n == 3 && !is_vec(insn, 2)))
            return false;
        const unsigned rd = op(insn, 0).vec, rn = op(insn, 1).vec;
        const uint64_t blo = n == 3 ? regs->v[op(insn, 2).vec].lo : 0ull;
        const uint64_t bhi = n == 3 ? regs->v[op(insn, 2).vec].hi : 0ull;
        uint64_t dlo = 0, dhi = 0;
        xlt_vec_fp_recip(insn.vec_op, insn.access_width, insn.access_count,
                         regs->v[rn].lo, regs->v[rn].hi, blo, bhi, static_cast<uint32_t>(fpcr),
                         &dlo, &dhi);
        regs->v[rd].lo = dlo;
        regs->v[rd].hi = dhi;
        return true;
    }
    case Opcode::kVecRev: {
        if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], d{};
        xlt_vec_rev(insn.vec_op, insn.access_width, insn.access_count * insn.access_width,
                    a.lo, a.hi, &d.lo, &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecReduce: {
        if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], d{};
        xlt_vec_reduce(insn.vec_op, insn.access_width, insn.access_count, a.lo, a.hi, &d.lo,
                       &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecAdalp: {
        if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], d = regs->v[op(insn, 0).vec], o{};
        xlt_vec_adalp(insn.vec_op, insn.access_width, insn.access_count, a.lo, a.hi, d.lo,
                      d.hi, &o.lo, &o.hi);
        regs->v[op(insn, 0).vec] = o;
        return true;
    }
    case Opcode::kVecLdStruct:
    case Opcode::kVecStStruct: {
        const bool load = insn.opcode == Opcode::kVecLdStruct;
        int mem_index = -1;
        unsigned nvec = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (is_vec(insn, i))
                ++nvec;
            else if (is_mem(insn, i))
                mem_index = static_cast<int>(i);
        }
        if (mem_index < 0 || nvec == 0 || nvec > 4)
            return false;
        const uint64_t addr = mem_addr(insn.operands[mem_index]);
        const unsigned eb = insn.access_width, lanes = insn.access_count, s = insn.vec_op;
        const bool replicate = insn.vec_replicate;
        int lane = -1;
        unsigned regidx[4] = {0, 0, 0, 0};
        unsigned nr = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (is_vec(insn, i)) {
                if (nr < 4)
                    regidx[nr++] = op(insn, i).vec;
                if (op(insn, i).vec_index >= 0)
                    lane = op(insn, i).vec_index;
            }
        }
        if (eb == 0 || lanes == 0 || nvec * 16 > 64)
            return false;
        const unsigned bytes = (replicate || lane >= 0) ? nvec * eb : nvec * lanes * eb;
        if (bytes == 0 || bytes > 64)
            return false;
        auto read_bytes = [&](uint64_t a, uint8_t *dst, unsigned nbytes) {
            unsigned off = 0;
            while (off < nbytes) {
                unsigned chunk = 8;
                while (chunk > nbytes - off)
                    chunk >>= 1;
                uint64_t v = 0;
                if (!read_data(a + off, chunk, &v))
                    return false;
                for (unsigned k = 0; k < chunk; ++k)
                    dst[off + k] = static_cast<uint8_t>(v >> (8 * k));
                off += chunk;
            }
            return true;
        };
        auto write_bytes = [&](uint64_t a, const uint8_t *src, unsigned nbytes) {
            unsigned off = 0;
            while (off < nbytes) {
                unsigned chunk = 8;
                while (chunk > nbytes - off)
                    chunk >>= 1;
                uint64_t v = 0;
                for (unsigned k = 0; k < chunk; ++k)
                    v |= static_cast<uint64_t>(src[off + k]) << (8 * k);
                if (!write_data(a + off, chunk, v))
                    return false;
                off += chunk;
            }
            return true;
        };
        uint8_t mbuf[64] = {0}, rbuf[64] = {0};
        if (load) {
            if (lane >= 0) {
                for (unsigned k = 0; k < nvec; ++k) {
                    std::memcpy(rbuf + k * 16, &regs->v[regidx[k]].lo, 8);
                    std::memcpy(rbuf + k * 16 + 8, &regs->v[regidx[k]].hi, 8);
                }
            }
            if (!read_bytes(addr, mbuf, bytes)) {
                *pc_written = true;
                return true;
            }
            xlt_vec_ld_struct(mbuf, rbuf, nvec, s, eb, lanes, replicate ? 1u : 0u, lane);
            for (unsigned k = 0; k < nvec; ++k) {
                std::memcpy(&regs->v[regidx[k]].lo, rbuf + k * 16, 8);
                std::memcpy(&regs->v[regidx[k]].hi, rbuf + k * 16 + 8, 8);
            }
        } else {
            for (unsigned k = 0; k < nvec; ++k) {
                std::memcpy(rbuf + k * 16, &regs->v[regidx[k]].lo, 8);
                std::memcpy(rbuf + k * 16 + 8, &regs->v[regidx[k]].hi, 8);
            }
            xlt_vec_st_struct(mbuf, rbuf, nvec, s, eb, lanes, lane);
            xlt_excl_invalidate(excl_key(addr), bytes);
            if (!write_bytes(addr, mbuf, bytes)) {
                *pc_written = true;
                return true;
            }
        }
        if (insn.operands[mem_index].base.valid() && insn.writeback) {
            const uint64_t next = addr + (insn.post_index ? insn.writeback_disp : 0);
            write_reg(insn.operands[mem_index].base, next);
        }
        return true;
    }
    case Opcode::kVecAdd:
    case Opcode::kVecSub: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        /* AdvSIMD scalar add/sub (vas 0, one element) zero the upper bits of
         * the destination; the scale comes from access_width, not vas. */
        const bool scalar = op(insn, 0).vas == 0 && insn.access_count == 1;
        const unsigned eb = scalar ? insn.access_width : vec_elem_size(op(insn, 0).vas);
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d{};
        uint64_t alo = a.lo, blo = b.lo, ahi = a.hi, bhi = b.hi;
        if (scalar) {
            ahi = bhi = 0;
            if (eb == 4) {
                alo &= 0xffffffffull;
                blo &= 0xffffffffull;
            }
        }
        xlt_vec_arith(insn.opcode == Opcode::kVecAdd ? 0 : 1, &d.lo, &d.hi, alo, ahi,
                      blo, bhi, eb);
        if (scalar || vec_is_64(op(insn, 0).vas))
            d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecNeg:
    case Opcode::kVecAbs: {
        if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], d{};
        xlt_vec_unary(insn.opcode == Opcode::kVecNeg ? 0 : 1, &d.lo, &d.hi, a.lo, a.hi,
                      insn.access_width);
        if (insn.access_width * insn.access_count <= 8u)
            d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecCnt:
    case Opcode::kVecRbit: {
        if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], d{};
        if (insn.opcode == Opcode::kVecCnt)
            xlt_vec_cnt(insn.access_count, a.lo, a.hi, &d.lo, &d.hi);
        else
            xlt_vec_rbit(insn.access_count, a.lo, a.hi, &d.lo, &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecSqUnary: {
        if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], d{};
        xlt_vec_sq_unary(static_cast<int>(insn.vec_op), insn.access_width,
                         insn.access_count, a.lo, a.hi, &d.lo, &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecAbdAba: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec];
        VecReg old = regs->v[op(insn, 0).vec], d{};
        xlt_vec_abd(static_cast<int>(insn.vec_op), insn.access_width, insn.access_count,
                    a.lo, a.hi, b.lo, b.hi, old.lo, old.hi, &d.lo, &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecMinMax:
    case Opcode::kVecMinMaxP: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d{};
        if (insn.opcode == Opcode::kVecMinMaxP)
            xlt_vec_minmaxp(static_cast<int>(insn.vec_op), insn.access_width,
                            insn.access_count, a.lo, a.hi, b.lo, b.hi, &d.lo, &d.hi);
        else
            xlt_vec_minmax(static_cast<int>(insn.vec_op), insn.access_width,
                           insn.access_count, a.lo, a.hi, b.lo, b.hi, &d.lo, &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecPmull: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        const VecReg a = regs->v[op(insn, 1).vec];
        const VecReg b = regs->v[op(insn, 2).vec];
        VecReg d{};
        xlt_vec_pmull(insn.vec_op, insn.access_width, a.lo, a.hi, b.lo, b.hi, &d.lo, &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecCrypto: {
        /* SHA-1/SHA-256 update instructions: two-operand forms carry Vd and a
         * single source vector; three-operand forms carry Vd (state), Vn and the
         * .4S message vector.  Only Vd is written (SHA256H2 reads the pre-round
         * A..D from Vn, exactly as the TCG helper does). */
        const bool two_operand = n == 2;
        if ((!two_operand && n != 3) || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        if (!two_operand && !is_vec(insn, 2))
            return false;
        VecReg a = regs->v[op(insn, 1).vec];
        VecReg b{};
        if (!two_operand)
            b = regs->v[op(insn, 2).vec];
        VecReg d = regs->v[op(insn, 0).vec];
        /* Two-operand forms (sha256su0 reads Vn, sha1h reads Vm) share the source. */
        xlt_vec_crypto(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi,
                       two_operand ? a.lo : b.lo, two_operand ? a.hi : b.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecCrypto4: {
        /* FEAT_SHA3 four-operand forms: Vd = f(Vn, Vm, Va). */
        if (n != 4 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2) ||
            !is_vec(insn, 3))
            return false;
        const VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec],
                     c = regs->v[op(insn, 3).vec];
        VecReg d{};
        xlt_vec_crypto4(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, c.lo, c.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kCrc32: {
        /* FEAT_CRC32: Wd = crc(Wd, Wn, Wm/Xm). */
        if (n != 3 || !is_reg(insn, 0) || !is_reg(insn, 2))
            return false;
        const uint64_t acc = read(1); /* Wn is the accumulator; Wm is the data */
        const uint64_t data = read(2);
        write(0, xlt_crc32(insn.vec_op, acc, data));
        return true;
    }
    case Opcode::kVecAddp: {
        if (insn.vec_op == 1) {
            if (n != 2 || !is_vec(insn, 0) || !is_vec(insn, 1))
                return false;
            VecReg a = regs->v[op(insn, 1).vec], d{};
            xlt_vec_addp_scalar(insn.access_width, a.lo, a.hi, &d.lo, &d.hi);
            regs->v[op(insn, 0).vec] = d;
            return true;
        }
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d{};
        xlt_vec_addp(insn.access_width, insn.access_count, a.lo, a.hi, b.lo, b.hi, &d.lo,
                     &d.hi);
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecCmp: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1))
            return false;
        const bool zero = op(insn, 2).kind == OperandKind::kImm;
        if (!zero && op(insn, 2).kind != OperandKind::kVec)
            return false;
        VecReg a = regs->v[op(insn, 1).vec], b{}, d{};
        if (!zero)
            b = regs->v[op(insn, 2).vec];
        xlt_vec_cmp(insn.vec_op, &d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, insn.access_width,
                    zero ? 1 : 0);
        if (insn.access_width * insn.access_count <= 8u)
            d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecBsl:
    case Opcode::kVecBit:
    case Opcode::kVecBif: {
        if (n != 3 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2))
            return false;
        VecReg old = regs->v[op(insn, 0).vec], vn = regs->v[op(insn, 1).vec];
        VecReg vm = regs->v[op(insn, 2).vec], d{};
        if (insn.opcode == Opcode::kVecBsl)
            xlt_vec_bsl(0, &d.lo, &d.hi, vn.lo, vn.hi, vm.lo, vm.hi, old.lo, old.hi);
        else if (insn.opcode == Opcode::kVecBit)
            xlt_vec_bsl(1, &d.lo, &d.hi, old.lo, old.hi, vn.lo, vn.hi, vm.lo, vm.hi);
        else
            xlt_vec_bsl(2, &d.lo, &d.hi, old.lo, old.hi, vn.lo, vn.hi, vm.lo, vm.hi);
        if (insn.access_width == 8)
            d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }
    case Opcode::kVecExt: {
        if (n != 4 || !is_vec(insn, 0) || !is_vec(insn, 1) || !is_vec(insn, 2) ||
            op(insn, 3).kind != OperandKind::kImm)
            return false;
        VecReg a = regs->v[op(insn, 1).vec], b = regs->v[op(insn, 2).vec], d{};
        const unsigned width = insn.access_width == 8 ? 8 : 16;
        xlt_vec_ext(&d.lo, &d.hi, a.lo, a.hi, b.lo, b.hi, op(insn, 3).imm, width);
        if (width == 8)
            d.hi = 0;
        regs->v[op(insn, 0).vec] = d;
        return true;
    }

    case Opcode::kVecLdrLit: {
        int imm_index = -1;
        for (unsigned i = 1; i < n; i++) {
            if (is_imm(insn, i)) {
                imm_index = static_cast<int>(i);
                break;
            }
        }
        if (imm_index < 0 || !is_vec(insn, 0) || op(insn, 0).vec >= 32)
            return false;
        const uint64_t addr = op(insn, static_cast<unsigned>(imm_index)).imm;
        const unsigned width = insn.access_width != 0 ? insn.access_width : 16;
        uint64_t value = 0, hi = 0;
        if (width == 16) {
            if (!read_data(addr, 8, &value) || !read_data(addr + 8, 8, &hi)) {
                *pc_written = true;
                return true;
            }
        } else if (!read_data(addr, width, &value)) {
            *pc_written = true;
            return true;
        }
        const unsigned v0 = op(insn, 0).vec;
        regs->v[v0].lo = value;
        regs->v[v0].hi = hi;
        return true;
    }
    case Opcode::kVecLd:
    case Opcode::kVecSt: {
        int mem_index = -1;
        for (unsigned i = 0; i < n; i++) {
            if (is_mem(insn, i)) {
                mem_index = static_cast<int>(i);
                break;
            }
        }
        if (mem_index < 0 || !is_vec(insn, 0) || op(insn, 0).vec >= 32)
            return false;
        const Operand &mem = op(insn, static_cast<unsigned>(mem_index));
        uint64_t addr = mem_addr(mem);
        const bool pair = insn.access_count == 2;
        const unsigned width = insn.access_width != 0 ? insn.access_width : 16;
        if (insn.opcode == Opcode::kVecLd) {
            uint64_t value = 0, hi = 0;
            if (width == 16) {
                if (!read_data(addr, 8, &value) || !read_data(addr + 8, 8, &hi)) {
                    *pc_written = true;
                    return true;
                }
            } else if (!read_data(addr, width, &value)) {
                *pc_written = true;
                return true;
            }
            const unsigned v0 = op(insn, 0).vec;
            regs->v[v0].lo = value;
            regs->v[v0].hi = hi;
            if (pair && is_vec(insn, 1)) {
                uint64_t value1 = 0, hi1 = 0;
                const uint64_t addr2 = addr + width;
                if (width == 16) {
                    if (!read_data(addr2, 8, &value1) || !read_data(addr2 + 8, 8, &hi1)) {
                        *pc_written = true;
                        return true;
                    }
                } else if (!read_data(addr2, width, &value1)) {
                    *pc_written = true;
                    return true;
                }
                const unsigned v1 = op(insn, 1).vec;
                regs->v[v1].lo = value1;
                regs->v[v1].hi = hi1;
            }
        } else {
            const unsigned v0 = op(insn, 0).vec;
            xlt_excl_invalidate(excl_key(addr), pair ? width * 2 : width);
            if (width == 16) {
                if (!write_data(addr, 8, regs->v[v0].lo) ||
                    !write_data(addr + 8, 8, regs->v[v0].hi)) {
                    *pc_written = true;
                    return true;
                }
            } else if (!write_data(addr, width, regs->v[v0].lo)) {
                *pc_written = true;
                return true;
            }
            if (pair && is_vec(insn, 1)) {
                const unsigned v1 = op(insn, 1).vec;
                const uint64_t addr2 = addr + width;
                if (width == 16) {
                    if (!write_data(addr2, 8, regs->v[v1].lo) ||
                        !write_data(addr2 + 8, 8, regs->v[v1].hi)) {
                        *pc_written = true;
                        return true;
                    }
                } else if (!write_data(addr2, width, regs->v[v1].lo)) {
                    *pc_written = true;
                    return true;
                }
            }
        }
        if (mem.base.valid() && insn.writeback) {
            const uint64_t next = addr + (insn.post_index ? insn.writeback_disp : 0);
            write_reg(mem.base, next);
            (void)next;
        }
        return true;
    }

    case Opcode::kStzero: {
        int mem_index = -1;
        for (unsigned i = 0; i < n; i++) {
            if (is_mem(insn, i)) {
                mem_index = static_cast<int>(i);
                break;
            }
        }
        if (mem_index < 0)
            return false;
        const uint64_t addr = mem_addr(insn.operands[mem_index]);
        for (unsigned off = 0; off < insn.access_width; off += 8) {
            if (!write_data(addr + off, 8, 0)) {
                *pc_written = true;
                return true;
            }
        }
        return true;
    }
    case Opcode::kLdr:
    case Opcode::kStr:
    case Opcode::kLdrb:
    case Opcode::kStrb:
    case Opcode::kLdrh:
    case Opcode::kStrh:
    case Opcode::kLdrsb:
    case Opcode::kLdrsh:
    case Opcode::kLdrsw:
    case Opcode::kLdp:
    case Opcode::kStp:
    case Opcode::kLdpsw:
    case Opcode::kLdur:
    case Opcode::kStur:
    case Opcode::kLdurb:
    case Opcode::kSturb:
    case Opcode::kLdurh:
    case Opcode::kSturh:
    case Opcode::kLdursb:
    case Opcode::kLdursh:
    case Opcode::kLdursw: {
        const bool load = insn.opcode == Opcode::kLdr || insn.opcode == Opcode::kLdrb ||
                          insn.opcode == Opcode::kLdrh || insn.opcode == Opcode::kLdrsb ||
                          insn.opcode == Opcode::kLdrsh || insn.opcode == Opcode::kLdrsw ||
                          insn.opcode == Opcode::kLdp || insn.opcode == Opcode::kLdpsw ||
                          insn.opcode == Opcode::kLdur || insn.opcode == Opcode::kLdurb ||
                          insn.opcode == Opcode::kLdurh || insn.opcode == Opcode::kLdursb ||
                          insn.opcode == Opcode::kLdursh || insn.opcode == Opcode::kLdursw;
        const bool pair = insn.opcode == Opcode::kLdp || insn.opcode == Opcode::kStp ||
                          insn.opcode == Opcode::kLdpsw || insn.access_count == 2;
        int mem_index = -1;
        for (unsigned i = 0; i < n; i++) {
            if (is_mem(insn, i)) {
                mem_index = static_cast<int>(i);
                break;
            }
        }
        uint64_t addr = 0;
        RegRef base_reg;
        if (mem_index >= 0) {
            const Operand &mem = op(insn, static_cast<unsigned>(mem_index));
            base_reg = mem.base;
            if (insn.pac_auth) {
                const uint64_t authed = pac_authed_target(insn, read_reg(mem.base), insn.pc);
                addr = authed + static_cast<uint64_t>(mem.disp);
            } else {
                addr = mem_addr(mem);
            }
        } else {
            addr = op(insn, n - 1).imm;
        }
        /* 128-bit pair form: ldp/stp qN,qM (the vector operands are not scalar GPRs, so the
         * generic load_one/write_reg path below cannot carry them). */
        if ((insn.opcode == Opcode::kLdp || insn.opcode == Opcode::kStp) && is_vec(insn, 0)) {
            const unsigned vd0 = op(insn, 0).vec;
            const unsigned vd1 = pair ? op(insn, 1).vec : vd0;
            if (load) {
                uint64_t lo = 0, hi = 0;
                if (!read_data(addr, 8, &lo) || !read_data(addr + 8, 8, &hi)) {
                    *pc_written = true;
                    return true;
                }
                regs->v[vd0].lo = lo;
                regs->v[vd0].hi = hi;
                if (pair && vd1 != vd0) {
                    if (!read_data(addr + 16, 8, &lo) || !read_data(addr + 24, 8, &hi)) {
                        *pc_written = true;
                        return true;
                    }
                    regs->v[vd1].lo = lo;
                    regs->v[vd1].hi = hi;
                }
            } else {
                xlt_excl_invalidate(excl_key(addr), pair ? 32 : 16);
                if (!write_data(addr, 8, regs->v[vd0].lo) ||
                    !write_data(addr + 8, 8, regs->v[vd0].hi)) {
                    *pc_written = true;
                    return true;
                }
                if (pair) {
                    if (!write_data(addr + 16, 8, regs->v[vd1].lo) ||
                        !write_data(addr + 24, 8, regs->v[vd1].hi)) {
                        *pc_written = true;
                        return true;
                    }
                }
            }
            if (base_reg.valid() && insn.writeback) {
                const uint64_t next = addr + (insn.post_index ? insn.writeback_disp : 0);
                write_reg(base_reg, next);
            }
            return true;
        }
        unsigned size = insn.access_width;
        if (size == 0)
            size = is_reg(insn, 0) && op(insn, 0).reg.width == 32 ? 4 : 8;
        auto load_one = [&](unsigned reg_index, uint64_t address) -> bool {
            uint64_t value = 0;
            if (!read_data(address, size, &value))
                return false;
            switch (insn.opcode) {
            case Opcode::kLdrsb:
            case Opcode::kLdursb:
                value = sext(value & 0xff, 8);
                break;
            case Opcode::kLdrsh:
            case Opcode::kLdursh:
                value = sext(value & 0xffff, 16);
                break;
            case Opcode::kLdrsw:
            case Opcode::kLdursw:
                value = sext(value & 0xffffffffULL, 32);
                break;
            case Opcode::kLdpsw:
                value = sext(value & 0xffffffffULL, 32);
                break;
            default:
                break;
            }
            write_reg(op(insn, reg_index).reg, value);
            return true;
        };
        if (load) {
            if (!load_one(0, addr)) {
                *pc_written = true;
                return true;
            }
            if (pair && !load_one(1, addr + size)) {
                *pc_written = true;
                return true;
            }
        } else {
            const uint64_t v0 = read(0);
            xlt_excl_invalidate(excl_key(addr), size);
            if (!write_data(addr, size, v0)) {
                *pc_written = true;
                return true;
            }
            if (pair) {
                const uint64_t v1 = read(1);
                xlt_excl_invalidate(excl_key(addr + size), size);
                if (!write_data(addr + size, size, v1)) {
                    *pc_written = true;
                    return true;
                }
            }
        }
        if (base_reg.valid() && insn.writeback) {
            const uint64_t next = addr + (insn.post_index ? insn.writeback_disp : 0);
            write_reg(base_reg, next);
        }
        return true;
    }

    case Opcode::kMrs: {
        const uint32_t reg = op(insn, 1).sysreg;
        if (sysreg_trap_check(reg, 0, insn.pc)) {
            *pc_written = true; /* the exception already redirected regs->pc */
            return true;
        }
        uint64_t value = 0;
        if (!sysreg_read(reg, &value)) {
            if (host != nullptr && host->read_sysreg != nullptr)
                value = host->read_sysreg(host->opaque, reg);
            else
                value = 0;
        }
        write(0, value);
        /* RNDR/RNDRRS report success in NZCV (all zero); the guest checks Z on failure. */
        if (reg == 0xd922u || reg == 0xd923u)
            regs->nzcv = 0;
        return true;
    }
    case Opcode::kMsr: {
        const Operand &first = op(insn, 0);
        if (first.kind == OperandKind::kPstate) {
            pstate_write(first.pstate, op(insn, 1).imm);
            return true;
        }
        const uint32_t reg = first.sysreg;
        if (sysreg_trap_check(reg, 1, insn.pc)) {
            *pc_written = true; /* the exception already redirected regs->pc */
            return true;
        }
        const uint64_t value = is_reg(insn, 1) ? read(1) : op(insn, 1).imm;
        if (!sysreg_write(reg, value) && host != nullptr && host->write_sysreg != nullptr)
            host->write_sysreg(host->opaque, reg, value);
        return true;
    }
    case Opcode::kHlt:
        if (host != nullptr && host->semihost != nullptr)
            host->semihost(host->opaque, regs);
        return true;
    case Opcode::kHvc:
    case Opcode::kSmc: {
        const uint32_t hv_imm = static_cast<uint32_t>(is_imm(insn, 0) ? op(insn, 0).imm : 0);
        static const bool hvc_log = std::getenv("XLT_HVC_LOG") != nullptr;
        if (hvc_log) {
            static unsigned long long hvc_no = 0;
            std::fprintf(stderr,
                         "xlt: HVC #%llu %s imm=0x%04x pc=%016llx el=%u pstate=%08x "
                         "x0=%016llx x1=%016llx x2=%016llx x3=%016llx x4=%016llx x5=%016llx "
                         "x6=%016llx x7=%016llx lr=%016llx\n",
                         hvc_no++, insn.opcode == Opcode::kSmc ? "smc" : "hvc", hv_imm,
                         (unsigned long long)insn.pc, current_el(), (unsigned)pstate,
                         (unsigned long long)regs->x[0], (unsigned long long)regs->x[1],
                         (unsigned long long)regs->x[2], (unsigned long long)regs->x[3],
                         (unsigned long long)regs->x[4], (unsigned long long)regs->x[5],
                         (unsigned long long)regs->x[6], (unsigned long long)regs->x[7],
                         (unsigned long long)regs->x[30]);
        }
        /* M1.5c: one decoder for the JIT and the interpreter: Apple GXF/GENTER immediates,
         * the host conduit and the engine's own PSCI implementation. */
        const int verdict = owner->handle_hypercall(regs, hv_imm, insn.pc,
                                                    insn.opcode == Opcode::kSmc);
        if (verdict < 0) {
            return false;
        }
        *pc_written = true;
        return true;
    }
    case Opcode::kPacga: {
        /* Generic-key PAC: Xd = PACGA(Xn, Xm)<63:32> with the low half zero, matching
         * QEMU helper_pacga() under the apple-gxf (pauth-noop/impdef, zero keys)
         * configuration.  The modifier may be SP (Rm == 11111). */
        if (n != 3)
            return false;
        write(0, xlt_pacga(read(1), read(2)));
        return true;
    }
    case Opcode::kGxfEnter: {
        const uint32_t tag = static_cast<uint32_t>(is_imm(insn, 0) ? op(insn, 0).imm : 0);
        if (!gxf_genter_inband(tag)) {
            if (exc_trace())
                std::fprintf(stderr, "xlt: UNDEFINED genter tag=%u pc=%016llx el=%u\n", tag,
                             (unsigned long long)insn.pc, current_el());
            log_undef_diag("genter", insn.pc, insn.raw, tag);
            take_exception(0x00, 0, insn.pc, 0, false);
        }
        *pc_written = true;
        return true;
    }
    case Opcode::kGxfExit:
        if (!gxf_gexit_inband()) {
            if (exc_trace())
                std::fprintf(stderr, "xlt: UNDEFINED gexit pc=%016llx el=%u\n",
                             (unsigned long long)insn.pc, current_el());
            log_undef_diag("gexit", insn.pc, insn.raw, 0u);
            take_exception(0x00, 0, insn.pc, 0, false);
        }
        *pc_written = true;
        return true;
    case Opcode::kEret:
        eret();
        *pc_written = true;
        return true;
    case Opcode::kAt: {
        /* AT performs a stage-1 translation for the requested regime and reports the
         * result in PAR_EL1; a fault is reported only through PAR and never raises a
         * synchronous exception.  S12E1* are identical to S1E1* here because the
         * engine models no stage-2 translation (HCR_EL2.VM == 0). */
        const unsigned sel = insn.at_op;
        const bool write = (sel & 1u) != 0;
        const bool as_el0 = (sel == 2u || sel == 3u);
        const uint64_t va = read(1);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        WalkExtra extra;
        const bool ok = translate(va, write, false, &pa, &fsc, as_el0 ? 1 : 0, &extra, false);
        if (ok) {
            /* Device and Normal-NC memory is always Outer Shareable in PAR_EL1; the
             * attribute byte comes from the MAIR entry selected by the descriptor. */
            uint32_t sh = extra.sh & 3u;
            if ((extra.attrs & 0xf0u) == 0 || extra.attrs == 0x44u || extra.attrs == 0x40u)
                sh = 2;
            par_el1 = (1ULL << 11) | (pa & ~0xfffULL) | (1ULL << 9) |
                      (static_cast<uint64_t>(extra.attrs) << 56) |
                      (static_cast<uint64_t>(sh) << 7);
        } else {
            par_el1 = (1ULL << 11) | 1ULL | (static_cast<uint64_t>(fsc & 0x3fu) << 1);
        }
        return true;
    }
    case Opcode::kTlbi:
    case Opcode::kDc:
    case Opcode::kIc:
        /* dc zva is architecturally a 64-byte zeroing store; firmware relies on
         * it to clear page tables and pool memory. Other cache maintenance
         * operations are no-ops for the single-vCPU interpreter. */
        if (insn.opcode == Opcode::kDc && (insn.raw & 0xffffffe0u) == 0xd50b7420u) {
            /* Capstone exposes the operation (zva) as operand 0 and the address
             * register as operand 1. Read the register operand, not the SYS
             * immediate, or we zero address zero. */
            int addr_index = -1;
            for (unsigned i = 0; i < n; i++) {
                if (op(insn, i).kind == OperandKind::kReg) {
                    addr_index = static_cast<int>(i);
                    break;
                }
            }
            if (addr_index < 0)
                return false;
            /* DC ZVA operates on the cache line containing the VA (64-byte
             * lines here), not on the unaligned address itself. */
            const uint64_t addr = read(static_cast<unsigned>(addr_index)) & ~63ULL;
            for (unsigned off = 0; off < 64; off += 8) {
                if (!write_data(addr + off, 8, 0)) {
                    *pc_written = true;
                    return true;
                }
            }
        }
        if (insn.opcode == Opcode::kIc) {
            if ((insn.raw & 0xffffffe0u) == 0xd50b7520u) {
                const uint32_t rt = insn.raw & 0x1fu;
                const uint64_t va = rt == 31u ? 0ULL : regs->x[rt];
                (void)ic_ivau_broadcast(va);
            } else {
                (void)ic_iallu();
                if (g_isolated_engines)
                    broadcast_remote_ic_peers();
                else
                    for_each_engine([](P2Engine *e) { (void)e->ic_iallu(); });
            }
        }
        if (insn.opcode == Opcode::kTlbi)
            tlbi_op(insn.raw);
        return true;
    case Opcode::kSvc: {
        const uint32_t imm = static_cast<uint32_t>(is_imm(insn, 0) ? op(insn, 0).imm : 0) & 0xffffu;
        static const bool svc_trace_enabled = std::getenv("XLT_SVC_TRACE") != nullptr;
        if (svc_trace_enabled && current_el() == 0) {
            const uint64_t scno = regs->x[16];
            if (scno == 294u || scno == 536u) {
                svc_trace = true;
                svc_trace_pending = true;
                svc_trace_no = scno;
                svc_trace_x0_in = regs->x[0];
                svc_trace_ttbr0 = ttbr0;
                std::fprintf(stderr,
                             "xlt: SVC-ENTRY svc=0x%llx x0=0x%llx elr=0x%llx ttbr0=0x%llx\n",
                             (unsigned long long)scno, (unsigned long long)regs->x[0],
                             (unsigned long long)(cur_pc + 4), (unsigned long long)ttbr0);
            }
        }
        take_exception(0x15, imm, cur_pc + 4, 0, false);
        *pc_written = true;
        return true;
    }
    case Opcode::kBrk: {
        const uint32_t imm = static_cast<uint32_t>(is_imm(insn, 0) ? op(insn, 0).imm : 0) & 0xffffu;
        take_exception(0x3c, imm, cur_pc + 4, 0, false);
        *pc_written = true;
        return true;
    }

    case Opcode::kUnsupported:
    default:
        return false;
    }
}

} // namespace xlt
