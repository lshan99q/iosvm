// SPDX-License-Identifier: MIT
/*
 * p2_cpu_on_reset_test — reset state of a secondary vCPU brought up by PSCI CPU_ON.
 *
 * TCG's arm_set_cpu_on_async_work() runs cpu_reset() on the target and, for an
 * ARM_FEATURE_GXF (apple-gxf / vresearch101) CPU, enables CPACR_EL1.FPEN right
 * after.  On that CPU model reset SCTLR_EL1 is 0x00c50838 (aarch64_a57_initfn)
 * and VBAR_EL1 is 0.  The P2 engine used to leave SCTLR at 0x30d00800, seed an
 * AP's VBAR from the boot engine's current vector base (so an early AP exception
 * entered CPU0's kernel vectors), and reset CPACR_EL1 to 0 (so the AP's GENTER
 * path trapped on its first FP/SIMD instruction).  Pin the corrected reset values
 * and the zeroed VBAR seed here.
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
    if (!engine.sysreg_read(reg, &value)) {
        std::fprintf(stderr, "FAIL: sysreg_read(0x%x) returned false\n", reg);
        failures++;
    }
    checks++;
    return value;
}

} // namespace

int main()
{
    xlt::HostOps host{};
    xlt::CpuRegs boot_regs{};
    xlt::P2Engine boot(&host, &boot_regs);

    /* CPU0 programs its kernel vector base (and a non-reset SCTLR) before the AP starts. */
    check(boot.sysreg_write(0xc600, 0xfffffe0008cab000ULL), "boot VBAR write");
    check(boot.sysreg_write(0xc080, 0x30c51838ULL), "boot SCTLR write");
    check(read_reg(boot, 0xc600) == 0xfffffe0008cab000ULL, "boot VBAR reads back");

    xlt::CpuRegs ap_regs{};
    xlt::P2Engine ap(&host, &ap_regs);
    /* Give the AP stale state (as a second CPU_ON after CPU_OFF would) then reset. */
    check(ap.sysreg_write(0xc600, 0xdeadbeef000ULL), "ap stale VBAR write");
    check(ap.sysreg_write(0xc080, 0x30d00900ULL), "ap stale SCTLR write");
    check(ap.sysreg_write(0xc082, 0ULL), "ap stale CPACR write");
    ap.reset_for_cpu_on();

    check(read_reg(ap, 0xc600) == 0,
          "AP reset VBAR is 0 (never seeded from the boot engine)");
    check(read_reg(ap, 0xc080) == 0x00c50838ULL, "AP reset SCTLR is 0x00c50838");
    check(read_reg(ap, 0xc082) == 0x300000ULL, "AP reset CPACR FPEN=0b11 (0x300000)");
    check(ap.pstate() == 0x3c5u, "AP reset PSTATE is EL1h with DAIF masked");
    check(ap_regs.sp == 0, "AP reset SP register is cleared by the host CpuRegs contract");

    /* The boot engine keeps its programmed VBAR across a reset as well?  TCG resets it
     * to 0; a CPU_ON reset is what the engine models, so check the reset value again
     * after a second CPU_ON of the same vCPU. */
    ap.sysreg_write(0xc600, 0xfffffe0008cab000ULL);
    ap.reset_for_cpu_on();
    check(read_reg(ap, 0xc600) == 0, "AP second CPU_ON reset VBAR is 0 again");

    if (failures != 0) {
        std::fprintf(stderr, "p2_cpu_on_reset_test: %d failure(s) / %d checks\n", failures,
                     checks);
        return 1;
    }
    std::printf("p2_cpu_on_reset_test: pass (%d checks)\n", checks);
    return 0;
}
