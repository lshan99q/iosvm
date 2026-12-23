// SPDX-License-Identifier: MIT
/*
 * p2_idregs_test — pin the Cortex-A76 identification registers exposed by the P2 engine.
 *
 * EDK2 reads these before it builds its page tables. A zero fallback silently changes feature
 * detection and sends the firmware down a different path, so keep the values aligned with
 * QEMU 8.2.2's `-M virt,gic-version=3 -cpu cortex-a76` model.
 */
#include "p2.h"

#include <cstdint>
#include <cstdio>

namespace
{

int failures = 0;
int checks = 0;

void check(bool condition, const char *what)
{
    checks++;
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

uint64_t read_reg(xlt::P2Engine &engine, uint32_t reg)
{
    uint64_t value = 0;
    check(engine.sysreg_read(reg, &value), "sysreg_read returned true");
    return value;
}

} // namespace

int main()
{
    xlt::HostOps host{};
    xlt::CpuRegs regs{};
    xlt::P2Engine engine(&host, &regs);

    check(read_reg(engine, 0xc005) == 0x80000000ull, "MPIDR_EL1");
    check(read_reg(engine, 0xc020) == 0x1100000011110012ull, "ID_AA64PFR0_EL1");
    check(read_reg(engine, 0xc021) == 0x10, "ID_AA64PFR1_EL1");
    check(read_reg(engine, 0xc028) == 0x10305408, "ID_AA64DFR0_EL1");
    check(read_reg(engine, 0xc029) == 0, "ID_AA64DFR1_EL1");
    check(read_reg(engine, 0xc030) == 0x0000100000210120ull, "ID_AA64ISAR0_EL1");
    check(read_reg(engine, 0xc031) == 0x100000, "ID_AA64ISAR1_EL1");
    check(read_reg(engine, 0xc038) == 0x101122, "ID_AA64MMFR0_EL1");
    check(read_reg(engine, 0xc039) == 0x10212122, "ID_AA64MMFR1_EL1");
    check(read_reg(engine, 0xc03a) == 0x1011, "ID_AA64MMFR2_EL1");
    check(read_reg(engine, 0xc03b) == 0, "ID_AA64MMFR3_EL1");
    check(read_reg(engine, 0xc000) == 0x414fd0b1, "MIDR_EL1");
    check(read_reg(engine, 0xc006) == 0, "REVIDR_EL1");
    check(read_reg(engine, 0xd801) == 0x8444c004, "CTR_EL0");
    check(read_reg(engine, 0xd807) == 4, "DCZID_EL0");
    check(read_reg(engine, 0xc801) == 0x82000023, "CLIDR_EL1");
    check(read_reg(engine, 0xc800) == 0x701fe01a, "CCSIDR_EL1");
    check(read_reg(engine, 0xc082) == 0, "CPACR_EL1 reset");
    check(engine.sysreg_write(0xc082, 0x300000), "CPACR_EL1 write");
    check(read_reg(engine, 0xc082) == 0x300000, "CPACR_EL1 round-trip");
    check(engine.sysreg_write(0xc684, 0x12345678), "TPIDR_EL1 write");
    check(read_reg(engine, 0xc684) == 0x12345678, "TPIDR_EL1 round-trip");
    check(engine.sysreg_write(0xda20, 0x03000000), "FPCR write");
    check(read_reg(engine, 0xda20) == 0x03000000, "FPCR round-trip");
    check(engine.sysreg_write(0xda21, 0x10), "FPSR write");
    check(read_reg(engine, 0xda21) == 0x10, "FPSR round-trip");
    check(read_reg(engine, 0xc608) == 0, "ISR_EL1");
    check(engine.sysreg_write(0xc213, 0x400000), "PAN write");
    check(read_reg(engine, 0xc213) == 0x400000, "PAN round-trip");
    check(engine.sysreg_write(0xda13, 0), "PAN write (MSR encoding)");
    check(read_reg(engine, 0xc213) == 0, "PAN clear via MSR encoding");
    check(read_reg(engine, 0xc3a0) == 0, "PAR_EL1");
    check(read_reg(engine, 0xc081) == 0, "ACTLR_EL1");
    check(read_reg(engine, 0xc807) == 0, "AIDR_EL1");
    check(engine.sysreg_write(0xc681, 0xabc), "CONTEXTIDR_EL1 write");
    check(read_reg(engine, 0xc681) == 0xabc, "CONTEXTIDR_EL1 round-trip");
    check(read_reg(engine, 0xde83) == 0, "TPIDRRO_EL0 reset");
    /* TPIDRRO_EL0 is PL0_RO but writable from EL1 (QEMU: .access = PL0_RW, plain field).
     * iBoot stores its per-CPU thread pointer here and asserts when it reads back zero. */
    check(engine.sysreg_write(0xde83, 0x000000007040fda0ull), "TPIDRRO_EL0 write");
    check(read_reg(engine, 0xde83) == 0x000000007040fda0ull, "TPIDRRO_EL0 round-trip");
    check(read_reg(engine, 0xc663) == 7, "ICC_BPR1 reset");

    /* ISR_EL1 must reflect pending physical IRQ (bit 7 = 0x80) and FIQ (bit 6 = 0x40)
     * in external-GIC mode, even when interrupts are masked (XNU's WFE idle/wait loops
     * poll MRS ISR_EL1 with DAIF masked to detect wake-up interrupts). */
    {
        xlt::HostOps ext_host{};
        ext_host.external_gic = 1;
        xlt::CpuRegs ext_regs{};
        xlt::P2Engine ext_engine(&ext_host, &ext_regs);
        check(read_reg(ext_engine, 0xc608) == 0, "ISR_EL1 ext initial 0");
        ext_engine.set_irq_level(false, true);
        check(read_reg(ext_engine, 0xc608) == 0x80ull, "ISR_EL1 ext IRQ pending");
        ext_engine.set_irq_level(true, true);
        check(read_reg(ext_engine, 0xc608) == 0xc0ull, "ISR_EL1 ext IRQ+FIQ pending");
        ext_engine.set_irq_level(false, false);
        check(read_reg(ext_engine, 0xc608) == 0x40ull, "ISR_EL1 ext FIQ pending");
        ext_engine.set_irq_level(true, false);
        check(read_reg(ext_engine, 0xc608) == 0, "ISR_EL1 ext cleared");
    }

    if (failures != 0) {
        std::fprintf(stderr, "p2_idregs_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("p2_idregs_test: %d checks passed\n", checks);
    return 0;
}
