// SPDX-License-Identifier: MIT
/*
 * p2_halt_timer_test.cpp — M1.5a: process-wide halt leaks and the generic-timer timebase.
 *
 * Bring-up found two engine bugs that only show up when two engines share one QEMU process:
 *
 *  1. Halt was process-global.  g_halt_requested was set by a SignalHaltGuard that claimed
 *     SIGUSR1 — which is QEMU's SIG_IPI, delivered to every vCPU thread on each kick — so one
 *     kick halted the AP *and* the SEP engine for good (observed as "disp frozen after 39.6M,
 *     HALT-SET-1").  The engine must keep the halt flag per engine, install no handler in an
 *     embedded host, and treat a kick as a wake-up rather than a halt.
 *  2. The timer timebase disagreed.  CNTFRQ_EL0 came from the engine's standalone 62.5 MHz
 *     model while the host's counter/deadlines ran at QEMU's 24 MHz.  A host that publishes
 *     cntfrq()/cntvct() now defines the single timebase for every path.
 */
#include "libxlt_c.h"
#include "p2.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace xlt;

namespace
{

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
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kSpin = kRamBase + 0x1000;
constexpr uint64_t kWait = kRamBase + 0x4000;
constexpr uint64_t kMrsFrq = kRamBase + 0x8000;

uint8_t *g_ram = nullptr;

constexpr uint32_t kAddX0_1 = 0x91000400u;   /* add x0, x0, #1 */
constexpr uint32_t kBranchSelf = 0x14000000u;  /* b . */
constexpr uint32_t kBranchBack4 = 0x17ffffffu;  /* b -4: loop back onto the WFI */
constexpr uint32_t kWfi = 0xd503207fu;
constexpr uint32_t kMrsCntfrqEl0 = 0xd53be000u; /* mrs x0, cntfrq_el0 */

void put32(uint64_t addr, uint32_t word)
{
    std::memcpy(g_ram + (addr - kRamBase), &word, 4);
}

/* A 256-instruction loop: long enough that a slice budget ends inside it and the dispatcher
 * keeps counting, so a halt check at the block boundary is observable. */
void write_spin_loop(uint64_t base)
{
    for (unsigned i = 0; i < 256; i++) {
        put32(base + i * 4, kAddX0_1);
    }
    /* b back to the first instruction: -256 words. */
    put32(base + 256 * 4, 0x14000000u | 0x03ffff00u);
}

uint64_t read_mem(void *, uint64_t addr, unsigned size)
{
    uint64_t value = 0;
    if (addr < kRamBase || addr + size > kRamBase + kRamSize || size > 8) {
        return 0;
    }
    std::memcpy(&value, g_ram + (addr - kRamBase), size);
    return value;
}

void write_mem(void *, uint64_t addr, uint64_t value, unsigned size)
{
    if (addr < kRamBase || addr + size > kRamBase + kRamSize || size > 8) {
        return;
    }
    std::memcpy(g_ram + (addr - kRamBase), &value, size);
}

void fatal(void *, const char *message, int)
{
    std::fprintf(stderr, "p2_halt_timer_test: fatal: %s\n", message);
    std::abort();
}

xlt_host_ops make_ops()
{
    xlt_host_ops ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    /* Embedded host: install nothing, exactly like the QEMU accelerator. */
    ops.install_signal_handlers = 0;
    return ops;
}

struct Engine {
    xlt_engine *engine = nullptr;
    xlt_cpu_regs regs{};
    char buf[256] = {};

    explicit Engine(uint64_t pc, const xlt_host_ops *ops = nullptr)
    {
        xlt_host_ops local = make_ops();
        engine = xlt_engine_create(ops != nullptr ? ops : &local);
        if (engine == nullptr) {
            std::abort();
        }
        if (xlt_engine_init(engine, buf, sizeof(buf)) != 0) {
            std::fprintf(stderr, "p2_halt_timer_test: init failed: %s\n", buf);
            std::abort();
        }
        regs.pc = pc;
        if (xlt_engine_add_vcpu(engine, &regs) != 0) {
            std::abort();
        }
    }
    ~Engine()
    {
        xlt_engine_destroy(engine);
    }
    int run_slice(uint64_t budget, int *reason)
    {
        return xlt_engine_run_vcpu(engine, 0, budget, reason, buf, sizeof(buf));
    }
};

/* Per-engine halt: stopping one engine must not touch its sibling (AP vs SEP in one QEMU). */
void test_halt_is_per_engine()
{
    write_spin_loop(kSpin);

    Engine a(kSpin);
    Engine b(kSpin);

    int reason = -1;
    CHECK(a.run_slice(4096, &reason) == 0);
    CHECK(reason == 1); /* kSliceBudget */
    CHECK(a.regs.halted == 0);
    CHECK(b.run_slice(4096, &reason) == 0);
    CHECK(b.regs.halted == 0);

    CHECK(xlt_engine_halt_requested(a.engine) == 0);
    xlt_engine_request_halt(a.engine);
    CHECK(xlt_engine_halt_requested(a.engine) == 1);
    CHECK(xlt_engine_halt_requested(b.engine) == 0); /* no process-wide leak */

    CHECK(a.run_slice(4096, &reason) == 0);
    CHECK(a.regs.halted == 1);
    CHECK(a.regs.exit_code == kDiagHaltExitCode);

    /* The sibling keeps executing after the other engine halted. */
    const uint64_t before = b.regs.x[0];
    for (int i = 0; i < 4; i++) {
        CHECK(b.run_slice(4096, &reason) == 0);
        CHECK(b.regs.halted == 0);
        CHECK(reason == 1);
    }
    CHECK(b.regs.x[0] > before);
    CHECK(xlt_engine_halt_requested(b.engine) == 0);

    /* And a later halt of the sibling does not resurrect the first engine. */
    xlt_engine_request_halt(b.engine);
    CHECK(b.run_slice(4096, &reason) == 0);
    CHECK(b.regs.halted == 1);
    CHECK(a.regs.halted == 1);
}

/* A kick wakes the vCPU without halting it: WFI ends the slice, the kick lets the host re-run
 * the same vCPU, and the guest never carries the diagnostic halt exit code. */
void test_kick_is_not_a_halt()
{
    /* wfi; b back-to-the-wfi: every slice ends parked on the wait, so a kick that wrongly
     * turned into a halt would be visible as a missing kSliceWfi. */
    put32(kWait, kWfi);
    put32(kWait + 4, kBranchBack4);

    Engine e(kWait);
    int reason = -1;
    CHECK(e.run_slice(64, &reason) == 0);
    CHECK(reason == 2); /* kSliceWfi */
    CHECK(e.regs.halted == 0);
    /* M1.32bv: a woken WFI is complete (ARM/KVM semantics, TCG trans_WFI advances PC before
     * parking), so the parked slice resumes at WFI+4, not at the wait itself.  A kick re-enters
     * the block after the wait; the branch takes it back to the WFI, which parks again. */
    const uint64_t pc_at_wfi = e.regs.pc;
    CHECK(pc_at_wfi == kWait + 4);

    xlt_engine_kick(e.engine, 0);
    CHECK(xlt_engine_halt_requested(e.engine) == 0);
    CHECK(e.run_slice(64, &reason) == 0);
    CHECK(e.regs.halted == 0);
    CHECK(e.regs.exit_code != kDiagHaltExitCode);
    CHECK(reason == 2);
    CHECK(e.regs.pc == pc_at_wfi); /* still parked on the wait, not dead */

    /* Out-of-range kicks are ignored, never a halt. */
    xlt_engine_kick(e.engine, 99);
    CHECK(e.regs.halted == 0);

    /* A kicked spinning vCPU finishes its slice on the budget. */
    write_spin_loop(kSpin);
    Engine s(kSpin);
    CHECK(s.run_slice(1024, &reason) == 0);
    CHECK(reason == 1);
    xlt_engine_kick(s.engine, 0);
    CHECK(s.run_slice(1024, &reason) == 0);
    CHECK(s.regs.halted == 0);
    CHECK(reason == 1);
}

namespace
{

int g_sigusr1_seen = 0;

void sentinel_usr1(int)
{
    g_sigusr1_seen++;
}

} // namespace

/* SIGUSR1 is QEMU's SIG_IPI: an embedded engine must neither replace its handler nor turn the
 * signal into a halt. Only an explicit opt-in installs the CLI's SIGTERM/SIGINT handler. */
void test_signals_are_not_claimed()
{
    struct sigaction sentinel{};
    sentinel.sa_handler = sentinel_usr1;
    sigemptyset(&sentinel.sa_mask);
    sigaction(SIGUSR1, &sentinel, nullptr);

    struct sigaction before{};
    sigaction(SIGTERM, nullptr, &before);

    write_spin_loop(kSpin);
    Engine e(kSpin); /* install_signal_handlers = 0 */

    struct sigaction usr1{};
    sigaction(SIGUSR1, nullptr, &usr1);
    CHECK(usr1.sa_handler == sentinel_usr1);

    struct sigaction term{};
    sigaction(SIGTERM, nullptr, &term);
    CHECK(term.sa_handler == before.sa_handler); /* the CLI handler was not installed */

    g_sigusr1_seen = 0;
    raise(SIGUSR1);
    CHECK(g_sigusr1_seen == 1);

    int reason = -1;
    CHECK(e.run_slice(4096, &reason) == 0);
    CHECK(e.regs.halted == 0); /* a delivered SIGUSR1 is not a halt */
    CHECK(xlt_engine_halt_requested(e.engine) == 0);
}

/* Opting in installs SIGTERM/SIGINT only (the CLI), and still leaves SIGUSR1 alone. */
void test_cli_opt_in_installs_only_term_int()
{
    struct sigaction sentinel{};
    sentinel.sa_handler = sentinel_usr1;
    sigemptyset(&sentinel.sa_mask);
    sigaction(SIGUSR1, &sentinel, nullptr);

    xlt_host_ops ops = make_ops();
    ops.install_signal_handlers = 1;
    xlt_engine *engine = xlt_engine_create(&ops);
    CHECK(engine != nullptr);
    char buf[256] = {};
    CHECK(xlt_engine_init(engine, buf, sizeof(buf)) == 0);

    struct sigaction usr1{};
    sigaction(SIGUSR1, nullptr, &usr1);
    CHECK(usr1.sa_handler == sentinel_usr1);

    struct sigaction term{};
    sigaction(SIGTERM, nullptr, &term);
    CHECK(term.sa_handler != SIG_DFL);
    CHECK(term.sa_handler != SIG_IGN);

    xlt_engine_destroy(engine);
    /* Restore the default so the rest of the run is not affected. */
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(SIGTERM, &dfl, nullptr);
}

/* A host-published frequency/counter is the single timebase: CNTFRQ_EL0 and CNTVCT_EL0 must
 * come from it instead of the engine's 62.5 MHz standalone model. */
void test_host_timer_domain()
{
    static uint64_t tick = 0;
    auto cntfrq24 = [](void *) -> uint64_t { return 24000000ull; };
    auto cntvct24 = [](void *) -> uint64_t { return tick; };

    HostOps host{};
    host.ram = g_ram;
    host.ram_base = kRamBase;
    host.ram_size = kRamSize;
    host.read_mem = read_mem;
    host.write_mem = write_mem;
    host.fatal = fatal;
    host.cntfrq = cntfrq24;
    host.cntvct = cntvct24;
    host.host_owns_signals = true;

    CpuRegs regs{};
    regs.pc = kSpin;
    P2Engine engine(&host, &regs);

    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xdf00, &value)); /* CNTFRQ_EL0 */
    CHECK(value == 24000000ull);

    tick = 5000;
    CHECK(engine.sysreg_read(0xdf02, &value)); /* CNTVCT_EL0: first sample is the guest zero */
    CHECK(value == 0);
    tick = 5300;
    CHECK(engine.sysreg_read(0xdf01, &value)); /* CNTPCT_EL0 shares the timebase */
    CHECK(value == 300);
    tick = 5300;
    CHECK(engine.sysreg_read(0xdf02, &value));
    CHECK(value == 300);

    /* The host timebase also drives timer deadline comparisons. */
    CHECK(engine.sysreg_write(0xdf12, 200)); /* CNTP_CVAL_EL0 = 200 (< now) */
    CHECK(engine.sysreg_write(0xdf11, 1));   /* CNTP_CTL_EL0 enable, no mask */
    CHECK(engine.sysreg_read(0xdf11, &value));
    CHECK((value & 4u) != 0); /* ISTATUS: the deadline already passed */

    /* A second engine with its own host ops keeps its own domain. */
    static uint64_t other = 0;
    HostOps host2 = host;
    host2.cntfrq = [](void *) -> uint64_t { return 62500000ull; };
    host2.cntvct = [](void *) -> uint64_t { return other; };
    CpuRegs regs2{};
    P2Engine engine2(&host2, &regs2);
    other = 100;
    CHECK(engine2.sysreg_read(0xdf00, &value));
    CHECK(value == 62500000ull);
    CHECK(engine2.sysreg_read(0xdf02, &value));
    CHECK(value == 0);
    tick = 999999;
    CHECK(engine.sysreg_read(0xdf02, &value));
    CHECK(value == 999999 - 5000);
    other = 100; /* unchanged by the other engine's samples */
    CHECK(engine2.sysreg_read(0xdf02, &value));
    CHECK(value == 0);
}

/* Standalone default: no callbacks means the historical 62.5 MHz CLOCK_MONOTONIC/16 model. */
void test_standalone_timer_fallback()
{
    HostOps host{};
    host.ram = g_ram;
    host.ram_base = kRamBase;
    host.ram_size = kRamSize;
    host.read_mem = read_mem;
    host.write_mem = write_mem;
    host.fatal = fatal;

    CpuRegs regs{};
    P2Engine engine(&host, &regs);
    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xdf00, &value));
    CHECK(value == 62500000ull);
    CHECK(engine.sysreg_read(0xdf02, &value));
    const uint64_t first = value;
    CHECK(engine.sysreg_read(0xdf02, &value));
    CHECK(value >= first); /* monotonic, no host override */
}

/* End to end through the C ABI: MRS CNTFRQ_EL0 in guest code sees the host frequency. */
void test_c_abi_cntfrq_bridge()
{
    put32(kMrsFrq, kMrsCntfrqEl0);
    put32(kMrsFrq + 4, kBranchSelf);

    static uint64_t ticks = 0;
    xlt_host_ops ops = make_ops();
    ops.cntfrq = [](void *) -> uint64_t { return 24000000ull; };
    ops.cntvct = [](void *) -> uint64_t { return ticks; };

    Engine e(kMrsFrq, &ops);
    int reason = -1;
    CHECK(e.run_slice(4, &reason) == 0);
    CHECK(e.regs.x[0] == 24000000ull);
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr) {
        return 2;
    }

    test_halt_is_per_engine();
    test_kick_is_not_a_halt();
    test_signals_are_not_claimed();
    test_cli_opt_in_installs_only_term_int();
    test_host_timer_domain();
    test_standalone_timer_fallback();
    test_c_abi_cntfrq_bridge();

    std::free(g_ram);
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_halt_timer_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_halt_timer_test: %d checks passed\n", g_checks);
    return 0;
}
