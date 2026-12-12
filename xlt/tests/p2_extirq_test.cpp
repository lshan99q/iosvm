// SPDX-License-Identifier: MIT
/*
 * p2_extirq_test.cpp — M1.2: external GIC IRQ/FIQ line injection and exception entry.
 *
 * The vresearch101 machine hands the interrupt controller to QEMU (xlt_host_ops.external_gic),
 * so the engine must turn the host's level-sensitive IRQ/FIQ lines into architectural
 * exceptions at a block boundary: vector selected by the current EL/SP, ELR_EL1/SPSR_EL1 saved,
 * DAIF masked, ERET restoring the interrupted state.  GIC MMIO and ICC_* stay the host's and the
 * engine must not read or write its internal controller in this mode.
 *
 * The last case drives the same contract through the public C ABI (qemu-system-aarch64 links
 * that, not P2Engine) to prove the injection lands on the dispatcher's block boundary.
 */
#include "libxlt_c.h"
#include "p2.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace xlt;

namespace
{

int failures = 0;
int checks = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kVector = 0x40084000ULL; /* 2 KiB aligned VBAR_EL1 */
constexpr uint64_t kSpEl0 = 0x40081000ULL;
constexpr uint64_t kSpEl1 = 0x40082000ULL;

/* Guest code bytes: nop, b ., eret, daifclr #2. */
constexpr uint32_t kNop = 0xd503201fu;
constexpr uint32_t kBranchSelf = 0x14000000u;
constexpr uint32_t kEret = 0xd69f03e0u;
constexpr uint32_t kDaifclrI = 0xd50342ffu;
constexpr uint32_t kMovzX0_4000 = 0xd2880000u;   /* movz x0, #0x4000 */
constexpr uint32_t kMovkX0_4008_16 = 0xf2a80100u; /* movk x0, #0x4008, lsl #16 */
constexpr uint32_t kMsrVbarEl1X0 = 0xd518c000u;  /* msr vbar_el1, x0 */

uint8_t *g_ram = nullptr;

void put32(uint64_t addr, uint32_t word)
{
    std::memcpy(g_ram + (addr - kRamBase), &word, 4);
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
    std::fprintf(stderr, "p2_extirq_test: fatal: %s\n", message);
    std::abort();
}

HostOps make_ops(bool external_gic)
{
    HostOps ops;
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    ops.external_gic = external_gic;
    return ops;
}

xlt_host_ops make_c_ops(bool external_gic)
{
    xlt_host_ops ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    ops.external_gic = external_gic ? 1 : 0;
    return ops;
}

uint64_t pstate_daif(P2Engine &engine)
{
    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xda11, &value));
    return value & 0x3c0u;
}

/* A guest frame with DAIF unmasked at EL1h, ready to accept an external line. */
void prepare_el1h(P2Engine &engine)
{
    CHECK(engine.sysreg_write(0xc600, kVector)); /* VBAR_EL1 */
    CHECK(engine.sysreg_write(0xda11, 0));       /* PSTATE.DAIF = 0 */
}

/* EL1h IRQ: vector +0x280, ELR/SPSR saved, DAIF masked, no re-entry while masked. */
void test_irq_el1h()
{
    HostOps ops = make_ops(true);
    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    regs.nzcv = 0x60000000u;
    P2Engine engine(&ops, &regs);

    CHECK(!engine.poll_irq()); /* nothing latched yet */

    prepare_el1h(engine);
    CHECK(pstate_daif(engine) == 0);

    engine.set_irq_level(false, true); /* host raises the IRQ line */
    CHECK(engine.poll_irq());          /* block boundary: take it */
    CHECK(regs.pc == kVector + 0x280); /* EL1h IRQ vector */

    uint64_t elr = 0;
    CHECK(engine.sysreg_read(0xc201, &elr));
    CHECK(elr == 0x40080000ULL); /* ELR_EL1 = interrupted PC */

    uint64_t spsr = 0;
    CHECK(engine.sysreg_read(0xc200, &spsr));
    CHECK((spsr & 0x3c0u) == 0);                /* pre-exception DAIF was clear */
    CHECK((spsr & 0xfu) == 0x5u);               /* EL1h */
    CHECK((spsr & 0xf0000000u) == 0x60000000u); /* NZCV carried across entry */
    CHECK(pstate_daif(engine) == 0x3c0u);       /* PSTATE.DAIF masked for the handler */
    CHECK(regs.sp == kSpEl1);                   /* EL1h keeps its bank */

    CHECK(!engine.poll_irq()); /* masked: the still-high line must not re-enter */
    CHECK(regs.pc == kVector + 0x280);

    engine.set_irq_level(false, false); /* host lowers the line */
}

/* Interrupt delivery is gated by PSTATE.DAIF, not by the engine's exception bookkeeping.
 * iBoot's bootROM SVC #3 handler returns with `ret` instead of ERET, which left the engine's
 * in_exception flag set; before M1.5e that suppressed every later IRQ and starved the guest. */
void test_irq_while_in_exception()
{
    HostOps ops = make_ops(true);
    constexpr uint64_t kGuest = 0x40080700ULL;
    constexpr uint32_t kSvc0 = 0xd4000001u; /* svc #0 */
    put32(kGuest, kSvc0);
    put32(kVector + 0x200, kBranchSelf); /* EL1h (SP_ELx) synchronous vector: stay in the handler */
    put32(kVector + 0x280, kEret);

    CpuRegs regs{};
    regs.pc = kGuest;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);
    prepare_el1h(engine);

    std::string error;
    CHECK(engine.step_one(&error) == 0);  /* svc #0 -> exception entry */
    CHECK(regs.pc == kVector + 0x200);    /* EL1h (SP_ELx) synchronous vector */
    CHECK(pstate_daif(engine) == 0x3c0u); /* handler runs masked */

    /* The handler clears I and spins; the engine still considers itself "in an exception"
     * because no ERET happened. */
    put32(kVector + 0x200, kDaifclrI);
    put32(kVector + 0x204, kBranchSelf);
    regs.pc = kVector + 0x200;
    CHECK(engine.step_one(&error) == 0); /* daifclr #i */
    CHECK(pstate_daif(engine) == 0x340u);

    engine.set_irq_level(false, true);
    CHECK(engine.poll_irq());          /* must be delivered despite in_exception */
    CHECK(regs.pc == kVector + 0x280); /* EL1h IRQ vector */
    uint64_t elr = 0;
    CHECK(engine.sysreg_read(0xc201, &elr));
    CHECK(elr == kVector + 0x204); /* interrupted PC inside the handler */
    engine.set_irq_level(false, false);
}

/* Handler ERET returns to the interrupted frame and restores PSTATE.DAIF. */
void test_irq_eret_roundtrip()
{
    HostOps ops = make_ops(true);
    constexpr uint64_t kGuest = 0x40080600ULL;
    put32(kGuest, kNop);
    put32(kGuest + 4, kBranchSelf);
    put32(kVector + 0x280, kEret);

    CpuRegs regs{};
    regs.pc = kGuest;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);
    prepare_el1h(engine);

    engine.set_irq_level(false, true);
    CHECK(engine.poll_irq());
    CHECK(regs.pc == kVector + 0x280);

    std::string error;
    CHECK(engine.step_one(&error) == 0); /* ERET */
    CHECK(regs.pc == kGuest);            /* back to the interrupted instruction */
    CHECK(pstate_daif(engine) == 0);     /* DAIF restored from SPSR_EL1 */
    CHECK(engine.poll_irq());            /* the level is still high: taken again */
    CHECK(regs.pc == kVector + 0x280);
    uint64_t elr = 0;
    CHECK(engine.sysreg_read(0xc201, &elr));
    CHECK(elr == kGuest);
    engine.set_irq_level(false, false);
}

/* FIQ: vector +0x300 at EL1h, +0x500 from EL0, and it outranks a simultaneous IRQ. */
void test_fiq_vectors_and_priority()
{
    {
        HostOps ops = make_ops(true);
        CpuRegs regs{};
        regs.pc = 0x40080000ULL;
        regs.sp = kSpEl1;
        P2Engine engine(&ops, &regs);
        prepare_el1h(engine);
        engine.set_irq_level(true, true);
        CHECK(engine.poll_irq());
        CHECK(regs.pc == kVector + 0x300); /* EL1h FIQ vector */
        uint64_t spsr = 0;
        CHECK(engine.sysreg_read(0xc200, &spsr));
        CHECK((spsr & 0xfu) == 0x5u);
        CHECK(pstate_daif(engine) == 0x3c0u);
    }
    {
        /* Both lines high: FIQ wins.  Only PSTATE.I clear: the IRQ is taken instead. */
        HostOps ops = make_ops(true);
        CpuRegs regs{};
        regs.pc = 0x40080000ULL;
        regs.sp = kSpEl1;
        P2Engine engine(&ops, &regs);
        prepare_el1h(engine);
        engine.set_irq_level(false, true);
        engine.set_irq_level(true, true);
        CHECK(engine.poll_irq());
        CHECK(regs.pc == kVector + 0x300);
    }
    {
        HostOps ops = make_ops(true);
        CpuRegs regs{};
        regs.pc = 0x40080000ULL;
        regs.sp = kSpEl1;
        P2Engine engine(&ops, &regs);
        CHECK(engine.sysreg_write(0xc600, kVector));
        CHECK(engine.sysreg_write(0xda11, 0x40)); /* PSTATE.F set, I clear */
        engine.set_irq_level(false, true);
        engine.set_irq_level(true, true);
        CHECK(engine.poll_irq());
        CHECK(regs.pc == kVector + 0x280); /* FIQ masked, IRQ taken */
    }
}

/* EL0 and EL1t sources select the lower-EL and current-EL-SP_EL0 vector groups. */
void test_lower_el_and_el1t_vectors()
{
    /* EL0: vector +0x480 (IRQ) / +0x500 (FIQ), handler runs on the EL1h bank. */
    {
        constexpr uint64_t kGuest = 0x40080600ULL;
        put32(kGuest, kEret);
        HostOps ops = make_ops(true);
        CpuRegs regs{};
        regs.pc = kGuest;
        regs.sp = kSpEl0; /* EL0 frame runs on SP_EL0 */
        P2Engine engine(&ops, &regs);
        CHECK(engine.sysreg_write(0xc600, kVector));
        CHECK(engine.sysreg_write(0xc208, kSpEl0));  /* SP_EL0 */
        CHECK(engine.sysreg_write(0xe208, kSpEl1));  /* SP_EL1: the handler bank */
        CHECK(engine.sysreg_write(0xc200, 0x0));     /* SPSR_EL1: EL0t, DAIF clear */
        CHECK(engine.sysreg_write(0xc201, kGuest));   /* ELR_EL1 */
        std::string error;
        CHECK(engine.step_one(&error) == 0); /* ERET into EL0 */

        uint64_t el = 0;
        CHECK(engine.sysreg_read(0xc212, &el));
        CHECK(el == 0x0u); /* current EL is EL0 */

        engine.set_irq_level(false, true);
        CHECK(engine.poll_irq());
        CHECK(regs.pc == kVector + 0x480);
        CHECK(regs.sp == kSpEl1); /* handler switched to the EL1h bank */
        uint64_t spsr = 0;
        CHECK(engine.sysreg_read(0xc200, &spsr));
        CHECK((spsr & 0xfu) == 0x0u); /* interrupted state was EL0t */
    }
    {
        constexpr uint64_t kGuest = 0x40080600ULL;
        put32(kGuest, kEret);
        HostOps ops = make_ops(true);
        CpuRegs regs{};
        regs.pc = kGuest;
        P2Engine engine(&ops, &regs);
        CHECK(engine.sysreg_write(0xc600, kVector));
        CHECK(engine.sysreg_write(0xc208, kSpEl0));
        CHECK(engine.sysreg_write(0xe208, kSpEl1)); /* SP_EL1: the handler bank */
        CHECK(engine.sysreg_write(0xc200, 0x0));
        CHECK(engine.sysreg_write(0xc201, kGuest));
        std::string error;
        CHECK(engine.step_one(&error) == 0);
        engine.set_irq_level(true, true);
        CHECK(engine.poll_irq());
        CHECK(regs.pc == kVector + 0x500); /* lower-EL FIQ vector */
    }
    /* EL1t: vector +0x080 (IRQ), handler runs on SP_EL1, ERET restores the SP_EL0 bank. */
    {
        constexpr uint64_t kGuest = 0x40080600ULL;
        put32(kGuest, kEret);
        put32(kVector + 0x80, kEret);
        HostOps ops = make_ops(true);
        CpuRegs regs{};
        regs.pc = kGuest;
        regs.sp = kSpEl0; /* EL1t frame: regs->sp is SP_EL0 */
        P2Engine engine(&ops, &regs);
        CHECK(engine.sysreg_write(0xc600, kVector));
        CHECK(engine.sysreg_write(0xc208, kSpEl0));
        CHECK(engine.sysreg_write(0xe208, kSpEl1)); /* SP_EL1: the handler bank */
        CHECK(engine.sysreg_write(0xc200, 0x4)); /* SPSR_EL1: EL1t, DAIF clear */
        CHECK(engine.sysreg_write(0xc201, kGuest));
        std::string error;
        CHECK(engine.step_one(&error) == 0); /* ERET into EL1t */
        engine.set_irq_level(false, true);
        CHECK(engine.poll_irq());
        CHECK(regs.pc == kVector + 0x080); /* current-EL SP_EL0 group */
        CHECK(regs.sp == kSpEl1);          /* handler on SP_EL1 */
        CHECK(engine.step_one(&error) == 0); /* ERET back into the EL1t frame */
        CHECK(regs.pc == kGuest);
        CHECK(regs.sp == kSpEl0); /* EL1t bank restored */
    }
}

/* External mode leaves the embedded GIC untouched; internal mode keeps working as before. */
void test_gic_isolation()
{
    {
        HostOps ops = make_ops(true);
        CpuRegs regs{};
        P2Engine engine(&ops, &regs);
        uint64_t value = 0;
        CHECK(!engine.mmio_read(0x08000000, 4, &value));  /* GICD is QEMU's */
        CHECK(!engine.mmio_write(0x08000000, 4, 0x12));   /* ... and always is */
        CHECK(!engine.set_irq(33, true));                 /* INTID injection is not ours */
        CHECK(!engine.sysreg_read(0xc662, &value));       /* ICC_HPPIR1_EL1 -> host callback */
        /* ICC writes are forwarded to the host callback (write_sysreg) and never reach the
         * embedded distributor: programming Group 1 here still cannot deliver an INTID. */
        CHECK(engine.sysreg_write(0xc667, 1));            /* ICC_IGRPEN1_EL1 */
        CHECK(!engine.sysreg_read(0xc667, &value));       /* no internal state to read back */
        CHECK(!engine.set_irq(33, true));
        /* A raised external line must not make any internal GIC state observable. */
        engine.set_irq_level(false, true);
        CHECK(!engine.mmio_read(0x08000020, 4, &value));
        CHECK(!engine.sysreg_read(0xc660, &value));
        engine.set_irq_level(false, false);
    }
    {
        /* Internal mode: the same GIC programming as p2_irq_test, plus an external line level
         * that must never be consulted. */
        HostOps ops = make_ops(false);
        CpuRegs regs{};
        regs.pc = 0x40080000ULL;
        regs.sp = kSpEl1;
        P2Engine engine(&ops, &regs);
        CHECK(engine.sysreg_write(0xc600, kVector));
        CHECK(engine.sysreg_write(0xda11, 0));
        CHECK(engine.mmio_write(0x08000084, 4, 1u << 1));  /* SPI33 group 1 */
        CHECK(engine.mmio_write(0x08000104, 4, 1u << 1));  /* SPI33 enable */
        CHECK(engine.mmio_write(0x08000421, 1, 0xa0));     /* SPI33 priority */
        CHECK(engine.sysreg_write(0xc230, 0xf0));          /* ICC_PMR_EL1 */
        CHECK(engine.sysreg_write(0xc667, 1));             /* ICC_IGRPEN1_EL1 */
        CHECK(engine.set_irq(33, true));                   /* internal injection works */

        engine.set_irq_level(true, true); /* latched, but internal mode ignores it */
        CHECK(engine.poll_irq());
        CHECK(regs.pc == kVector + 0x280); /* internal IRQ path: unchanged vector */

        uint64_t elr = 0;
        CHECK(engine.sysreg_read(0xc201, &elr));
        CHECK(elr == 0x40080000ULL);
        engine.set_irq_level(true, false);

        /* With the internal GIC source cleared, the (still latched) external level must not
         * produce a delivery. */
        HostOps ops2 = make_ops(false);
        CpuRegs regs2{};
        regs2.pc = 0x40080000ULL;
        P2Engine engine2(&ops2, &regs2);
        CHECK(engine2.sysreg_write(0xc600, kVector));
        CHECK(engine2.sysreg_write(0xda11, 0));
        engine2.set_irq_level(false, true);
        CHECK(!engine2.poll_irq());
        CHECK(regs2.pc == 0x40080000ULL);
    }
}

/* The C ABI path QEMU links against: xlt_engine_set_irq_level() + the dispatcher's block
 * boundary, with a JIT-compiled guest.  Slice mode is used because a hard run() budget is an
 * error by contract, while a slice reports kSliceBudget and returns 0. */
void test_c_abi_block_boundary()
{
    constexpr uint64_t kGuest = 0x40080200ULL;
    /* Guest prologue: VBAR_EL1 = kVector, then unmask IRQ (the reset PSTATE has DAIF set). */
    put32(kGuest + 0, kMovzX0_4000);
    put32(kGuest + 4, kMovkX0_4008_16);
    put32(kGuest + 8, kMsrVbarEl1X0);
    put32(kGuest + 12, kDaifclrI);
    put32(kGuest + 16, kBranchSelf);
    put32(kVector + 0x280, kBranchSelf); /* handler spins: the PC stays on the vector */

    xlt_host_ops cops = make_c_ops(true);
    xlt_engine *engine = xlt_engine_create(&cops);
    CHECK(engine != nullptr);
    char error[256] = {};
    CHECK(xlt_engine_init(engine, error, sizeof(error)) == 0);

    xlt_cpu_regs regs{};
    regs.pc = kGuest;
    regs.sp = kSpEl1;
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);
    int reason = -1;
    CHECK(xlt_engine_run_vcpu(engine, 0, 8, &reason, error, sizeof(error)) == 0);
    CHECK(reason == 1); /* kSliceBudget */
    CHECK(regs.pc == kGuest + 16); /* prologue done, spinning on the self-branch */

    /* Raising the line alone must not act until the dispatcher's block boundary. */
    xlt_engine_set_irq_level(engine, 0, 1);
    CHECK(xlt_engine_run_vcpu(engine, 0, 4, &reason, error, sizeof(error)) == 0);
    CHECK(regs.pc == kVector + 0x280); /* VBAR_EL1 + 0x280 from the block boundary */

    xlt_engine_set_irq_level(engine, 0, 0);
    xlt_engine_destroy(engine);

    /* Internal mode: the caller's level is ignored so the embedded GIC is the only source. */
    xlt_host_ops cops2 = make_c_ops(false);
    xlt_engine *engine2 = xlt_engine_create(&cops2);
    CHECK(engine2 != nullptr);
    CHECK(xlt_engine_init(engine2, error, sizeof(error)) == 0);
    xlt_cpu_regs regs2{};
    regs2.pc = kGuest;
    regs2.sp = kSpEl1;
    CHECK(xlt_engine_add_vcpu(engine2, &regs2) == 0);
    xlt_engine_set_irq_level(engine2, 0, 1); /* no-op: internal GIC mode */
    int reason2 = -1;
    CHECK(xlt_engine_run_vcpu(engine2, 0, 8, &reason2, error, sizeof(error)) == 0);
    CHECK(regs2.pc == kGuest + 16); /* the latched line never becomes an exception */
    xlt_engine_destroy(engine2);
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr) {
        return 2;
    }

    test_irq_el1h();
    test_irq_eret_roundtrip();
    test_irq_while_in_exception();
    test_fiq_vectors_and_priority();
    test_lower_el_and_el1t_vectors();
    test_gic_isolation();
    test_c_abi_block_boundary();

    std::free(g_ram);
    if (failures != 0) {
        std::fprintf(stderr, "p2_extirq_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_extirq_test: %d checks passed\n", checks);
    return 0;
}
