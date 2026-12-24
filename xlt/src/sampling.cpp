// SPDX-License-Identifier: MIT
#include "sampling.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cxxabi.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace xlt
{

extern "C" void xlt_jitmap_dump_hot(const uintptr_t *pcs, size_t n) __attribute__((weak));

bool sampling_enabled = false;
bool sampling_pc_enabled = false;

namespace
{

constexpr size_t kRing = 4096;
constexpr size_t kHot = 4096;

struct Sample {
    uint64_t pc;
    uint64_t total;
    uint8_t el;
    uint8_t spsel;
};

struct Hot {
    uint64_t pc;
    uint32_t count;
};

std::array<Sample, kRing> g_ring{};
std::array<Hot, kHot> g_hot{};
size_t g_ring_pos = 0;
size_t g_ring_count = 0;
uint64_t g_total = 0;
uint64_t g_samples = 0;
uint64_t g_sample_period = 0;
uint64_t g_next_sample = 0;
uint64_t g_hb_ns = 0;
uint64_t g_dump_ns = 60ull * 1000000000ull;
uint64_t g_start_ns = 0;
uint64_t g_last_hb_ns = 0;
uint64_t g_last_dump_ns = 0;
uint64_t g_dxe_base = 0;
uint64_t g_kernel_base = 0;
uint64_t g_hb_checks = 0;
bool g_initialised = false;
bool g_atexit_registered = false;

/* Optional POSIX SIGPROF host profiler (XLT_HOST_PROF=1, 1000 Hz). Works even under
 * kernel.perf_event_paranoid=4 without requiring perf_event_open privileges. */
constexpr size_t kProfCap = 1u << 21;
std::array<uintptr_t, kProfCap> g_prof_pcs{};
std::array<uint32_t, kProfCap> g_prof_tids{};
std::array<uint64_t, kProfCap> g_prof_ts{};
std::atomic<uint64_t> g_prof_total{0};
/* For samples taken inside libc (getenv/strncmp/sched_yield/...), record the caller
 * return address via the frame pointer so hot glibc-internal paths can be attributed. */
constexpr size_t kCallerCap = 1u << 18;
std::array<uintptr_t, kCallerCap> g_caller_ret{};
std::array<uintptr_t, kCallerCap> g_caller_pc{};
std::atomic<uint64_t> g_caller_total{0};
uintptr_t g_libc_lo = 0;
uintptr_t g_libc_hi = 0;
thread_local uintptr_t t_stack_lo = 0;
thread_local uintptr_t t_stack_hi = 0;
bool g_host_prof_active = false;
bool g_hprof_atexit_registered = false;
thread_local bool t_hprof_armed = false;
bool g_hprof_cfg = false;
#if defined(__linux__)
timer_t g_prof_timer{};
bool g_prof_timer_created = false;
#endif
std::atomic<int> g_snap_request{0};
uint64_t g_snap_interval_ns = 0;
uint64_t g_snap_last_ns = 0;

void host_prof_handler(int, siginfo_t *, void *uctx)
{
    uintptr_t pc = 0;
#if defined(__x86_64__)
    if (uctx != nullptr) {
        const auto *uc = static_cast<const ucontext_t *>(uctx);
        pc = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
    }
#elif defined(__aarch64__)
    if (uctx != nullptr) {
        const auto *uc = static_cast<const ucontext_t *>(uctx);
        pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
    }
#else
    (void)uctx;
#endif
    const uint64_t idx = g_prof_total.fetch_add(1, std::memory_order_relaxed);
    g_prof_pcs[static_cast<size_t>(idx & (kProfCap - 1))] = pc;
    g_prof_tids[static_cast<size_t>(idx & (kProfCap - 1))] = static_cast<uint32_t>(syscall(SYS_gettid));
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    g_prof_ts[static_cast<size_t>(idx & (kProfCap - 1))] =
        static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    if (g_snap_interval_ns != 0) {
        const uint64_t now = g_prof_ts[static_cast<size_t>(idx & (kProfCap - 1))];
        if (now - g_snap_last_ns >= g_snap_interval_ns) {
            g_snap_last_ns = now;
            g_snap_request.store(1, std::memory_order_relaxed);
        }
    }
#if defined(__x86_64__)
    if (uctx != nullptr && g_libc_lo != 0 && pc >= g_libc_lo && pc < g_libc_hi) {
        const auto *uc = static_cast<const ucontext_t *>(uctx);
        const uintptr_t rbp = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RBP]);
        if (rbp > 0x10000 && (rbp & 7u) == 0 && t_stack_lo != 0 && rbp >= t_stack_lo + 16 &&
            rbp + 16 <= t_stack_hi) {
            const uint64_t ci = g_caller_total.fetch_add(1, std::memory_order_relaxed);
            if (ci < kCallerCap) {
                g_caller_ret[static_cast<size_t>(ci)] = *reinterpret_cast<const uintptr_t *>(rbp + 8);
                g_caller_pc[static_cast<size_t>(ci)] = pc;
            }
        }
    }
#endif
}

/* Write the raw PC/TID/timestamp/caller/maps files. Returns true when
 * XLT_HOST_PROF_FILE is configured (the symbol-table fallback is skipped). */
bool host_prof_write_files()
{
    const uint64_t total = g_prof_total.load(std::memory_order_relaxed);
    const size_t n = static_cast<size_t>(std::min<uint64_t>(total, kProfCap));
    /* Optional raw PC dump for offline symbolization (addr2line/llvm-symbolizer) when
     * the binary has a .symtab but no .dynsym entries for xlt/LLVM code. */
    if (const char *pcs_file = std::getenv("XLT_HOST_PROF_FILE")) {
        if (pcs_file[0] != '\0') {
            Dl_info self_info{};
            const uintptr_t base = dladdr(reinterpret_cast<void *>(&host_prof_write_files), &self_info) != 0
                                       ? reinterpret_cast<uintptr_t>(self_info.dli_fbase)
                                       : 0;
            if (FILE *of = std::fopen(pcs_file, "wb")) {
                const uint64_t nraw64 = static_cast<uint64_t>(n);
                std::fwrite(&base, sizeof(base), 1, of);
                std::fwrite(&total, sizeof(total), 1, of);
                std::fwrite(&nraw64, sizeof(nraw64), 1, of);
                std::fwrite(g_prof_pcs.data(), sizeof(uintptr_t), n, of);
                std::fwrite(g_prof_tids.data(), sizeof(uint32_t), n, of);
                std::fclose(of);
                std::string ts_file = std::string(pcs_file) + ".ts";
                if (FILE *tf = std::fopen(ts_file.c_str(), "wb")) {
                    const uint64_t tn = static_cast<uint64_t>(n);
                    std::fwrite(&tn, sizeof(tn), 1, tf);
                    std::fwrite(g_prof_ts.data(), sizeof(uint64_t), n, tf);
                    std::fclose(tf);
                }
                std::string caller_file = std::string(pcs_file) + ".callers";
                if (FILE *cf = std::fopen(caller_file.c_str(), "wb")) {
                    const uint64_t ctot = g_caller_total.load(std::memory_order_relaxed);
                    const uint64_t cn = std::min<uint64_t>(ctot, kCallerCap);
                    std::fwrite(&ctot, sizeof(ctot), 1, cf);
                    std::fwrite(&cn, sizeof(cn), 1, cf);
                    for (uint64_t i = 0; i < cn; i++) {
                        const uintptr_t pair[2] = {g_caller_ret[static_cast<size_t>(i)],
                                                   g_caller_pc[static_cast<size_t>(i)]};
                        std::fwrite(pair, sizeof(uintptr_t), 2, cf);
                    }
                    std::fclose(cf);
                }
                std::string maps_file = std::string(pcs_file) + ".maps";
                if (FILE *mf = std::fopen(maps_file.c_str(), "wb")) {
                    if (FILE *in = std::fopen("/proc/self/maps", "rb")) {
                        char buf[8192];
                        size_t got;
                        while ((got = std::fread(buf, 1, sizeof(buf), in)) > 0)
                            std::fwrite(buf, 1, got, mf);
                        std::fclose(in);
                    }
                    std::fclose(mf);
                }
                timespec wall{};
                clock_gettime(CLOCK_REALTIME, &wall);
                std::fprintf(stderr,
                             "XLTHOSTPROF raw_pcs=%zu file=%s base=0x%lx epoch=%llu\n", n, pcs_file,
                             static_cast<unsigned long>(base),
                             static_cast<unsigned long long>(wall.tv_sec));
                if (xlt_jitmap_dump_hot != nullptr)
                    xlt_jitmap_dump_hot(g_prof_pcs.data(), n);
            }
        }
        std::fflush(stderr);
        return true;
    }
    return false;
}

void host_prof_dump()
{
    if (!g_host_prof_active)
        return;
    g_host_prof_active = false;
#if defined(__linux__)
    if (g_prof_timer_created) {
        itimerspec stop{};
        timer_settime(g_prof_timer, 0, &stop, nullptr);
        timer_delete(g_prof_timer);
        g_prof_timer_created = false;
    } else
#endif
    {
        itimerval stop{};
        setitimer(ITIMER_PROF, &stop, nullptr);
    }
    if (host_prof_write_files())
        return;
    const uint64_t total = g_prof_total.load(std::memory_order_relaxed);
    const size_t n = static_cast<size_t>(std::min<uint64_t>(total, kProfCap));
    if (n == 0) {
        std::fprintf(stderr, "XLTHOSTPROF total=0\n");
        std::fflush(stderr);
        return;
    }
    std::unordered_map<std::string, uint64_t> by_sym;
    uint64_t cat_jit = 0, cat_llvm = 0, cat_xlt = 0, cat_other = 0;
    for (size_t i = 0; i < n; i++) {
        const uintptr_t pc = g_prof_pcs[i];
        Dl_info info{};
        std::string name;
        if (pc == 0) {
            name = "[unknown]";
            cat_other++;
        } else if (dladdr(reinterpret_cast<void *>(pc), &info) == 0 || info.dli_fname == nullptr) {
            name = "[JIT-code]";
            cat_jit++;
        } else {
            const char *base = std::strrchr(info.dli_fname, '/');
            base = base != nullptr ? base + 1 : info.dli_fname;
            if (info.dli_sname != nullptr) {
                int st = 0;
                char *dem = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &st);
                if (st == 0 && dem != nullptr) {
                    name = dem;
                    std::free(dem);
                } else {
                    name = info.dli_sname;
                }
            } else {
                name = std::string("[") + base + "+unmapped]";
            }
            if (std::strstr(base, "LLVM") != nullptr || name.rfind("llvm::", 0) == 0) {
                cat_llvm++;
            } else if (name.rfind("xlt::", 0) == 0 || name.rfind("xlt_", 0) == 0) {
                cat_xlt++;
            } else {
                cat_other++;
            }
        }
        by_sym[name]++;
    }
    std::vector<std::pair<std::string, uint64_t>> sorted(by_sym.begin(), by_sym.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const auto &a, const auto &b) { return a.second > b.second; });
    const double dn = static_cast<double>(n);
    std::fprintf(
        stderr,
        "XLTHOSTPROF total=%llu sampled=%zu jit=%.1f%% llvm=%.1f%% xlt=%.1f%% other=%.1f%%\n",
        static_cast<unsigned long long>(total), n, 100.0 * cat_jit / dn, 100.0 * cat_llvm / dn,
        100.0 * cat_xlt / dn, 100.0 * cat_other / dn);
    const size_t top = std::min<size_t>(25, sorted.size());
    for (size_t i = 0; i < top; i++) {
        std::fprintf(stderr, "XLTHOSTPROF rank=%zu pct=%.2f%% samples=%llu sym=%s\n", i + 1,
                     100.0 * static_cast<double>(sorted[i].second) / dn,
                     static_cast<unsigned long long>(sorted[i].second), sorted[i].first.c_str());
    }
    std::fflush(stderr);
}

uint64_t now_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t env_u64(const char *name, uint64_t fallback)
{
    const char *value = std::getenv(name);
    if (value == nullptr || *value == '\0')
        return fallback;
    return std::strtoull(value, nullptr, 0);
}

void record(uint64_t pc, unsigned el, bool spsel)
{
    Sample &sample = g_ring[g_ring_pos];
    sample.pc = pc;
    sample.total = g_total;
    sample.el = static_cast<uint8_t>(el);
    sample.spsel = static_cast<uint8_t>(spsel ? 1 : 0);
    g_ring_pos = (g_ring_pos + 1) % kRing;
    if (g_ring_count < kRing)
        g_ring_count++;
    g_samples++;

    Hot &slot = g_hot[(pc >> 2) & (kHot - 1)];
    if (slot.pc == pc) {
        slot.count++;
    } else if (slot.count == 0) {
        slot.pc = pc;
        slot.count = 1;
    } else {
        slot.pc = pc;
        slot.count = 1;
    }
}

void heartbeat(uint64_t pc, const char *kind)
{
    if ((++g_hb_checks & 255u) != 0)
        return;
    const uint64_t now = now_ns();
    if (g_hb_ns != 0 && now - g_last_hb_ns >= g_hb_ns) {
        const double t = static_cast<double>(now - g_start_ns) / 1e9;
        std::fprintf(stderr, "XLTHB t=%.3f pc=%016llx insns=%llu kind=%s\n", t,
                     static_cast<unsigned long long>(pc), static_cast<unsigned long long>(g_total),
                     kind);
        g_last_hb_ns = now;
    }
    if (now - g_last_dump_ns >= g_dump_ns) {
        sampling_dump();
        g_last_dump_ns = now;
    }
}

long long relative(uint64_t pc, uint64_t base)
{
    if (base == 0)
        return 0;
    return static_cast<long long>(pc - base);
}

} // namespace

void sampling_configure()
{
    const char *hb = std::getenv("XLT_HB");
    const char *period = std::getenv("XLT_PC_SAMPLE");
    g_hb_ns = (hb != nullptr && *hb != '\0') ? env_u64("XLT_HB", 0) * 1000000000ull : 0;
    g_sample_period = (period != nullptr && *period != '\0') ? env_u64("XLT_PC_SAMPLE", 0) : 0;
    g_dxe_base = env_u64("XLT_DXE_BASE", 0);
    g_kernel_base = env_u64("XLT_KERNEL_BASE", 0);

    sampling_pc_enabled = g_sample_period != 0;
    sampling_enabled = g_hb_ns != 0 || sampling_pc_enabled;

    if (!g_initialised) {
        g_initialised = true;
        g_start_ns = now_ns();
        g_last_hb_ns = g_start_ns;
        g_last_dump_ns = g_start_ns;
        g_next_sample = g_sample_period;
    }
    if (sampling_enabled && !g_atexit_registered) {
        g_atexit_registered = true;
        std::atexit(sampling_dump);
    }
    const char *hprof = std::getenv("XLT_HOST_PROF");
    g_hprof_cfg = hprof != nullptr && hprof[0] != '\0' && std::strcmp(hprof, "0") != 0;
    const char *snap = std::getenv("XLT_HOST_PROF_SNAPSHOT_SEC");
    g_snap_interval_ns = (snap != nullptr && *snap != '\0')
                             ? env_u64("XLT_HOST_PROF_SNAPSHOT_SEC", 0) * 1000000000ull
                             : 0;
}

void sampling_maybe_snapshot()
{
    if (!g_host_prof_active || g_snap_request.load(std::memory_order_relaxed) == 0)
        return;
    if (g_snap_request.exchange(0, std::memory_order_relaxed) == 0)
        return;
    host_prof_write_files();
}

void sampling_arm_thread()
{
    if (!g_hprof_cfg || t_hprof_armed)
        return;
    {
        t_hprof_armed = true;
        g_host_prof_active = true;
        struct sigaction sa{};
        sa.sa_sigaction = host_prof_handler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGPROF, &sa, nullptr) == 0) {
            {
                pthread_attr_t attr{};
                if (pthread_getattr_np(pthread_self(), &attr) == 0) {
                    void *stk = nullptr;
                    size_t stksz = 0;
                    if (pthread_attr_getstack(&attr, &stk, &stksz) == 0) {
                        t_stack_lo = reinterpret_cast<uintptr_t>(stk);
                        t_stack_hi = t_stack_lo + stksz;
                    }
                    pthread_attr_destroy(&attr);
                }
            }
            if (g_libc_lo == 0) {
                Dl_info gi{};
                if (dladdr(reinterpret_cast<void *>(&::getenv), &gi) != 0 && gi.dli_saddr != nullptr) {
                    g_libc_lo = reinterpret_cast<uintptr_t>(gi.dli_fbase);
                    g_libc_hi = g_libc_lo + 0x300000; /* covers libc text */
                }
            }
            /* QEMU's qemu_thread_create() masks all signals on worker threads; unblock SIGPROF
             * on the engine/vCPU thread so per-thread profiling signals are delivered here. */
            sigset_t unblock;
            sigemptyset(&unblock);
            sigaddset(&unblock, SIGPROF);
            pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
            bool armed = false;
#if defined(__linux__) && defined(SIGEV_THREAD_ID) && defined(SYS_gettid)
            /* Target the calling engine/vCPU thread directly so QEMU accel profiles
             * xlt-guest rather than QEMU's main-loop ppoll thread. */
            sigevent sev{};
            sev.sigev_notify = SIGEV_THREAD_ID;
            sev.sigev_signo = SIGPROF;
            sev._sigev_un._tid = static_cast<pid_t>(syscall(SYS_gettid));
            if (timer_create(CLOCK_THREAD_CPUTIME_ID, &sev, &g_prof_timer) == 0) {
                itimerspec its{};
                its.it_interval.tv_sec = 0;
                its.it_interval.tv_nsec = 1000000L; /* 1000 Hz */
                its.it_value = its.it_interval;
                if (timer_settime(g_prof_timer, 0, &its, nullptr) == 0) {
                    g_prof_timer_created = true;
                    armed = true;
                } else {
                    timer_delete(g_prof_timer);
                }
            }
#endif
            if (!armed) {
                itimerval it{};
                it.it_interval.tv_sec = 0;
                it.it_interval.tv_usec = 1000; /* 1000 Hz */
                it.it_value = it.it_interval;
                setitimer(ITIMER_PROF, &it, nullptr);
            }
            if (!g_hprof_atexit_registered) {
                g_hprof_atexit_registered = true;
                std::atexit(host_prof_dump);
            }
        } else {
            g_host_prof_active = false;
        }
    }
}

void sampling_init()
{
    sampling_configure();
    sampling_arm_thread();
}

void sampling_p2(uint64_t pc, unsigned el, bool spsel)
{
    g_total++;
    if (g_sample_period != 0 && g_total >= g_next_sample) {
        record(pc, el, spsel);
        g_next_sample += g_sample_period;
    }
    heartbeat(pc, "p2");
}

void sampling_jit(uint64_t pc, uint64_t block_insns)
{
    g_total += block_insns;
    if (g_sample_period != 0 && g_total >= g_next_sample) {
        record(pc, 1, true);
        g_next_sample += g_sample_period;
    }
    heartbeat(pc, "jit");
}

void sampling_dump()
{
    if (!sampling_enabled)
        return;
    const uint64_t now = now_ns();
    std::fprintf(
        stderr, "XLTPCDUMP t=%.3f total=%llu samples=%llu dxe=%016llx kernel=%016llx\n",
        static_cast<double>(now - g_start_ns) / 1e9, static_cast<unsigned long long>(g_total),
        static_cast<unsigned long long>(g_samples), static_cast<unsigned long long>(g_dxe_base),
        static_cast<unsigned long long>(g_kernel_base));

    std::array<Hot, kHot> hot = g_hot;
    std::sort(hot.begin(), hot.end(), [](const Hot &a, const Hot &b) { return a.count > b.count; });
    const size_t top = std::min<size_t>(20, kHot);
    for (size_t i = 0; i < top; i++) {
        if (hot[i].count == 0)
            break;
        std::fprintf(stderr, "XLTPCHOT rank=%zu pc=%016llx count=%u rel_dxe=%lld rel_kernel=%lld\n",
                     i + 1, static_cast<unsigned long long>(hot[i].pc), hot[i].count,
                     relative(hot[i].pc, g_dxe_base), relative(hot[i].pc, g_kernel_base));
    }
    const size_t last = std::min<size_t>(32, g_ring_count);
    for (size_t i = 0; i < last; i++) {
        const size_t index = (g_ring_pos + kRing - last + i) % kRing;
        const Sample &sample = g_ring[index];
        std::fprintf(
            stderr,
            "XLTPCLAST i=%zu pc=%016llx total=%llu el=%u spsel=%u rel_dxe=%lld rel_kernel=%lld\n",
            i, static_cast<unsigned long long>(sample.pc),
            static_cast<unsigned long long>(sample.total), sample.el, sample.spsel,
            relative(sample.pc, g_dxe_base), relative(sample.pc, g_kernel_base));
    }
}

} // namespace xlt
