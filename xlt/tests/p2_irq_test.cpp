// SPDX-License-Identifier: MIT
/*
 * p2_irq_test.cpp — checks the engine GICv3 model and the device-IRQ ABI.
 *
 * The P2.3 QEMU fixture covers timer and SGI delivery end-to-end. This unit test covers the other
 * half of the contract: a device model injecting a level-sensitive SPI through the same INTID
 * callback that QEMU's PL011 line uses, plus GICD/GICR/ICC register reads.
 */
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

uint64_t read_mem(void *, uint64_t, unsigned)
{
    return 0;
}

void write_mem(void *, uint64_t, uint64_t, unsigned) {}

void fatal(void *, const char *, int)
{
    std::abort();
}

} // namespace

int main()
{
    constexpr uint64_t kRamBase = 0x40000000ULL;
    constexpr uint64_t kRamSize = 1ULL << 20;
    uint8_t *ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (ram == nullptr) {
        return 2;
    }

    HostOps ops;
    ops.ram = ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;

    CpuRegs regs{};
    P2Engine p2(&ops, &regs);

    /* GICD/GICR identity and exact map. */
    uint64_t value = 0;
    CHECK(p2.mmio_read(0x08000000, 4, &value));
    CHECK(value == 0x50ULL); /* DS|ARE, QEMU no-security reset */
    CHECK(p2.mmio_read(0x08000080, 4, &value));
    CHECK(value == 0); /* GICD_IGROUPR0 is RAZ/WI for SGIs/PPIs */
    CHECK(p2.mmio_read(0x080b0080, 4, &value));
    CHECK(value == 0); /* GICR_IGROUPR0 reset is 0, not 0xffffffff */
    CHECK(p2.mmio_read(0x08000004, 4, &value));
    CHECK(value == 0x037a0008ULL);
    CHECK(p2.mmio_read(0x080a0014, 4, &value));
    CHECK(value == 0x6ULL);                 /* WAKER reset: ProcessorSleep|ChildrenAsleep */
    CHECK(p2.mmio_write(0x080a0014, 4, 2)); /* ProcessorSleep set */
    CHECK(p2.mmio_read(0x080a0014, 4, &value));
    CHECK(value == 0x6ULL);
    CHECK(p2.mmio_write(0x080a0014, 4, 0));
    CHECK(p2.mmio_read(0x080a0014, 4, &value));
    CHECK(value == 0);
    CHECK(!p2.mmio_read(0x08010000, 4, &value)); /* outside the GICD frame */

    /* Enable Group 1 and PL011's SPI 33 on the distributor. */
    CHECK(p2.mmio_write(0x08000000, 4, 0x12)); /* ARE_NS | EnableGrp1NS */
    CHECK(p2.mmio_write(0x08000084, 4, 1u << 1));
    CHECK(p2.mmio_write(0x08000104, 4, 1u << 1));
    CHECK(p2.mmio_write(0x08000421, 1, 0xa0)); /* INTID 33 priority */
    CHECK(p2.sysreg_write(0xc230, 0xf0));      /* ICC_PMR_EL1 */
    CHECK(p2.sysreg_write(0xc667, 1));         /* ICC_IGRPEN1_EL1 */

    /* A level-sensitive device raises SPI 33 through the machine callback. */
    CHECK(p2.set_irq(33, true));
    CHECK(p2.sysreg_read(0xc662, &value)); /* ICC_HPPIR1_EL1 */
    CHECK(value == 33);
    /* HPPIR reports the highest pending INTID even when PMR blocks it; IAR does not. */
    CHECK(p2.sysreg_write(0xc230, 0x10));
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 33);
    CHECK(p2.sysreg_read(0xc660, &value));
    CHECK(value == 1023);
    CHECK(p2.sysreg_write(0xc230, 0xf0));
    CHECK(p2.sysreg_read(0xc660, &value)); /* ICC_IAR1_EL1 */
    CHECK(value == 33);
    CHECK(p2.sysreg_write(0xc661, 33)); /* ICC_EOIR1_EL1 */
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 1023); /* no second delivery in the same asserted window */
    CHECK(p2.set_irq(33, false));
    CHECK(p2.set_irq(33, true)); /* fresh level assert window */
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 33);

    /* Timer PPI 27 is a level source: IAR hides it while active, EOI re-asserts
     * it while the line is expired, and a future rearm deasserts it. */
    CHECK(p2.set_irq(33, false));                   /* isolate the PPI27 check */
    CHECK(p2.mmio_write(0x080b0080, 4, 1u << 27));  /* GICR_IGROUPR0 PPI27 group1 */
    CHECK(p2.mmio_write(0x080b0100, 4, 1u << 27));  /* GICR_ISENABLER0 PPI27 */
    CHECK(p2.mmio_write(0x080b0400 + 27, 1, 0xa0)); /* priority PPI27 */
    CHECK(p2.sysreg_write(0xdf19, 1));              /* CNTV_CTL=ENABLE */
    CHECK(p2.sysreg_write(0xdf18, 0));              /* CNTV_TVAL=0: line asserted */
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 27);
    CHECK(p2.sysreg_read(0xc660, &value));
    CHECK(value == 27);
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 1023);               /* active source is not pending, despite asserted line */
    CHECK(p2.sysreg_write(0xc661, 27)); /* EOI */
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 1023);                    /* no second delivery in the same asserted window */
    CHECK(p2.sysreg_write(0xdf18, 1000000)); /* deadline moved into future */
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 1023);              /* rearm deasserts the line */
    CHECK(p2.sysreg_write(0xdf18, 0)); /* fresh assert window */
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 27);

    /* Lowering the line clears the pending bit. */
    CHECK(p2.sysreg_write(0xdf18, 1000000)); /* deassert timer line */
    CHECK(p2.set_irq(33, false));
    CHECK(p2.sysreg_read(0xc662, &value));
    CHECK(value == 1023);

    CHECK(p2.set_irq(300, true) == false);

    /* EL1t IRQ entry: the handler must run on SP_EL1 even though the interrupted
     * frame uses SP_EL0, and ERET must restore the EL1t bank afterwards. */
    {
        constexpr uint64_t kCode = 0x40080000ULL;
        constexpr uint64_t kVector = 0x40080000ULL;
        constexpr uint64_t kScratch = 0x40080100ULL;
        constexpr uint64_t kSpEl0 = 0x40081000ULL;
        constexpr uint64_t kSpEl1 = 0x40082000ULL;
        const uint32_t code[] = {
            0xd50040bfu, 0xd50342ffu, 0xd503207fu, 0x910003e2u,
            0xf9000402u, 0x14000000u}; /* spsel, daifclr, wfi, mov x2,sp, str x2,[x0,#8], b . */
        const uint32_t handler[] = {
            0xd2a10002u, 0xf2803082u, 0x52800043u, 0xb9000043u,
            0x910003e1u, 0xf9000001u, 0xd69f03e0u}; /* disable SPI33, save SP, eret */
        for (size_t i = 0; i < 6; i++) {
            uint64_t w = code[i];
            std::memcpy(ram + (kCode - kRamBase) + i * 4, &w, 4);
        }
        for (size_t i = 0; i < 7; i++) {
            uint64_t w = handler[i];
            std::memcpy(ram + (kVector - kRamBase) + 0x80 + i * 4, &w, 4);
        }
        uint64_t zero = 0;
        std::memcpy(ram + (kScratch - kRamBase), &zero, 8);

        CpuRegs el1t{};
        el1t.sp = kSpEl1;
        el1t.pc = kCode;
        el1t.x[0] = kScratch;
        P2Engine engine(&ops, &el1t);
        CHECK(engine.sysreg_write(0xc600, kVector));
        CHECK(engine.sysreg_write(0xc208, kSpEl0));
        CHECK(engine.mmio_write(0x08000084, 4, 1u << 1));
        CHECK(engine.mmio_write(0x08000104, 4, 1u << 1));
        CHECK(engine.mmio_write(0x08000421, 1, 0xa0));
        CHECK(engine.sysreg_write(0xc230, 0xf0));
        CHECK(engine.sysreg_write(0xc667, 1));
        CHECK(engine.mmio_write(0x08000000, 4, 0x12));
        CHECK(engine.set_irq(33, false));
        CHECK(engine.set_irq(33, true));
        uint64_t executed = 0;
        std::string error;
        (void)engine.run(32, &executed, &error); /* stops at the instruction limit */
        uint64_t observed = 0;
        std::memcpy(&observed, ram + (kScratch - kRamBase), 8);
        uint64_t after_eret = 0;
        std::memcpy(&after_eret, ram + (kScratch - kRamBase) + 8, 8);
        CHECK(observed == kSpEl1);   /* handler ran on SP_EL1, not SP_EL0 */
        CHECK(after_eret == kSpEl0); /* ERET restored the EL1t bank */
    }

    std::free(ram);
    if (failures != 0) {
        std::fprintf(stderr, "p2_irq_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_irq_test: %d checks passed\n", checks);
    return 0;
}
