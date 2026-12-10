// SPDX-License-Identifier: MIT
/*
 * irq_bank_test.cpp — IRQ entry/exit stack-bank audit for the four architectural
 * sources: EL1h with the MMU off (firmware), EL1h with the MMU on (kernel),
 * EL1t (kernel on SP_EL0) and EL0 (user).
 *
 * For every source the test drives a real IRQ through the P2 engine, checks the
 * architectural entry state (vector, saved SPSR/ELR, handler bank) and then
 * checks that ERET restores the interrupted thread byte-for-byte: x0..x30, NZCV,
 * PC and the SP bank the thread was running on.
 */
#include "p2.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace xlt;

namespace
{

int checks = 0;
int failures = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 4ULL << 20;
constexpr uint64_t kEntry = 0x40001000ULL;
constexpr uint64_t kVbar = 0x40002000ULL;
constexpr uint64_t kTable = 0x40003000ULL;
constexpr uint64_t kSpEl1 = 0x40004000ULL;
constexpr uint64_t kSpEl0 = 0x40005000ULL;

constexpr uint32_t kNop = 0xd503201fu;
constexpr uint32_t kEret = 0xd69f03e0u;

uint8_t *g_ram = nullptr;

uint64_t read_mem(void *, uint64_t, unsigned)
{
    return 0;
}

void write_mem(void *, uint64_t, uint64_t, unsigned) {}

void fatal(void *, const char *, int)
{
    std::abort();
}

void poke32(uint64_t pa, uint32_t value)
{
    std::memcpy(g_ram + (pa - kRamBase), &value, sizeof(value));
}

void setup_gic(P2Engine &p2)
{
    uint64_t value = 0;
    CHECK(p2.mmio_write(0x08000000, 4, 0x12)); /* ARE_NS | EnableGrp1NS */
    CHECK(p2.mmio_write(0x080b0080, 4, 1u << 27)); /* GICR_IGROUPR0: PPI 27 -> Group 1 */
    CHECK(p2.mmio_write(0x080b0100, 4, 1u << 27)); /* GICR_ISENABLER0 */
    CHECK(p2.mmio_write(0x080b0400 + 27, 1, 0xa0)); /* GICR_IPRIORITYR[27] */
    CHECK(p2.sysreg_write(0xc230, 0xf0));           /* ICC_PMR_EL1 */
    CHECK(p2.sysreg_write(0xc667, 1));              /* ICC_IGRPEN1_EL1 */
    CHECK(p2.mmio_read(0x080b0200, 4, &value));
    CHECK(value == 0);
}

/* Identity-map the first gigabyte with one level-1 block descriptor. */
void setup_identity_mmu(P2Engine &p2)
{
    uint64_t *table = reinterpret_cast<uint64_t *>(g_ram + (kTable - kRamBase));
    std::memset(table, 0, 512 * sizeof(uint64_t));
    table[1] = 0x40000000ULL | 0x405ULL; /* VA 0x40000000 -> PA 0x40000000, block, AF, AttrIdx 0 */
    CHECK(p2.sysreg_write(0xc100, kTable));      /* TTBR0_EL1 */
    CHECK(p2.sysreg_write(0xc102, 25));          /* TCR_EL1: T0SZ=25 (39-bit VA), 4 KiB granule */
    CHECK(p2.sysreg_write(0xc510, 0xff));        /* MAIR_EL1: normal, write-back */
    CHECK(p2.sysreg_write(0xc080, 0x30d00805ULL)); /* SCTLR_EL1: M=1, C=1, I=1 */
}

void seed_banks(P2Engine &p2)
{
    CHECK(p2.pstate_write(0x05, 1)); /* SPSel=1: SP_EL1 */
    p2.sp_write(kSpEl1);
    CHECK(p2.pstate_write(0x05, 0)); /* SPSel=0: SP_EL0 */
    p2.sp_write(kSpEl0);
}

void setup_program(P2Engine &p2, unsigned vector_offset)
{
    poke32(kEntry, kNop);
    poke32(kEntry + 4, kNop);
    poke32(kVbar + vector_offset, kNop);
    poke32(kVbar + vector_offset + 4, kEret);
    CHECK(p2.sysreg_write(0xc600, kVbar)); /* VBAR_EL1 */
}

/* Run one source context through an IRQ and ERET, and audit both sides. */
void audit(bool mmu_on, int source) /* source: 0 = EL1h, 1 = EL1t, 2 = EL0 */
{
    const int failures_before = failures;
    const unsigned vector_offset = source == 2 ? 0x480u : (source == 1 ? 0x080u : 0x280u);
    const uint32_t source_m = source == 2 ? 0u : (source == 1 ? 4u : 5u);
    const char *name = source == 2 ? "EL0" : (source == 1 ? "EL1t" : "EL1h");

    uint8_t *ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (ram == nullptr) {
        std::fprintf(stderr, "FAIL out of memory\n");
        failures++;
        return;
    }
    g_ram = ram;

    HostOps ops;
    ops.ram = ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;

    CpuRegs regs{};
    P2Engine p2(&ops, &regs);

    setup_gic(p2);
    if (mmu_on)
        setup_identity_mmu(p2);
    setup_program(p2, vector_offset);
    seed_banks(p2);
    CHECK(p2.pstate_write(0x1f, 2)); /* DAIFClr #2: unmask IRQ */

    regs.pc = kEntry;
    for (unsigned i = 0; i < 31; i++)
        regs.x[i] = 0x1111000000000000ULL | i;
    regs.nzcv = 0x90000000u; /* N and C set */

    if (source == 2) {
        CHECK(p2.sysreg_write(0xc200, 0x0)); /* SPSR_EL1: EL0t */
        CHECK(p2.sysreg_write(0xc201, kEntry)); /* ELR_EL1 */
        p2.eret();
    } else if (source == 1) {
        CHECK(p2.pstate_write(0x05, 0)); /* SPSel=0 -> EL1t */
    } else {
        CHECK(p2.pstate_write(0x05, 1)); /* SPSel=1 -> EL1h */
    }
    CHECK(!mmu_on || p2.mmu_on());

    /* Raise the virtual timer PPI (27) and let the engine take the IRQ before
     * executing the first guest instruction. */
    CHECK(p2.mmio_write(0x080b0200, 4, 1u << 27)); /* GICR_ISPENDR0 */

    const uint64_t x_before[31] = {};
    uint64_t expected[31];
    std::memcpy(expected, regs.x, sizeof(expected));
    const uint32_t nzcv_before = regs.nzcv;
    (void)x_before;

    uint64_t executed = 0;
    std::string error;
    /* Phase 1: run through the IRQ entry and the first handler instruction, then
     * stop right before ERET so the architectural entry state can be audited. */
    char stop[32];
    std::snprintf(stop, sizeof(stop), "0x%llx", (unsigned long long)(kVbar + vector_offset + 4));
    setenv("XLT_STOP_PC", stop, 1);
    CHECK(p2.run(64, &executed, &error) == 0);

    uint64_t spsr = 0, elr = 0;
    CHECK(p2.sysreg_read(0xc200, &spsr));
    CHECK(p2.sysreg_read(0xc201, &elr));
    CHECK(regs.halted == 1);
    CHECK(regs.pc == kVbar + vector_offset + 4); /* entry, then one handler NOP */
    CHECK((spsr & 0xfu) == source_m);
    CHECK(elr == kEntry);
    CHECK(regs.sp == kSpEl1);

    /* Phase 2: disable the still-pending PPI, then ERET back into the interrupted
     * thread and execute its first NOP; the engine stops at the next PC so the
     * restored bank and all GPRs can be compared byte-for-byte. */
    CHECK(p2.mmio_write(0x080b0180, 4, 1u << 27)); /* GICR_ICENABLER0 */
    char stop2[32];
    std::snprintf(stop2, sizeof(stop2), "0x%llx", (unsigned long long)(kEntry + 4));
    setenv("XLT_STOP_PC", stop2, 1);
    regs.halted = 0;
    const int rc2 = p2.run(64, &executed, &error);
    CHECK(rc2 == 0);
    CHECK(regs.pc == kEntry + 4);
    CHECK(regs.sp == (source == 0 ? kSpEl1 : kSpEl0));
    CHECK(regs.nzcv == nzcv_before);
    for (unsigned i = 0; i < 31; i++)
        CHECK(regs.x[i] == expected[i]);

    std::fprintf(stderr, "irq_bank: %s%s %s (%d checks)\n", name, mmu_on ? "+mmu" : "",
                 failures == failures_before ? "ok" : "FAILED", checks - failures_before);
    std::free(ram);
    g_ram = nullptr;
}

} // namespace

int main()
{
    audit(false, 0); /* EL1h, MMU off: firmware phase */
    audit(true, 0);  /* EL1h, MMU on: kernel phase */
    audit(false, 1); /* EL1t: kernel on SP_EL0 */
    audit(false, 2); /* EL0: user */

    if (failures != 0) {
        std::fprintf(stderr, "irq_bank_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::fprintf(stderr, "irq_bank_test: %d/%d checks passed\n", checks, checks);
    return 0;
}
