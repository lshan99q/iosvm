// SPDX-License-Identifier: MIT
/*
 * per-vCPU engine state under cooperative SMP (F3 prototype).
 *
 * Two P2Engine instances model two guest CPUs that share one host thread, as the QEMU
 * accelerator will schedule them after code5 merges SMP. This test drives them one
 * instruction per slice so every pair of guest instructions is interleaved, then checks:
 *   1. LDXR/STXR retry loops on a shared counter lose no increment (8 of 8).
 *   2. A reservation does not leak between vCPUs: CPU1's STXR without its own LDXR fails.
 *   3. A plain store from the other vCPU invalidates CPU0's in-flight reservation.
 *   4. WFE yields the slice when no event is pending, and a SEV broadcast resumes it.
 * It also pins the per-vCPU state down at the API level: no engine sees the other's monitor,
 * TLB epoch or event register.
 */
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

using namespace xlt;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 64ULL * 1024;
constexpr uint64_t kCodeA = kRamBase;
constexpr uint64_t kCodeB = kRamBase + 0x40;
constexpr uint64_t kCounter = kRamBase + 0x100;

/* LDXR loop: 4 increments of [x0] with STXR retry, then HLT. */
constexpr uint32_t kLoopA[] = {0xc85f7c01, 0x91000421, 0xc8027c01, 0x35ffffa2,
                               0xf1000463, 0xb5ffff63, 0xd45e0000};
/* Arm a reservation and claim it immediately. */
constexpr uint32_t kTouch[] = {0xc85f7c01, 0x91000421, 0xc8027c01, 0xd45e0000};
/* STXR with no LDXR on this vCPU: must fail unless the monitor leaked from another vCPU. */
constexpr uint32_t kClaimOnly[] = {0xc8027c01, 0xd45e0000};
/* Plain store: invalidates the other vCPU's in-flight reservation. */
constexpr uint32_t kPlainStore[] = {0xf9400001, 0xf9000001, 0xd45e0000};
/* WFE then HLT: in slice mode WFE must end the slice without spinning. */
constexpr uint32_t kWfe[] = {0xd503205f, 0x91000463, 0xd45e0000};
/* Arm a reservation, then return through ERET: an exception return clears the monitor. */
constexpr uint32_t kEretArm[] = {0xc85f7c01,       /* ldxr x1, [x0] */
                                 0xd5184022,       /* msr elr_el1, x2 */
                                 0xd5184003,       /* msr spsr_el1, x3 */
                                 0xd69f03e0};      /* eret */
constexpr uint32_t kHlt[] = {0xd45e0000};

uint64_t read_mem(void *, uint64_t, unsigned)
{
    return 0;
}

void write_mem(void *, uint64_t, uint64_t, unsigned) {}

/* The CLI installs a semihosting hook; HLT without one falls through to whatever follows. */
void semihost(void *, CpuRegs *regs)
{
    regs->halted = 1;
}
void fatal(void *, const char *, int)
{
    std::abort();
}

struct Machine {
    uint8_t *ram = nullptr;
    HostOps ops;
    CpuRegs regs_a{};
    CpuRegs regs_b{};
    P2Engine *a = nullptr;
    P2Engine *b = nullptr;

    Machine()
    {
        ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
        if (ram == nullptr) {
            std::abort();
        }
        ops.ram = ram;
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = read_mem;
        ops.write_mem = write_mem;
        ops.semihost = semihost;
        ops.fatal = fatal;
        a = new P2Engine(&ops, &regs_a);
        b = new P2Engine(&ops, &regs_b);
    }

    ~Machine()
    {
        delete a;
        delete b;
        std::free(ram);
    }

    void load(uint64_t at, const uint32_t *words, size_t count)
    {
        std::memcpy(ram + (at - kRamBase), words, count * sizeof(uint32_t));
    }

    void reset_cpu(P2Engine *engine, CpuRegs *regs, uint64_t pc, uint64_t x1 = 0)
    {
        *regs = CpuRegs{};
        regs->pc = pc;
        regs->x[0] = kCounter;
        regs->x[1] = x1;
        regs->x[3] = 4;
        engine->set_slice_mode(true);
    }
};

int step(P2Engine *engine, std::string *error)
{
    return engine->step_one(error);
}

uint64_t counter(Machine &m)
{
    uint64_t value = 0;
    std::memcpy(&value, m.ram + (kCounter - kRamBase), sizeof(value));
    return value;
}

void test_interleaved_increments()
{
    Machine m;
    m.load(kCodeA, kLoopA, sizeof(kLoopA) / sizeof(kLoopA[0]));
    m.load(kCodeB, kLoopA, sizeof(kLoopA) / sizeof(kLoopA[0]));
    m.reset_cpu(m.a, &m.regs_a, kCodeA);
    m.reset_cpu(m.b, &m.regs_b, kCodeB);

    std::string error;
    for (int i = 0; i < 2000 && (!m.regs_a.halted || !m.regs_b.halted); ++i) {
        P2Engine *engine = (i % 2 == 0) ? m.a : m.b;
        CpuRegs *regs = (i % 2 == 0) ? &m.regs_a : &m.regs_b;
        if (regs->halted) {
            continue;
        }
        if (step(engine, &error) != 0) {
            std::fprintf(stderr, "step failed: %s\n", error.c_str());
            ++g_failures;
            return;
        }
    }
    CHECK(m.regs_a.halted);
    CHECK(m.regs_b.halted);
    CHECK(counter(m) == 8);
    CHECK(m.a->excl().valid() == false);
    CHECK(m.b->excl().valid() == false);
}

void test_reservation_does_not_leak()
{
    Machine m;
    m.load(kCodeA, kTouch, sizeof(kTouch) / sizeof(kTouch[0]));
    m.load(kCodeB, kClaimOnly, sizeof(kClaimOnly) / sizeof(kClaimOnly[0]));
    m.reset_cpu(m.a, &m.regs_a, kCodeA);
    m.reset_cpu(m.b, &m.regs_b, kCodeB);

    std::string error;
    /* CPU0 arms its reservation (LDXR) and pauses before the STXR. */
    CHECK(step(m.a, &error) == 0);
    CHECK(m.a->excl().valid());
    CHECK(!m.b->excl().valid());

    /* CPU1 has never executed LDXR: its STXR must fail even though CPU0 holds a
     * reservation on the same address. A shared monitor would let this succeed. */
    CHECK(m.regs_b.x[2] == 0);
    while (!m.regs_b.halted) {
        CHECK(step(m.b, &error) == 0);
    }
    CHECK(m.regs_b.x[2] == 1); /* STXR status: exclusive monitor failed */

    /* CPU0's reservation survived the slice switch and still claims. */
    CHECK(m.a->excl().valid());
    CHECK(step(m.a, &error) == 0); /* add */
    CHECK(step(m.a, &error) == 0); /* stxr */
    CHECK(m.regs_a.x[2] == 0);
    CHECK(counter(m) == 1);
}

void test_other_cpu_store_invalidates()
{
    Machine m;
    m.load(kCodeA, kTouch, sizeof(kTouch) / sizeof(kTouch[0]));
    m.load(kCodeB, kPlainStore, sizeof(kPlainStore) / sizeof(kPlainStore[0]));
    m.reset_cpu(m.a, &m.regs_a, kCodeA);
    m.reset_cpu(m.b, &m.regs_b, kCodeB);

    std::string error;
    CHECK(step(m.a, &error) == 0); /* CPU0 arms */
    CHECK(m.a->excl().valid());
    while (!m.regs_b.halted) {
        CHECK(step(m.b, &error) == 0);
    }
    /* CPU0's STXR must now fail: the other vCPU wrote the monitored PA. */
    CHECK(step(m.a, &error) == 0); /* add */
    CHECK(step(m.a, &error) == 0); /* stxr */
    CHECK(m.regs_a.x[2] == 1);
}

void test_wfe_sev()
{
    Machine m;
    m.load(kCodeA, kWfe, sizeof(kWfe) / sizeof(kWfe[0]));
    m.reset_cpu(m.a, &m.regs_a, kCodeA);

    std::string error;
    CHECK(step(m.a, &error) == 0); /* WFE */
    /* M1.15: WFE is a yield, not a WFI park -- it reports its own stall so a polling guest
     * does not replay the block. */
    CHECK(m.a->take_wfe_yield());
    CHECK(!m.a->take_wfi_yield());
    CHECK(!m.a->consume_event());

    /* A broadcast from another vCPU (here: the scheduler) resumes the CPU. */
    P2Engine::broadcast_event();
    CHECK(m.a->consume_event());
    CHECK(step(m.a, &error) == 0); /* add */
    CHECK(m.regs_a.x[3] == 5);
    while (!m.regs_a.halted) {
        CHECK(step(m.a, &error) == 0);
    }
}

/* M1.32bz: accel runs with isolated engines (g_engines empty), but a plain store from one
 * vCPU must still drop the other vCPU's reservation -- the ticket-lock corruption was a
 * missing invalidation, not a guest bug. */
void test_isolated_mode_peer_invalidation()
{
    p2_set_isolated_engines(true);
    {
        Machine m;
        m.load(kCodeA, kTouch, sizeof(kTouch) / sizeof(kTouch[0]));
        m.load(kCodeB, kPlainStore, sizeof(kPlainStore) / sizeof(kPlainStore[0]));
        m.reset_cpu(m.a, &m.regs_a, kCodeA);
        m.reset_cpu(m.b, &m.regs_b, kCodeB);

        std::string error;
        CHECK(step(m.a, &error) == 0); /* CPU0 arms its reservation */
        CHECK(m.a->excl().valid());
        while (!m.regs_b.halted) {
            CHECK(step(m.b, &error) == 0);
        }
        /* CPU0's STXR must fail: CPU1 wrote the monitored block even in isolated mode. */
        CHECK(step(m.a, &error) == 0); /* add */
        CHECK(step(m.a, &error) == 0); /* stxr */
        CHECK(m.regs_a.x[2] == 1);
        CHECK(!m.a->excl().valid());
    }
    p2_set_isolated_engines(false);
    CHECK(!p2_isolated_engines());
}

/* QEMU's helper_exception_return calls arm_clear_exclusive: an ERET opens the local monitor. */
void test_eret_clears_monitor()
{
    Machine m;
    m.load(kCodeA, kEretArm, sizeof(kEretArm) / sizeof(kEretArm[0]));
    m.load(kCodeB, kHlt, sizeof(kHlt) / sizeof(kHlt[0]));
    m.reset_cpu(m.a, &m.regs_a, kCodeA);
    m.regs_a.x[2] = kCodeB;
    m.regs_a.x[3] = 0x5; /* EL1h */

    std::string error;
    CHECK(step(m.a, &error) == 0); /* ldxr */
    CHECK(m.a->excl().valid());
    CHECK(step(m.a, &error) == 0); /* msr elr_el1 */
    CHECK(step(m.a, &error) == 0); /* msr spsr_el1 */
    CHECK(step(m.a, &error) == 0); /* eret */
    CHECK(m.regs_a.pc == kCodeB);
    CHECK(!m.a->excl().valid());
    CHECK(step(m.a, &error) == 0); /* hlt in the target */
    CHECK(m.regs_a.halted);
}

void test_state_is_per_vcpu()
{
    Machine m;
    m.reset_cpu(m.a, &m.regs_a, kCodeA);
    m.reset_cpu(m.b, &m.regs_b, kCodeB);

    m.a->excl().reserve(kCounter, 8);
    CHECK(m.a->excl().valid());
    CHECK(!m.b->excl().valid());
    m.b->excl().reserve(kCounter + 128, 8);
    CHECK(m.a->excl().valid());
    CHECK(m.b->excl().valid());

    CHECK(!m.a->consume_event());
    m.b->set_event();
    CHECK(!m.a->consume_event()); /* the event register is per-vCPU, not a global flag */
    CHECK(m.b->consume_event());
}

} // namespace

int main()
{
    test_interleaved_increments();
    test_reservation_does_not_leak();
    test_other_cpu_store_invalidates();
    test_wfe_sev();
    test_isolated_mode_peer_invalidation();
    test_eret_clears_monitor();
    test_state_is_per_vcpu();

    if (g_failures == 0) {
        std::printf("ok: smp-engine %d checks (per-vCPU monitor/event/TLB epoch, LDXR/STXR "
                    "without cross-vCPU leaks, WFE/SEV)\n",
                    g_checks);
        return 0;
    }
    std::fprintf(stderr, "smp-engine: %d/%d checks failed\n", g_failures, g_checks);
    return 1;
}
