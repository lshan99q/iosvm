// SPDX-License-Identifier: MIT
/*
 * jit_compile_lock_test.cpp — M1.32bu: per-Jit compile mutex + multi-thread stress.
 *
 * t158/t155: the xlt JIT (one LLVMContext + LLJIT + two TargetMachines per Jit, shared by
 * every vCPU of a LibXlt engine) crashed non-deterministically inside LLVM when several
 * host threads compiled through the same Jit.  Jit's public entry points are now
 * serialized by a per-Jit mutex (jit.cpp), and LibXlt's lazy Jit creation/init publishes
 * the region table under a mutex too (libxlt.cpp).
 *
 * This test drives exactly that shape:
 *   1. Six threads call Jit::get() on one Jit for distinct blocks (concurrent compile).
 *      Every returned block must exist and produce the right result.
 *   2. The same threads race on a small set of shared PCs: all must end up with the same
 *      translated function (loaded_syms dedup) and no call may fail.
 *   3. While compiling, threads also poll the other public Jit entry points
 *      (timing / live_modules / disk_cache_hits / invalidate_page_digests).
 *   4. Four threads concurrently call LibXlt::init() and LibXlt::get() on one engine
 *      (lazy Jit creation + region-table publication race).
 *   5. The same stress runs twice: default (XLT_CRASH_DIAG unset) and with the crash
 *      diagnostic armed (XLT_CRASH_DIAG=1 + xlt_crash_diag_install()); a crash in either
 *      phase fails the test.
 *   6. Four threads Jit::init() four distinct Jit instances at once (LLVM target/command
 *      line global init must stay call_once).
 */
#include "crash_diag.h"
#include "jit.h"
#include "libxlt.h"
#include "xlt.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sys/wait.h>
#include <unistd.h>
#include <string>
#include <thread>
#include <vector>

using namespace xlt;

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 4ULL << 20;
constexpr uint64_t kCode = kRamBase + 0x1000;
constexpr uint64_t kThreadStride = 0x8000; /* 32 KiB of code per compiling thread */
constexpr int kThreads = 6;
constexpr int kIters = 40;
constexpr int kShared = 4;
constexpr uint64_t kSharedCode = kCode + kThreads * kThreadStride;

uint32_t movz_x0(uint32_t imm)
{
    return 0xd2800000u | ((imm & 0xffffu) << 5);
}
constexpr uint32_t kRet = 0xd65f03c0u;

uint8_t *ram_at(std::vector<uint8_t> &ram, uint64_t va)
{
    return ram.data() + (va - kRamBase);
}

void put_code(std::vector<uint8_t> &ram, uint64_t pc, uint32_t imm)
{
    uint32_t *p = reinterpret_cast<uint32_t *>(ram_at(ram, pc));
    p[0] = movz_x0(imm);
    p[1] = kRet;
}

struct ThreadResult {
    int checks = 0;
    int failures = 0;
    std::vector<std::string> messages;
};

/* One round of stress: all threads compile and run their own blocks through one Jit. */
void stress_one_jit(Jit &jit, std::vector<uint8_t> &ram, uint64_t code, ThreadResult *results)
{
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<BlockFn> shared_fn(kShared, nullptr);
    std::mutex shared_mu;

    auto worker = [&](int tid, ThreadResult *res) {
        ready.fetch_add(1);
        while (!go.load())
            std::this_thread::yield();
        std::string error;
        for (int i = 0; i < kIters; i++) {
            const uint64_t pc = code + static_cast<uint64_t>(tid) * kThreadStride +
                                static_cast<uint64_t>(i) * 8u;
            uint64_t insns = 0;
            error.clear();
            BlockFn fn = jit.get(pc, ram.data(), kRamBase, kRamSize, &insns, &error);
            ++res->checks;
            if (fn == nullptr) {
                ++res->failures;
                res->messages.push_back("get(" + std::to_string(pc) + "): " + error);
                continue;
            }
            CpuRegs regs = {};
            const uint64_t next = fn(&regs, regs.sp, 0, 0, 0, 0);
            (void)next;
            ++res->checks;
            const uint32_t want = static_cast<uint32_t>(tid * 100 + i);
            if (regs.x[0] != want) {
                ++res->failures;
                res->messages.push_back("wrong result for block " + std::to_string(pc));
            }
            /* Other public entry points must be callable concurrently with compilation. */
            (void)jit.timing();
            (void)jit.live_modules();
            (void)jit.disk_cache_hits();
            if ((i % 7) == 0)
                jit.invalidate_page_digests();
        }
        for (int s = 0; s < kShared; s++) {
            const uint64_t pc = kSharedCode + static_cast<uint64_t>(s) * 8u;
            uint64_t insns = 0;
            error.clear();
            BlockFn fn = jit.get(pc, ram.data(), kRamBase, kRamSize, &insns, &error);
            ++res->checks;
            if (fn == nullptr) {
                ++res->failures;
                res->messages.push_back("shared get(" + std::to_string(pc) + "): " + error);
                continue;
            }
            CpuRegs regs = {};
            fn(&regs, regs.sp, 0, 0, 0, 0);
            ++res->checks;
            if (regs.x[0] != static_cast<uint64_t>(0x100 + s))
                ++res->failures;
            std::lock_guard<std::mutex> lk(shared_mu);
            if (shared_fn[s] == nullptr)
                shared_fn[s] = fn;
            else if (shared_fn[s] != fn) {
                ++res->failures;
                res->messages.push_back("shared block " + std::to_string(s) +
                                        " resolved to two different BlockFns");
            }
        }
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; t++)
        threads.emplace_back(worker, t, &results[t]);
    while (ready.load() != kThreads)
        std::this_thread::yield();
    go.store(true);
    for (auto &th : threads)
        th.join();
}

void run_stress_phase(bool crash_diag_armed, const char *name)
{
    std::vector<uint8_t> ram(kRamSize, 0);
    for (int t = 0; t < kThreads; t++) {
        for (int i = 0; i < kIters; i++) {
            put_code(ram, kCode + static_cast<uint64_t>(t) * kThreadStride +
                              static_cast<uint64_t>(i) * 8u,
                     static_cast<uint32_t>(t * 100 + i));
        }
    }
    for (int s = 0; s < kShared; s++)
        put_code(ram, kSharedCode + static_cast<uint64_t>(s) * 8u,
                 static_cast<uint32_t>(0x100 + s));

    Jit jit;
    std::string error;
    CHECK(jit.init(&error));
    CHECK(error.empty());
    if (crash_diag_armed) {
        /* Env-driven (XLT_CRASH_DIAG=1): install_once() reads the env on first call. */
        crash_diag_install_once();
        if (!crash_diag_enabled()) {
            std::fprintf(stderr, "%s: crash diag not enabled as expected\n", name);
            ++g_failures;
        }
    }

    std::vector<ThreadResult> results(kThreads);
    stress_one_jit(jit, ram, kCode, results.data());
    for (auto &r : results) {
        g_checks += r.checks;
        g_failures += r.failures;
        for (const auto &m : r.messages)
            std::fprintf(stderr, "%s: %s\n", name, m.c_str());
    }
    std::printf("%s: stress done, %d blocks compiled by %d threads\n", name, kThreads * kIters,
                kThreads);
}

/* Four threads race to create/init one LibXlt engine's Jit and fetch blocks from it. */
void run_libxlt_init_race()
{
    std::vector<uint8_t> ram(kRamSize, 0);
    for (int t = 0; t < 4; t++) {
        for (int i = 0; i < 16; i++)
            put_code(ram, kCode + static_cast<uint64_t>(t) * kThreadStride +
                              static_cast<uint64_t>(i) * 8u,
                     static_cast<uint32_t>(t * 100 + i));
    }
    HostOps ops{};
    ops.ram = ram.data();
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    auto read_mem = [](void *, uint64_t, unsigned) -> uint64_t { return 0; };
    auto write_mem = [](void *, uint64_t, uint64_t, unsigned) {};
    auto fatal = [](void *, const char *m, int) {
        std::fprintf(stderr, "fatal: %s\n", m);
        std::abort();
    };
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;

    LibXlt engine(ops);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> init_failures{0};
    std::atomic<int> get_failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t]() {
            ready.fetch_add(1);
            while (!go.load())
                std::this_thread::yield();
            std::string err;
            if (!engine.init(&err))
                init_failures.fetch_add(1);
            for (int i = 0; i < 16; i++) {
                const uint64_t pc = kCode + static_cast<uint64_t>(t) * kThreadStride +
                                    static_cast<uint64_t>(i) * 8u;
                uint64_t insns = 0;
                BlockFn fn = engine.get(pc, &insns, &err);
                if (fn == nullptr) {
                    get_failures.fetch_add(1);
                    continue;
                }
                CpuRegs regs = {};
                fn(&regs, regs.sp, 0, 0, 0, 0);
                if (regs.x[0] != static_cast<uint64_t>(t * 100 + i))
                    get_failures.fetch_add(1);
            }
        });
    }
    while (ready.load() != 4)
        std::this_thread::yield();
    go.store(true);
    for (auto &th : threads)
        th.join();
    CHECK(init_failures.load() == 0);
    CHECK(get_failures.load() == 0);
    std::printf("libxlt_init_race: 4 threads init+get done (init_failures=%d get_failures=%d)\n",
                init_failures.load(), get_failures.load());
}

/* Target/command-line init is process-global: concurrent Jit::init() must be safe. */
void run_concurrent_jit_init()
{
    std::vector<uint8_t> ram(kRamSize, 0);
    for (int t = 0; t < 4; t++)
        put_code(ram, kCode + static_cast<uint64_t>(t) * kThreadStride, static_cast<uint32_t>(t));
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t]() {
            Jit jit;
            ready.fetch_add(1);
            while (!go.load())
                std::this_thread::yield();
            std::string err;
            if (!jit.init(&err))
                failures.fetch_add(1);
            uint64_t insns = 0;
            BlockFn fn = jit.get(kCode + static_cast<uint64_t>(t) * kThreadStride, ram.data(),
                                 kRamBase, kRamSize, &insns, &err);
            if (fn == nullptr) {
                failures.fetch_add(1);
                return;
            }
            CpuRegs regs = {};
            fn(&regs, regs.sp, 0, 0, 0, 0);
            if (regs.x[0] != static_cast<uint64_t>(t))
                failures.fetch_add(1);
        });
    }
    while (ready.load() != 4)
        std::this_thread::yield();
    go.store(true);
    for (auto &th : threads)
        th.join();
    CHECK(failures.load() == 0);
    std::printf("concurrent_jit_init: 4 threads init+compile done (failures=%d)\n",
                failures.load());
}

} // namespace

int main(int argc, char **argv)
{
    const bool crash_child = argc > 1 && std::strcmp(argv[1], "--crash-diag-child") == 0;
    if (crash_child) {
        /* Child process: the crash diagnostic is armed from its first engine entry.  A crash
         * prints the report on stderr and kills the child; the parent sees a non-zero _exit. */
        setenv("XLT_CRASH_DIAG", "1", 1);
        crash_diag_install_once();
        if (!crash_diag_enabled()) {
            std::fprintf(stderr, "crash_diag child: install_once did not arm the handlers\n");
            _exit(2);
        }
        run_stress_phase(true, "crash_diag");
        run_libxlt_init_race();
        run_concurrent_jit_init();
        std::printf("jit_compile_lock_test(child): %s (%d checks, %d failures)\n",
                    g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
        std::fflush(stdout);
        std::fflush(stderr);
        _exit(g_failures == 0 ? 0 : 1);
    }

    /* Phase 1: default — XLT_CRASH_DIAG unset, no handler installed, zero behaviour change. */
    unsetenv("XLT_CRASH_DIAG");
    run_stress_phase(false, "default");
    run_libxlt_init_race();
    run_concurrent_jit_init();

    /* Phase 2: same stress in a fresh process with XLT_CRASH_DIAG=1 (env is read once per
     * process by install_once(), so it needs its own process to arm the handlers). */
    const pid_t pid = fork();
    if (pid == 0) {
        execl("/proc/self/exe", "jit_compile_lock_test", "--crash-diag-child",
              static_cast<char *>(nullptr));
        _exit(127);
    }
    if (pid < 0) {
        std::fprintf(stderr, "fork failed\n");
        ++g_failures;
    } else {
        int status = 0;
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    std::printf("jit_compile_lock_test: %s (%d checks, %d failures)\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
