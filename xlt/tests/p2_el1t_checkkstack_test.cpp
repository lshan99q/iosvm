// SPDX-License-Identifier: MIT
/*
 * p2_el1t_checkkstack_test.cpp — M1.32 (t111): engine-side audit of the vCPU1 EL1t
 * sync-vector CHECK_KERNEL_STACK branch (t112/t107 evidence, link 0x8cac000..0x8cac07c).
 *
 * vCPU1's last exception before its panic spin was a nested data abort taken inside the
 * EL1t synchronous vector: the EC=0x25 branch reads SP_EL0 and TPIDR_EL1, checks SP_EL0
 * against cpu_data->cpu_intstack_top (TPIDR_EL1+0x140), and if SP_EL0 is not in the current
 * thread's 16 KiB kernel stack it falls through to the thread pointer (TPIDR_EL1+0x198) and
 * cpu_data->cpu_active_thread (thread+0x18).  With the thread pointer reading 0 the load
 * faults at FAR=0x18 with ESR=0x96000005 (EC=0x25, ISV=0, WnR=0, DFSC=0x05) from EL1h
 * (SPSR=0x804013c5 in the full XNU state).
 *
 * This test locks down the engine state transitions that branch depends on:
 *   1. PSCI CPU_ON reset state: TPIDR_EL1=SP_EL0=SP_EL1=0, pstate=0x3c5.
 *   2. SPSel / SP bank switching: mrs sp_el0, mrs sp_el1, mrs tpidr_el1 across SPSel
 *      changes; the active SP follows the bank.
 *   3. An EL1t data abort enters VBAR+0x000 on SP_EL1, saves SPSR with M=4 (EL1t) and
 *      ELR=faulting pc; the handler's mrs sp_el0 still reads the interrupted SP_EL0 bank
 *      and mrs tpidr_el1 the per-engine TPIDR_EL1.
 *   4. The handler reading [tpidr_el1+0x198]=0 and then [0+0x18] raises a precise data
 *      abort: FAR=0x18, ESR=0x96000005 (EC=0x25, DFSC=5, read), ELR=the faulting pc, and
 *      since the handler runs at EL1h it takes VBAR+0x200 with SPSR M=5 (PAN/SSBS/DAIF per
 *      SCTLR_EL1.SPAN/DSSBS) — the exact shape of the t112 vCPU1 forensics.
 *
 * Case 4 uses a 16 KiB-granule page table (TCR_EL1.TG0=0b10) with RAM at 128 GiB, VA 0x18
 * hitting an invalid L1 entry, so the fault level is the same (translation fault, level 1)
 * as the QEMU/xlt run.
 */
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace xlt;

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kCode = kRamBase + 0x80000ULL;
constexpr uint64_t kVec = kRamBase + 0x84000ULL; /* VBAR_EL1 (1 KiB aligned) */
constexpr uint64_t kSpEl0 = kRamBase + 0x81000ULL;
constexpr uint64_t kSpEl1 = kRamBase + 0x82000ULL;
constexpr uint64_t kCpuData = kRamBase + 0x90000ULL; /* fake cpu_data_t */
constexpr uint64_t kIntStackTop = kRamBase + 0xa0000ULL;

constexpr uint32_t kHlt = 0xd4400000u;
constexpr uint32_t kMsrSpsel0 = 0xd50040bfu; /* msr spsel, #0 -> EL1t */
constexpr uint32_t kMsrSpsel1 = 0xd50041bfu; /* msr spsel, #1 -> EL1h */
constexpr uint32_t kMsrPan1 = 0xd500419fu;   /* msr pan, #1 */
constexpr uint32_t kLdrX0X1 = 0xf9400020u;   /* ldr x0, [x1] */
constexpr uint32_t kMrsSpEl0X0 = 0xd5384100u;
constexpr uint32_t kMrsTpidrEl1X1 = 0xd538d081u;
constexpr uint32_t kMrsSpEl0X3 = 0xd5384103u;
constexpr uint32_t kMrsSpEl1X2 = 0xd53c4102u;
constexpr uint32_t kMrsSpsrX3 = 0xd5384003u;
constexpr uint32_t kMrsElrX4 = 0xd5384024u;
constexpr uint32_t kMrsSpsrX10 = 0xd538400au;
constexpr uint32_t kMrsEsrX11 = 0xd538520bu;
constexpr uint32_t kMrsElrX12 = 0xd538402cu;
constexpr uint32_t kMrsFarX14 = 0xd538600eu;
constexpr uint32_t kLdrX1X1_198 = 0xf940cc21u; /* ldr x1, [x1, #0x198] */
constexpr uint32_t kLdrX2X1_18 = 0xf9400c22u;  /* ldr x2, [x1, #0x18] */

constexpr uint32_t movz_hw(uint32_t rt, uint16_t imm, unsigned hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | rt;
}

void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_el1t_checkkstack_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}
void halt(void *, CpuRegs *regs) { regs->halted = true; }
uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}

struct Fixture {
    uint64_t base;
    std::vector<uint8_t> ram;
    HostOps ops{};

    explicit Fixture(uint64_t base_ = kRamBase, uint64_t size = kRamSize)
        : base(base_), ram(static_cast<size_t>(size), 0)
    {
        ops.ram = ram.data();
        ops.ram_base = base;
        ops.ram_size = size;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
        ops.semihost = halt;
        /* No host MMIO windows: with the built-in -M xlt map the pflash window starts at
         * address 0, so a NULL-page load like [0, #0x18] would be "valid" (and read 0)
         * instead of taking the data abort this test is about. */
        static const HostOps::MmioRegion kNoMmio[1] = {{0, 0}};
        ops.mmio_regions = kNoMmio;
        ops.mmio_region_count = 0;
    }
    void put32(uint64_t pa, uint32_t w)
    {
        std::memcpy(ram.data() + (pa - base), &w, 4);
    }
    void put64(uint64_t pa, uint64_t v)
    {
        std::memcpy(ram.data() + (pa - base), &v, 8);
    }
};

/* 1. PSCI CPU_ON (reset_for_cpu_on) leaves every per-CPU bank zero and pstate EL1h+DAIF. */
void test_cpu_on_reset_state()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    engine.reset_for_cpu_on();
    CHECK(engine.pstate() == 0x3c5u);
    uint64_t v = ~0ULL;
    CHECK(engine.sysreg_read(0xc684, &v) && v == 0); /* TPIDR_EL1 */
    CHECK(engine.sysreg_read(0xc208, &v) && v == 0); /* SP_EL0 */
    CHECK(engine.sysreg_read(0xe208, &v) && v == 0); /* SP_EL1 */
    CHECK(!engine.guarded());
}

/* 2. SPSel switches the active bank; mrs sp_el0/sp_el1/tpidr_el1 read the right fields. */
void test_el1t_bank_switch_and_mrs()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    uint64_t pc = kCode;
    f.put32(pc, kMsrSpsel0); pc += 4;          /* EL1t: active bank becomes SP_EL0 */
    f.put32(pc, kMrsSpEl0X0); pc += 4;         /* x0 = SP_EL0 */
    f.put32(pc, kMrsTpidrEl1X1); pc += 4;      /* x1 = TPIDR_EL1 */
    f.put32(pc, kMrsSpEl1X2); pc += 4;         /* x2 = SP_EL1 bank */
    f.put32(pc, kMsrSpsel1); pc += 4;          /* back to EL1h */
    f.put32(pc, kMrsSpEl0X3); pc += 4;         /* x3 = SP_EL0 still */
    f.put32(pc, kHlt);

    CHECK(engine.sysreg_write(0xc600, kVec));
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL));
    CHECK(engine.sysreg_write(0xc684, kCpuData)); /* TPIDR_EL1 */
    CHECK(engine.sysreg_write(0xc208, kSpEl0));   /* SP_EL0 bank */
    CHECK(engine.sysreg_write(0xe208, kSpEl1));   /* SP_EL1 bank (also regs.sp: EL1h) */
    engine.activate();

    regs.pc = kCode;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(100, &executed, &err) == 0);
    CHECK(err.empty());
    CHECK(regs.halted);
    CHECK(regs.x[0] == kSpEl0);
    CHECK(regs.x[1] == kCpuData);
    CHECK(regs.x[2] == kSpEl1);
    CHECK(regs.x[3] == kSpEl0);
    CHECK(regs.sp == kSpEl1); /* after spsel, #1 the active SP is the EL1 bank again */
}

/* 3. EL1t data abort -> VBAR+0x000 on SP_EL1 with SPSR M=4; handler reads the saved SP_EL0
 *    bank and the per-engine TPIDR_EL1; the null thread-pointer deref is a precise data
 *    abort from EL1h (VBAR+0x200) with FAR=0x18 and ESR=0x96000005. */
void test_el1t_check_kernel_stack_nested_fault()
{
    /* RAM at 128 GiB so VA 0x18 indexes L1[0] (invalid) -> translation fault level 1. */
    constexpr uint64_t HB = 0x2000000000ULL;
    Fixture f(HB);
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    const uint64_t code = HB + 0x80000ULL;
    const uint64_t vec = HB + 0x84000ULL;
    const uint64_t sp0 = HB + 0x81000ULL;
    const uint64_t sp1 = HB + 0x82000ULL;
    const uint64_t cpu_data = HB + 0x90000ULL;
    const uint64_t int_top = HB + 0xa0000ULL;
    const uint64_t l0 = HB + 0xc0000ULL; /* 16 KiB-granule page tables */
    const uint64_t l1 = HB + 0xc4000ULL;
    const uint64_t l2 = HB + 0xc8000ULL;

    /* Guest (starts EL1h in the test's pstate): PAN=1, drop to EL1t, load from an unmapped
     * address -> EL1t sync vector. */
    uint64_t pc = code;
    f.put32(pc, kMsrPan1); pc += 4;
    f.put32(pc, kMsrSpsel0); pc += 4;
    f.put32(pc, movz_hw(1, 0x5000, 1)); pc += 4; /* x1 = 0x50000000 (unmapped) */
    const uint64_t fault_pc = pc;
    f.put32(pc, kLdrX0X1); pc += 4;
    f.put32(pc, kHlt);

    /* EL1t sync vector (VBAR+0x000): the CHECK_KERNEL_STACK EC=0x25 reads. */
    uint64_t v = vec;
    f.put32(v, kMrsSpEl0X0); v += 4;
    f.put32(v, kMrsTpidrEl1X1); v += 4;
    f.put32(v, kMrsSpsrX3); v += 4;
    f.put32(v, kMrsElrX4); v += 4;
    f.put32(v, kLdrX1X1_198); v += 4; /* x1 = cpu_data->thread == 0 */
    const uint64_t nested_pc = v;
    f.put32(v, kLdrX2X1_18); v += 4;  /* ldr x2, [0, #0x18] -> data abort */
    f.put32(v, kHlt);

    /* EL1h sync vector (VBAR+0x200): records the nested exception state and stops. */
    uint64_t h = vec + 0x200;
    f.put32(h, kMrsSpsrX10); h += 4;
    f.put32(h, kMrsEsrX11); h += 4;
    f.put32(h, kMrsElrX12); h += 4;
    f.put32(h, kMrsFarX14); h += 4;
    f.put32(h, kHlt);

    /* Fake cpu_data_t: interrupt-stack top at +0x140, NULL thread pointer at +0x198. */
    f.put64(cpu_data + 0x140, int_top);
    f.put64(cpu_data + 0x198, 0);

    /* 16 KiB-granule page tables (T0SZ=16 -> 48-bit VA): L0 has one index bit, so L0[0] ->
     * L1; L1[2] maps 128 GiB (the RAM window; VA 0x18 hits L1[0]=0 -> fault level 1) to
     * L2[0] = one 32 MiB identity block (AF|SH inner|block). */
    f.put64(l0 + 0 * 8, l1 | 3);
    f.put64(l1 + 2 * 8, l2 | 3);
    f.put64(l2 + 0 * 8, HB | (1ULL << 10) | (3ULL << 8) | 1);

    CHECK(engine.sysreg_write(0xc600, vec));
    /* SCTLR_EL1: M=1 plus SPAN (bit 23) and DSSBS (bit 44), so the handler's SPSR keeps
     * PAN and SSBS the way the t112 forensics shows. */
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL | 1ULL | (1ULL << 23) | (1ULL << 44)));
    /* TCR_EL1: T0SZ=16, TG0=16K, IPS=5 (48-bit PA: the tables and the 128 GiB RAM
     * window live above 32 bits, and QEMU raises an address size fault at level 0 when
     * the TTBR base is wider than TCR.IPS/PARANGE). */
    CHECK(engine.sysreg_write(0xc102, 16ULL | (2ULL << 14) | (5ULL << 32)));
    CHECK(engine.sysreg_write(0xc100, l0));                   /* TTBR0_EL1 */
    CHECK(engine.sysreg_write(0xc684, cpu_data));
    CHECK(engine.sysreg_write(0xc208, sp0));
    CHECK(engine.sysreg_write(0xe208, sp1));
    engine.activate();

    regs.pc = code;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(200, &executed, &err) == 0);
    CHECK(err.empty());
    CHECK(regs.halted);

    /* First delivery: EL1t sync vector, ELR=faulting pc, SPSR M=4 (EL1t) with PAN/DAIF.
     * (SSBS is not set in the interrupted EL1t context: DSSBS only seeds it on entry.) */
    CHECK(regs.x[3] == 0x004003c4ULL);
    CHECK(regs.x[4] == fault_pc);
    /* The handler runs on SP_EL1 and mrs sp_el0 reads the interrupted SP_EL0 bank. */
    CHECK(regs.x[0] == sp0);
    CHECK(regs.x[1] == 0); /* cpu_data+0x198 (thread pointer) */
    /* Nested precise data abort from EL1h: FAR=0x18, ESR=0x96000005 (read, DFSC=5),
     * ELR=ldr pc, SPSR M=5 with PAN/SSBS/DAIF. */
    CHECK(regs.x[14] == 0x18);
    CHECK(regs.x[11] == 0x96000005ULL);
    CHECK(regs.x[12] == nested_pc);
    CHECK(regs.x[10] == 0x004013c5ULL);
    CHECK(regs.sp == sp1); /* the nested handler also runs on the EL1 stack */
}

} // namespace

int main()
{
    test_cpu_on_reset_state();
    test_el1t_bank_switch_and_mrs();
    test_el1t_check_kernel_stack_nested_fault();

    if (g_failures != 0) {
        std::fprintf(stderr, "p2_el1t_checkkstack_test: %d/%d checks failed\n", g_failures,
                     g_checks);
        return 1;
    }
    std::printf("p2_el1t_checkkstack_test: %d checks passed\n", g_checks);
    return 0;
}
