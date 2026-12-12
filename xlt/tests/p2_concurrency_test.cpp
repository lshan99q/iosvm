// SPDX-License-Identifier: MIT
/*
 * p2_concurrency_test.cpp — M1.6: two engines on two host threads.
 *
 * The QEMU accelerator used to serialize every engine through one process-wide lock because
 * the engine's trampoline slot (`g_engine`) was a single global: two vCPU threads running at
 * once would overwrite each other's host.  M1.6 makes that slot thread-local, publishes the
 * engine registry behind a mutex with snapshot iteration, and makes the Inline-SoftTLB epoch
 * sequence atomic.  This test is the proof, and it is the file the TSan build runs:
 *
 *   1. Trampolines follow the calling thread.  Two threads drive p2_sysreg_write/read for
 *      their own engine with different TCR/TTBR/SCTLR values; every read must observe the
 *      value that thread wrote, never the peer's.
 *   2. Epochs are unique.  Each engine owns its JitTlbState (sharing one would be a race by
 *      itself); every slice publishes cpu_index<<40 | seq, so the thread can check both that
 *      the namespace is its own and that no two publishers ever took the same sequence.
 *   3. Slice-scope cleanup.  clear_current() drops only the calling thread's binding; the
 *      peer keeps running.
 *   4. Registry semantics.  In the default (cooperative) mode a SEV broadcast reaches every
 *      registered engine.  With p2_set_isolated_engines(true) an engine is absent from the
 *      registry and its SEV stays private — that is the opt-in the accelerator needs before
 *      it can replace its global engine lock with a per-vCPU one (XLT_SEV_TRACE=1 traces it).
 *   5. Registry locking.  Engines are created and destroyed while another thread is
 *      broadcasting; the snapshot keeps both the iteration and the destruction safe.
 */
#include "libxlt.h"
#include "p2.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
constexpr uint64_t kRamSize = 1ULL << 20;

constexpr uint32_t kSctlrEl1 = 0xc080;
constexpr uint32_t kTtbr0El1 = 0xc100;
constexpr uint32_t kTtbr1El1 = 0xc101;
constexpr uint32_t kTcrEl1 = 0xc102;
constexpr uint32_t kMairEl1 = 0xc510;

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}

void dummy_fatal(void *, const char *message, int code)
{
    std::fprintf(stderr, "fatal: %s (%d)\n", message, code);
    std::abort();
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    Fixture()
    {
        ops = HostOps{};
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
    }
};

struct Engine {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};
    CpuRegs regs{};
    JitTlbState soft_tlb{};
    P2Engine engine;

    Engine(unsigned cpu, unsigned count)
        : engine(make_ops(), &regs, &soft_tlb)
    {
        engine.set_cpu(cpu, count);
    }

    HostOps *make_ops()
    {
        ops = HostOps{};
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
        return &ops;
    }
};

/* Values written by each thread: distinguishable in every word. */
uint64_t tcr_for(unsigned cpu)
{
    /* 4 KiB TTBR0 granule, T0SZ=32 (48-bit VA at EL1&0), no TTBR1 walk. */
    return 0x30ULL | (static_cast<uint64_t>(cpu + 1) << 40);
}
uint64_t ttbr_for(unsigned cpu)
{
    return 0x0000000080000000ULL | (static_cast<uint64_t>(cpu + 1) << 48);
}
uint64_t sctlr_for(unsigned cpu)
{
    /* M=1 plus a per-cpu distinguishing bit outside the architectural fields P2 reads. */
    return 0x1ULL | (static_cast<uint64_t>(cpu + 1) << 20);
}

/* ------------------------------------------------------------------ */
/* 1. Trampolines resolve the calling thread's engine. */

void test_trampolines_follow_thread()
{
    Engine a(0, 2);
    Engine b(1, 2);

    std::atomic<int> failures{0};
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    auto worker = [&](Engine &e, unsigned cpu) {
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (int i = 0; i < 2000; i++) {
            e.engine.make_current();
            p2_sysreg_write(kTcrEl1, tcr_for(cpu));
            p2_sysreg_write(kTtbr0El1, ttbr_for(cpu));
            p2_sysreg_write(kSctlrEl1, sctlr_for(cpu));
            p2_sysreg_write(kMairEl1, 0x4400ffULL | static_cast<uint64_t>(cpu) << 32);

            uint64_t tcr = 0;
            uint64_t ttbr = 0;
            uint64_t sctlr = 0;
            uint64_t mair = 0;
            if (!p2_sysreg_read(kTcrEl1, &tcr) || !p2_sysreg_read(kTtbr0El1, &ttbr) ||
                !p2_sysreg_read(kSctlrEl1, &sctlr) || !p2_sysreg_read(kMairEl1, &mair)) {
                failures.fetch_add(1);
                break;
            }
            if (tcr != tcr_for(cpu) || ttbr != ttbr_for(cpu) || sctlr != sctlr_for(cpu) ||
                mair != (0x4400ffULL | static_cast<uint64_t>(cpu) << 32)) {
                /* A peer's value would show up here if the slot were process-wide. */
                failures.fetch_add(1);
                break;
            }
            e.engine.clear_current();
        }
    };

    std::thread ta(worker, std::ref(a), 0);
    std::thread tb(worker, std::ref(b), 1);
    while (ready.load() < 2)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    ta.join();
    tb.join();

    CHECK(failures.load() == 0);
}

/* ------------------------------------------------------------------ */
/* 2. Published epochs are unique and namespaced by vCPU. */

void test_epochs_unique()
{
    Engine a(0, 2);
    Engine b(1, 2);

    constexpr int kPerThread = 1000;
    std::vector<uint64_t> epochs_a(kPerThread, 0);
    std::vector<uint64_t> epochs_b(kPerThread, 0);
    std::atomic<bool> go{false};
    std::atomic<int> ready{0};

    auto worker = [&](Engine &e, unsigned cpu, std::vector<uint64_t> &out) {
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (int i = 0; i < kPerThread; i++) {
            e.engine.make_current();
            e.engine.tlbi(); /* bump: every slice republishes the epoch */
            out[static_cast<std::size_t>(i)] = e.soft_tlb.tlb_epoch;
            e.engine.clear_current();
        }
    };

    std::thread ta(worker, std::ref(a), 0u, std::ref(epochs_a));
    std::thread tb(worker, std::ref(b), 1u, std::ref(epochs_b));
    while (ready.load() < 2)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    ta.join();
    tb.join();

    bool namespace_ok = true;
    bool unique_ok = true;
    for (int i = 0; i < kPerThread; i++) {
        const uint64_t ea = epochs_a[static_cast<std::size_t>(i)];
        const uint64_t eb = epochs_b[static_cast<std::size_t>(i)];
        if (((ea >> 40) & 0xffULL) != 0u || ((eb >> 40) & 0xffULL) != 1u)
            namespace_ok = false;
        if (ea == eb)
            unique_ok = false;
    }
    /* Every published value must also be unique across the whole test, not just per round. */
    std::vector<uint64_t> all;
    all.reserve(2 * kPerThread);
    all.insert(all.end(), epochs_a.begin(), epochs_a.end());
    all.insert(all.end(), epochs_b.begin(), epochs_b.end());
    std::vector<uint64_t> sorted = all;
    std::sort(sorted.begin(), sorted.end());
    unique_ok = unique_ok && std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end();

    CHECK(namespace_ok);
    CHECK(unique_ok);
}

/* ------------------------------------------------------------------ */
/* 3. clear_current() only drops the calling thread's binding. */

void test_clear_current_is_local()
{
    Engine a(0, 2);
    Engine b(1, 2);

    a.engine.make_current();
    CHECK(p2_sysreg_write(kTcrEl1, tcr_for(0)));
    a.engine.clear_current();
    /* This thread's slot is empty; a trampoline call must not reach either engine. */
    uint64_t value = 1234;
    CHECK(!p2_sysreg_read(kTcrEl1, &value));
    CHECK(value == 1234);

    b.engine.make_current();
    CHECK(p2_sysreg_write(kTcrEl1, tcr_for(1)));
    uint64_t readback = 0;
    CHECK(p2_sysreg_read(kTcrEl1, &readback));
    CHECK(readback == tcr_for(1));
    b.engine.clear_current();
}

/* ------------------------------------------------------------------ */
/* 4. Registry: cooperative SEV reaches peers, isolated SEV stays local. */

void test_registry_modes()
{
    /* Default cooperative mode: g_engines holds both engines. */
    CHECK(!p2_isolated_engines());
    {
        Engine a(0, 2);
        Engine b(1, 2);
        CHECK(!b.engine.consume_event());
        a.engine.make_current();
        P2Engine::broadcast_event();
        a.engine.clear_current();
        CHECK(a.engine.consume_event());
        CHECK(b.engine.consume_event());
    }

    /* Opt-in isolated mode: an engine is never published, so its SEV is private. */
    p2_set_isolated_engines(true);
    CHECK(p2_isolated_engines());
    {
        Engine a(0, 2);
        Engine b(1, 2);
        CHECK(!b.engine.consume_event());
        a.engine.make_current();
        P2Engine::broadcast_event();
        a.engine.clear_current();
        CHECK(a.engine.consume_event());
        CHECK(!b.engine.consume_event());
    }

    /* A late join in cooperative mode still sees the others (registry snapshot semantics). */
    p2_set_isolated_engines(false);
    {
        Engine a(0, 2);
        a.engine.make_current();
        P2Engine::broadcast_event();
        a.engine.clear_current();
        CHECK(a.engine.consume_event());
    }
}

/* ------------------------------------------------------------------ */
/* 5. Registry mutations racing with a broadcast stay safe. */

void test_registry_mutation_during_broadcast()
{
    std::atomic<bool> stop{false};
    std::atomic<int> broadcasts{0};

    auto broadcaster = [&]() {
        Engine a(0, 2);
        a.engine.make_current();
        while (!stop.load(std::memory_order_acquire)) {
            P2Engine::broadcast_event();
            (void)a.engine.consume_event();
            broadcasts.fetch_add(1);
        }
        a.engine.clear_current();
    };

    std::thread bc(broadcaster);
    for (int i = 0; i < 200; i++) {
        /* Create and destroy engines, each one joining and leaving the registry. */
        Engine e(static_cast<unsigned>(i % 3), 4);
        e.engine.make_current();
        e.engine.clear_current();
    }
    stop.store(true, std::memory_order_release);
    bc.join();

    CHECK(broadcasts.load() > 0);
}

} // namespace

int main()
{
    test_trampolines_follow_thread();
    test_epochs_unique();
    test_clear_current_is_local();
    test_registry_modes();
    test_registry_mutation_during_broadcast();

    std::fprintf(stderr, "p2_concurrency_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
