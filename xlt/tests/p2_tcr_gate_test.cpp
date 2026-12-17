// SPDX-License-Identifier: MIT
/*
 * p2_tcr_gate_test.cpp — TCR gates that QEMU evaluates before it reads a
 * descriptor (target/arm/ptw.c get_phys_addr_lpae() and helper.c
 * aa64_va_parameters()).
 *
 * The SEPOS stage-1 fault that exposed this: SEP vCPU2 executes at
 * 0x6004830 with TCR_EL1 = 0x10000036520a59c
 *   T0SZ=28 EPD0=1 TG0=16K   T1SZ=32 EPD1=0 TG1=16K   IPS=3 E0PD1=1
 * and TTBR0=0.  EPD0 disables the low-half walk, so QEMU raises ESR
 * 0x86000004 (translation fault, level 0) without touching memory.  The
 * xlt walker used to ignore EPD0 and walked TTBR0=0 (BADPHYS at PA 0x18),
 * reporting a level-2 fault (ISS 0x46) instead.
 *
 * Covered:
 *  - the exact SEP TCR: level 0 fault with EPD0=1 even with a valid table;
 *    clearing EPD0 lets the same 16 KiB/36-bit walk succeed;
 *  - EPD1 (high half) and that TTBR0/EPD0 do not affect the other half;
 *  - E0PD0/E0PD1: block EL0 only, EL1 still translates (TCR_EL1.E0PD1=1 in
 *    the SEP TCR with T1SZ=32 lets the EL1 handler at 0xffffffff000074e0
 *    run);
 *  - TxSZ out of range: tsz_oob is a level 0 fault (16K/4K: 16..48, 64K:
 *    12..47 on apple-gxf: FEAT_TTST + FEAT_LVA, no stage-1 LPA2);
 *  - VA in the gap between the two ranges: level 0 fault (48-bit VA
 *    0x0001000000000000 and 42-bit VA 0xfffff00000000000 are not canonical);
 *  - a TTBR base above the output address size (TCR.IPS) is an address size
 *    fault (FSC 0x00, level 0);
 *  - the 32-bit high half of the SEP TCR (TG1=16K, T1SZ=32) translates a
 *    handler address, while the low half is gated by EPD0.
 */
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
constexpr uint64_t kRamSize = 8ULL << 20;

constexpr uint64_t kPteAf = 1ULL << 10;
constexpr uint64_t kPteShInner = 3ULL << 8;
constexpr uint64_t kPteApUser = 1ULL << 6;
constexpr uint64_t kPteApRo = 1ULL << 7;
constexpr uint64_t kPtePage = 3ULL;
constexpr uint64_t kPteTable = 3ULL;

/* TCR_EL1 field helpers. */
constexpr uint64_t tcr_16k(uint64_t t0sz, uint64_t t1sz)
{
    /* TG0 = 0b10 (16 KiB), TG1 = 0b01 (16 KiB). */
    return (t0sz & 0x3f) | (2ULL << 14) | ((t1sz & 0x3f) << 16) | (1ULL << 30);
}
constexpr uint64_t tcr_64k(uint64_t t0sz, uint64_t t1sz)
{
    /* TG0 = 0b01 (64 KiB), TG1 = 0b11 (64 KiB). */
    return (t0sz & 0x3f) | (1ULL << 14) | ((t1sz & 0x3f) << 16) | (3ULL << 30);
}
constexpr uint64_t kTcrEpd0 = 1ULL << 7;
constexpr uint64_t kTcrEpd1 = 1ULL << 23;
constexpr uint64_t kTcrE0pd0 = 1ULL << 55;
constexpr uint64_t kTcrE0pd1 = 1ULL << 56;
constexpr uint64_t tcr_ips(unsigned ips)
{
    return (static_cast<uint64_t>(ips) & 7u) << 32;
}

/* The TCR_EL1 captured by xlt at the SEP vCPU2 fault (t140 EXCREGS):
 * T0SZ=28 EPD0=1 IRGN0=1 ORGN0=1 SH0=2 TG0=16K
 * T1SZ=32 EPD1=0 IRGN1=1 ORGN1=1 SH1=2 TG1=16K
 * IPS=3 E0PD1=1. */
constexpr uint64_t kSepTcr = 0x10000036520a59cULL;

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_tcr_gate_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

/* 16 KiB index at `level`: shift = 14 + 11 * (3 - level). */
unsigned idx16(uint64_t va, int level)
{
    return static_cast<unsigned>((va >> (14 + 11 * (3 - level))) & 0x7ffu);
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

    void write_u64(uint64_t pa, uint64_t v)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &v, 8);
    }
};

void enable_mmu(P2Engine &engine, uint64_t tcr, uint64_t ttbr0, uint64_t ttbr1 = 0)
{
    CHECK(engine.sysreg_write(0xc102, tcr));   /* TCR_EL1 */
    CHECK(engine.sysreg_write(0xc100, ttbr0)); /* TTBR0_EL1 */
    CHECK(engine.sysreg_write(0xc101, ttbr1)); /* TTBR1_EL1 */
    CHECK(engine.sysreg_write(0xc080, 1ULL));  /* SCTLR_EL1.M = 1 */
}

/* 16 KiB / 48-bit VA: L0 (1 index bit) -> L1 -> L2 -> L3 -> page.  Tables are
 * 16 KiB apart so each is granule aligned.  root must be 16-byte aligned. */
void map_16k_48(Fixture &f, uint64_t root, uint64_t va, uint64_t data, uint64_t pte_attrs)
{
    const uint64_t l1 = root + 0x4000;
    const uint64_t l2 = root + 0x8000;
    const uint64_t l3 = root + 0xc000;
    f.write_u64(root + ((va >> 47) & 1) * 8, l1 | kPteTable);
    f.write_u64(l1 + idx16(va, 1) * 8, l2 | kPteTable);
    f.write_u64(l2 + idx16(va, 2) * 8, l3 | kPteTable);
    f.write_u64(l3 + idx16(va, 3) * 8, data | pte_attrs | kPtePage);
}

/* 16 KiB / 36-bit low half (T0SZ=28): start level 2, so the root table is the
 * L2 table itself (16 KiB, 16 KiB aligned; root_table_base keeps 14 bits). */
void map_16k_36(Fixture &f, uint64_t root, uint64_t va, uint64_t data, uint64_t pte_attrs)
{
    const uint64_t l3 = root + 0x4000;
    f.write_u64(root + idx16(va, 2) * 8, l3 | kPteTable);
    f.write_u64(l3 + idx16(va, 3) * 8, data | pte_attrs | kPtePage);
}

/* 16 KiB / 32-bit high half (T1SZ=32): start level 2 with 7 index bits
 * (32 - 25); root is 1 KiB aligned. */
void map_16k_32hi(Fixture &f, uint64_t root, uint64_t va, uint64_t data, uint64_t pte_attrs)
{
    const uint64_t l2 = root + 0x4000;
    const uint64_t l3 = root + 0x8000;
    f.write_u64(root + ((va >> 25) & 0x7f) * 8, l2 | kPteTable);
    f.write_u64(l2 + idx16(va, 3) * 8, data | pte_attrs | kPtePage);
}

/* ------------------------------------------------------------------ */
/* The exact SEP TCR: EPD0=1 gates the low half at level 0. */

void test_sep_tcr_epd0_blocks_low_half()
{
    Fixture f;
    const uint64_t root0 = kRamBase + 0x10000;
    const uint64_t root1 = kRamBase + 0x20000;
    const uint64_t data0 = kRamBase + 0x30000;
    const uint64_t data1 = kRamBase + 0x38000;
    const uint64_t va_lo = 0x6004830ULL;
    const uint64_t va_hi = 0xffffffff000074e0ULL;
    map_16k_36(f, root0, va_lo, data0, kPteAf | kPteShInner);
    map_16k_32hi(f, root1, va_hi, data1, kPteAf | kPteShInner);

    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, kSepTcr, root0, root1);

        /* EPD0=1: the low-half access is a level 0 translation fault before any
         * descriptor read, regardless of the (valid) TTBR0 table. */
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(!engine.mmu_translate_fetch(va_lo, &pa, &fsc));
        CHECK(fsc == 0x04);

        /* The handler half is fine: E0PD1 only gates EL0 and the 32-bit high
         * half translates at EL1 (0xffffffff000074e0 >> 32 is all ones). */
        CHECK(engine.mmu_translate_fetch(va_hi, &pa, &fsc));
        CHECK(pa == data1 + (va_hi & 0x3fffu));

        /* EL0 fetch with E0PD1=1 is a level 0 translation fault. */
        CHECK(engine.sysreg_write(0xc200, 0ULL));
        CHECK(engine.sysreg_write(0xc201, va_hi));
        engine.eret();
        CHECK(!engine.mmu_translate_fetch(va_hi, &pa, &fsc));
        CHECK(fsc == 0x04);
    }

    /* Clearing EPD0 lets the same 36-bit / 16 KiB walk succeed. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, kSepTcr & ~kTcrEpd0, root0, root1);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(engine.mmu_translate_fetch(va_lo, &pa, &fsc));
        CHECK(pa == data0 + 0x830);
    }
}

/* ------------------------------------------------------------------ */
/* EPD0/EPD1 are per half. */

void test_epd_per_half()
{
    Fixture f;
    const uint64_t low_root = kRamBase + 0x10000;
    const uint64_t hi_root = kRamBase + 0x20000;
    const uint64_t low_data = kRamBase + 0x30000;
    const uint64_t hi_data = kRamBase + 0x38000;
    const uint64_t va_lo = 0x40000000ULL;
    const uint64_t va_hi = 0xffff000000000000ULL;
    map_16k_48(f, low_root, va_lo, low_data, kPteAf | kPteShInner);
    map_16k_48(f, hi_root, va_hi, hi_data, kPteAf | kPteShInner);

    /* EPD0=1 blocks the low half; the free high half still translates. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | kTcrEpd0 | tcr_ips(3), low_root, hi_root);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(!engine.mmu_translate_fetch(va_lo, &pa, &fsc));
        CHECK(fsc == 0x04);
        CHECK(engine.mmu_translate_fetch(va_hi, &pa, &fsc));
        CHECK(pa == hi_data);
    }

    /* EPD1=1 blocks the high half; the free low half still translates. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | kTcrEpd1 | tcr_ips(3), low_root, hi_root);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(!engine.mmu_translate_fetch(va_hi, &pa, &fsc));
        CHECK(fsc == 0x04);
        CHECK(engine.mmu_translate_fetch(va_lo, &pa, &fsc));
        CHECK(pa == low_data);
    }
}

/* ------------------------------------------------------------------ */
/* E0PD0/E0PD1: ignored at EL1, a level 0 fault for EL0. */

void test_e0pd_el0_only()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t data = kRamBase + 0x30000;
    const uint64_t va = 0x40000000ULL;
    /* AP[1]=1, AP[2]=1: readable/executable at EL0; AP[1]&!AP[2] would be
     * EL1 execute-never, and E0PD0 is what has to stop the EL0 access. */
    map_16k_48(f, root, va, data, kPteAf | kPteShInner | kPteApUser | kPteApRo);

    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | kTcrE0pd0 | tcr_ips(3), root, 0);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(pa == data);

        /* EL0: the walk is disabled for this half -> level 0 translation fault. */
        CHECK(engine.sysreg_write(0xc200, 0ULL));
        CHECK(engine.sysreg_write(0xc201, va));
        engine.eret();
        CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(fsc == 0x04);
    }

    /* Same page without E0PD0: EL0 fetch succeeds. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | tcr_ips(3), root, 0);
        CHECK(engine.sysreg_write(0xc200, 0ULL));
        CHECK(engine.sysreg_write(0xc201, va));
        engine.eret();
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(pa == data);
    }
}

/* ------------------------------------------------------------------ */
/* TxSZ out of range: tsz_oob is a level 0 fault (16K/4K: 16..48,
 * 64K: 12..47 on apple-gxf). */

void test_tsz_oob()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t data = kRamBase + 0x30000;
    const uint64_t va = 0x40000000ULL;
    map_16k_48(f, root, va, data, kPteAf | kPteShInner);

    /* 16 KiB: T0SZ below 16 (would need stage-1 LPA2) and above 48. */
    for (uint64_t t0sz : {12ULL, 15ULL, 49ULL, 63ULL}) {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(t0sz, 16) | tcr_ips(3), root, root);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(fsc == 0x04);
    }
    /* 16 KiB at the minimum TxSZ=16 is allowed (48-bit VA). */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | tcr_ips(3), root, root);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(pa == data);
    }
    /* 64 KiB: T0SZ below 12 (the LVA minimum) is out of range. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_64k(11, 16) | tcr_ips(3), root, root);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(fsc == 0x04);
    }
    /* 64 KiB with T0SZ=12 (52-bit VA, FEAT_LVA) is allowed.  Tables and the
     * data page are 64 KiB aligned (the 64 KiB index is 13 bits). */
    {
        Fixture g;
        const uint64_t r = kRamBase + 0x10000;
        const uint64_t l2 = kRamBase + 0x20000;
        const uint64_t l3 = kRamBase + 0x30000;
        const uint64_t d = kRamBase + 0x40000;
        const uint64_t va52 = 0x0000100000000000ULL; /* 52-bit low half */
        /* Start level 1: shift 42, 10 index bits; L2 shift 29, L3 shift 16. */
        g.write_u64(r + ((va52 >> 42) & 0x3ff) * 8, l2 | kPteTable);
        g.write_u64(l2 + ((va52 >> 29) & 0x1fff) * 8, l3 | kPteTable);
        g.write_u64(l3 + ((va52 >> 16) & 0x1fff) * 8,
                    d | kPteAf | kPteShInner | kPtePage);
        CpuRegs regs{};
        P2Engine engine(&g.ops, &regs);
        enable_mmu(engine, tcr_64k(12, 16) | tcr_ips(5), r, 0);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(engine.mmu_translate_fetch(va52, &pa, &fsc));
        CHECK(pa == d + (va52 & 0xffffu));
    }
}

/* ------------------------------------------------------------------ */
/* VA in the gap: level 0 translation fault. */

void test_gap_va_level0()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    f.write_u64(root + 0 * 8, root | kPteTable);

    /* 48-bit VA: 0x0001000000000000 has bit 48 set with select=0; 0x00c0...
     * and 0x00ff... have select=1 but bits[63:48] != 0xffff; 0xfffe...
     * has select=0 while bits[63:48] are non-zero. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | tcr_ips(3), root, root);
        for (uint64_t va : {0x0001000000000000ULL, 0x00c0000000000000ULL,
                            0x00ff000000000000ULL, 0xfffe000000000000ULL}) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
            CHECK(fsc == 0x04);
        }
    }
    /* 42-bit high half (T1SZ=22): 0xfffff00000000000 has bits[63:42]=0x3ffffc
     * while the canonical high half needs 22 ones (0xfffffcf000000000 is in
     * the canonical range and is left to the granule tests). */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 22) | tcr_ips(3), root, root);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(!engine.mmu_translate_fetch(0xfffff00000000000ULL, &pa, &fsc));
        CHECK(fsc == 0x04);
    }
}

/* ------------------------------------------------------------------ */
/* TTBR base above the output address size: address size fault (FSC 0x00). */

void test_address_size_fault()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t data = kRamBase + 0x30000;
    const uint64_t va = 0x40000000ULL;
    map_16k_48(f, root, va, data, kPteAf | kPteShInner);

    /* IPS=0 -> 32-bit output: TTBR0=0x1_0000_0000 is above it. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | tcr_ips(0), 0x100000000ULL, 0);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(fsc == 0x00);
    }
    /* IPS=3 -> 42-bit output: TTBR0=0x400_0000_0000 is above it. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | tcr_ips(3), 0x40000000000ULL, 0);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(fsc == 0x00);
    }
    /* IPS=3 with the base inside 42 bits works. */
    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_16k(16, 16) | tcr_ips(3), root, 0);
        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(engine.mmu_translate_fetch(va, &pa, &fsc));
        CHECK(pa == data);
    }
}

/* ------------------------------------------------------------------ */
/* The t132 snapshot TCR (T0SZ=28 EPD0=0 TG0=16K T1SZ=0 EPD1=1 TG1=16K
 * IPS=3) with TTBR0=0: here EPD0 is clear, so the 36-bit / 16 KiB walk
 * really starts at level 2 and reads the L2 descriptor at PA 0x18
 * (index 3 of the zero TTBR0 table).  That BADPHYS is a level 2
 * translation fault (FSC 0x06) -- the fault-moment TCR has EPD0=1, which
 * is what turns the same access into a level 0 fault (0x04). */
void test_t132_tcr_ttbr0_zero_is_level2()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    CHECK(engine.sysreg_write(0xc102, 0x34080a51cULL));
    CHECK(engine.sysreg_write(0xc100, 0ULL));
    CHECK(engine.sysreg_write(0xc101, 0ULL));
    CHECK(engine.sysreg_write(0xc080, 1ULL));
    uint64_t pa = 0;
    uint32_t fsc = 0;
    CHECK(!engine.mmu_translate_fetch(0x6004830ULL, &pa, &fsc));
    CHECK(fsc == 0x06); /* translation fault, level 2 */
}

} // namespace

int main()
{
    test_sep_tcr_epd0_blocks_low_half();
    test_epd_per_half();
    test_e0pd_el0_only();
    test_tsz_oob();
    test_gap_va_level0();
    test_address_size_fault();
    test_t132_tcr_ttbr0_zero_is_level2();
    std::printf("p2_tcr_gate_test: %s (%d checks, %d failures)\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
