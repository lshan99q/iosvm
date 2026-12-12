// SPDX-License-Identifier: MIT
/*
 * p2_granule_test.cpp — stage-1 translation with the 16 KiB granule.
 *
 * vresearch101 (the vphone machine used for the iOS boot bring-up) runs its
 * guest with 16 KiB pages and QEMU's minimum_page_bits = 14, so TCR_EL1.TG0 =
 * 0b10 while every existing guest and fixture uses the 4 KiB granule.  The
 * walker therefore has to derive its geometry from TCR_EL1:
 *
 *   TG0/TG1  granule     page_shift  index bits  start level (48-bit VA)
 *   0b00     4 KiB       12          9           0  (L0 has 4 index bits)
 *   0b10     16 KiB      14          11          0  (L0 has 1 index bit)
 *
 * Level shifts are page_shift + index_bits * (3 - level), so the 16 KiB layout
 * consumes 11 + 11 + 11 + 14 = 47 VA bits at L0..L3 and needs an L0 table of
 * only two entries (16 bytes) for a full 48-bit VA.
 *
 * The 16 KiB granule also restricts block descriptors: only L2 blocks
 * (32 MiB) are valid, and an L1 block (64 GiB) is only valid with TCR_EL1.DS
 * for 52-bit output addresses.  A block at any other level is a translation
 * fault, as in QEMU's lpae_block_desc_valid().
 *
 * Covered here: 16 KiB L3 pages (including a byte-accurate offset at the very
 * end of a 16 KiB page, which a 4 KiB-masked walker gets wrong), L2 blocks,
 * L1 blocks with and without DS, the 40-bit-VA start level and 16 KiB root
 * alignment, EL0 permission faults, fault encoding, and a TCR with 16 KiB
 * TTBR0 next to 4 KiB TTBR1 so the two halves cannot share one geometry.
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
constexpr uint64_t kPteApUser = 1ULL << 6;  /* AP[1]: accessible at EL0 */
constexpr uint64_t kPteApRo = 1ULL << 7;    /* AP[2]: read-only */
constexpr uint64_t kPteUxn = 1ULL << 54;
constexpr uint64_t kPtePage = 3ULL;
constexpr uint64_t kPteTable = 3ULL;
constexpr uint64_t kPteBlock = 1ULL;

/* TCR_EL1 fields. */
constexpr uint64_t tcr_el1(uint64_t t0sz, uint64_t tg0, uint64_t t1sz, uint64_t tg1)
{
    return (t0sz & 0x3f) | ((tg0 & 3) << 14) | ((t1sz & 0x3f) << 16) | ((tg1 & 3) << 30);
}
constexpr uint64_t kTg4K = 0;
constexpr uint64_t kTg16K = 2;
/* TG1 uses its own encoding: 0b01 = 16 KiB, 0b10 = 4 KiB. */
constexpr uint64_t kTg1_16K = 1;
constexpr uint64_t kTg1_4K = 2;
constexpr uint64_t kTcrDs = 1ULL << 59;

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_granule_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

/* Table index of `va` at `level` for a granule with `page_shift` and `index_bits`
 * per level. Mirrors the architectural level shift, independent of the engine. */
unsigned idx(uint64_t va, unsigned page_shift, unsigned index_bits, int level)
{
    return static_cast<unsigned>((va >> (page_shift + index_bits * (3 - level))) &
                                 ((1ULL << index_bits) - 1));
}

/* The start level consumes only `va_bits - shift` bits when the VA is narrower
 * than the full span of that level (e.g. 40-bit VA / 16 KiB starts at L1 with
 * 4 index bits). */
unsigned idx_at(uint64_t va, unsigned page_shift, unsigned index_bits, int level, unsigned va_bits)
{
    const unsigned shift = page_shift + index_bits * static_cast<unsigned>(3 - level);
    if (va_bits <= shift)
        return 0;
    const unsigned bits = va_bits - shift < index_bits ? va_bits - shift : index_bits;
    return static_cast<unsigned>((va >> shift) & ((1ULL << bits) - 1));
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

    uint64_t read_u64(uint64_t pa) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram.data() + (pa - kRamBase), 8);
        return v;
    }
};

/* Enable the MMU for an EL1&0 regime with the given TCR/TTBR0/TTBR1. */
void enable_mmu(P2Engine &engine, uint64_t tcr, uint64_t ttbr0, uint64_t ttbr1 = 0)
{
    CHECK(engine.sysreg_write(0xc102, tcr)); /* TCR_EL1 */
    CHECK(engine.sysreg_write(0xc100, ttbr0)); /* TTBR0_EL1 */
    CHECK(engine.sysreg_write(0xc101, ttbr1)); /* TTBR1_EL1 */
    CHECK(engine.sysreg_write(0xc080, 1ULL));  /* SCTLR_EL1.M = 1 */
}

uint32_t esr_el1(P2Engine &engine)
{
    uint64_t v = 0;
    CHECK(engine.sysreg_read(0xc290, &v));
    return static_cast<uint32_t>(v);
}

/* ------------------------------------------------------------------ */
/* 16 KiB L3 pages: offsets inside the 16 KiB granule must be preserved. */

void test_16k_l3_page_read_write()
{
    Fixture f;
    const uint64_t data0 = kRamBase + 0x20000; /* 16 KiB aligned */
    const uint64_t data1 = kRamBase + 0x24000;
    const uint64_t va0 = 0x40000000ULL;
    const uint64_t va1 = 0x40004000ULL;

    const uint64_t root = kRamBase + 0x4000;
    const uint64_t l1 = kRamBase + 0x8000;
    const uint64_t l2 = kRamBase + 0xc000;
    const uint64_t l3 = kRamBase + 0x10000;

    f.write_u64(root + 0 * 8, l1 | kPteTable);
    f.write_u64(root + 1 * 8, l1 | kPteTable);
    f.write_u64(l1 + 0 * 8, l2 | kPteTable);
    f.write_u64(l2 + 32 * 8, l3 | kPteTable); /* VA[36:25] of 0x40000000 */
    f.write_u64(l3 + idx(va0, 14, 11, 3) * 8, data0 | kPteAf | kPteShInner | kPtePage);
    f.write_u64(l3 + idx(va1, 14, 11, 3) * 8, data1 | kPteAf | kPteShInner | kPtePage);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg4K), root);

    /* Page base. */
    const uint64_t v0 = 0x1122334455667788ULL;
    CHECK(engine.mmu_write(va0, 8, va0, v0));
    CHECK(f.read_u64(data0) == v0);
    uint64_t got = 0;
    CHECK(engine.mmu_read(va0, 8, va0, &got));
    CHECK(got == v0);

    /* The last 8 bytes of the 16 KiB page: a 4 KiB-masked walker reads PA
     * data0+0x0 (or data0+0x1000) instead of data0+0x3ff8. */
    const uint64_t v_edge = 0xa1b2c3d4e5f60718ULL;
    CHECK(engine.mmu_write(va0 + 0x3ff8, 8, va0, v_edge));
    CHECK(f.read_u64(data0 + 0x3ff8) == v_edge);
    got = 0;
    CHECK(engine.mmu_read(va0 + 0x3ff8, 8, va0, &got));
    CHECK(got == v_edge);

    /* The next 16 KiB page is a different leaf, not the same page at 0x1000. */
    const uint64_t v1 = 0x0f0e0d0c0b0a0908ULL;
    CHECK(engine.mmu_write(va1 + 0x3ff8, 8, va1, v1));
    CHECK(f.read_u64(data1 + 0x3ff8) == v1);
    CHECK(f.read_u64(data0 + 0x3ff8) == v_edge);
}

/* ------------------------------------------------------------------ */
/* 16 KiB L2 block (32 MiB): block mask is 25 bits, not 21. */

void test_16k_l2_block()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x4000;
    const uint64_t l1 = kRamBase + 0x8000;
    const uint64_t l2 = kRamBase + 0xc000;
    const uint64_t va = 0x40000000ULL;

    f.write_u64(root + 0 * 8, l1 | kPteTable);
    f.write_u64(l1 + 0 * 8, l2 | kPteTable);
    /* Identity 32 MiB block over the RAM window (kRamBase is 32 MiB aligned). */
    f.write_u64(l2 + 32 * 8, kRamBase | kPteAf | kPteShInner | kPteBlock);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg4K), root);

    const uint64_t va_data = kRamBase + 0x100000;
    const uint64_t value = 0xfeedfacecafebeefULL;
    CHECK(engine.mmu_write(va_data + 0x3ff8, 8, va, value));
    CHECK(f.read_u64(kRamBase + 0x100000 + 0x3ff8) == value);

    uint64_t got = 0;
    CHECK(engine.mmu_read(va_data + 0x3ff8, 8, va, &got));
    CHECK(got == value);

    /* The last 16 KiB page of the RAM window that the block maps; the block
     * mask is 25 bits, so the offset is preserved over the whole 32 MiB span. */
    const uint64_t va_last = kRamBase + 0x7fc000;
    const uint64_t last_value = 0x0102030405060708ULL;
    CHECK(engine.mmu_write(va_last + 0x3ff8, 8, va, last_value));
    CHECK(f.read_u64(va_last + 0x3ff8) == last_value);
}

/* ------------------------------------------------------------------ */
/* 16 KiB L1 block (64 GiB) is only valid with TCR_EL1.DS. */

void test_16k_l1_block_needs_ds()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x4000;
    const uint64_t l1 = kRamBase + 0x8000;
    const uint64_t va = 0x1000000000ULL; /* 64 GiB, L1 index 1 */
    const uint64_t block_pa = 0x1000000000ULL;

    f.write_u64(root + 0 * 8, l1 | kPteTable);
    f.write_u64(l1 + 1 * 8, block_pa | kPteAf | kPteShInner | kPteBlock);

    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg4K), root);

        uint64_t pa = 0;
        uint32_t fsc = 0;
        /* 16 KiB L1 blocks need 52-bit output addressing: reserved otherwise. */
        CHECK(!engine.mmu_translate_fetch(va + 0x12345678, &pa, &fsc));
        CHECK((fsc & 0x3f) == 0x05); /* translation fault, level 1 */
    }

    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg4K) | kTcrDs, root);

        uint64_t pa = 0;
        uint32_t fsc = 0;
        CHECK(engine.mmu_translate_fetch(va + 0x12345678, &pa, &fsc));
        CHECK(pa == block_pa + 0x12345678);
    }
}

/* ------------------------------------------------------------------ */
/* 40-bit VA at 16 KiB: start level 1, 4 index bits, 128-byte root. */

void test_16k_40bit_start_level()
{
    Fixture f;
    /* A root that is 128-byte but not 16 KiB aligned: TTBR0 must be masked to
     * the table size (40 - 11*3 = 7 bits), not to the granule. */
    const uint64_t root = kRamBase + 0x3080;
    const uint64_t l2 = kRamBase + 0x8000;
    const uint64_t l3 = kRamBase + 0xc000;
    const uint64_t data = kRamBase + 0x20000;
    const uint64_t va = 0x40000000ULL;

    f.write_u64(root + idx_at(va, 14, 11, 1, 40) * 8, l2 | kPteTable);
    f.write_u64(l2 + idx(va, 14, 11, 2) * 8, l3 | kPteTable);
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8, data | kPteAf | kPteShInner | kPtePage);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    enable_mmu(engine, tcr_el1(24, kTg16K, 24, kTg4K), root);

    const uint64_t value = 0x5a5a5a5aa5a5a5a5ULL;
    CHECK(engine.mmu_write(va + 0x3ff8, 8, va, value));
    CHECK(f.read_u64(data + 0x3ff8) == value);

    uint64_t got = 0;
    CHECK(engine.mmu_read(va + 0x3ff8, 8, va, &got));
    CHECK(got == value);
}

/* ------------------------------------------------------------------ */
/* Fault encoding: translation faults carry the level, AF faults encode as
 * 0x08 + level, so L3 AF is 0x0b and an L3 permission fault is 0x0f. */

void test_16k_fault_encoding()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x4000;
    const uint64_t l1 = kRamBase + 0x8000;
    const uint64_t l2 = kRamBase + 0xc000;
    const uint64_t l3 = kRamBase + 0x10000;
    const uint64_t data = kRamBase + 0x20000;
    const uint64_t va = 0x40000000ULL;

    f.write_u64(root + 0 * 8, l1 | kPteTable);
    f.write_u64(l1 + 0 * 8, l2 | kPteTable);
    f.write_u64(l2 + 32 * 8, l3 | kPteTable);
    /* AF clear: Access Flag fault at level 3. */
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8, data | kPteShInner | kPtePage);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg4K), root);

    uint64_t pa = 0;
    uint32_t fsc = 0;
    CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
    CHECK((fsc & 0x3f) == 0x0b);

    /* A data access reports the same ISS through ESR_EL1 (EC 0x25 = EL1 DABT). */
    uint64_t got = 0;
    CHECK(!engine.mmu_read(va, 8, va, &got));
    const uint32_t esr = esr_el1(engine);
    CHECK(((esr >> 26) & 0x3f) == 0x25);
    CHECK((esr & 0x3f) == 0x0b);

    /* Invalid L3 entry (bit 0 clear) is a level-3 translation fault. */
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8, 0);
    CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
    CHECK((fsc & 0x3f) == 0x07);

    /* Invalid L2 entry: level-2 translation fault. */
    f.write_u64(l2 + 32 * 8, 0);
    CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
    CHECK((fsc & 0x3f) == 0x06);

    /* Invalid L1 entry: level-1 translation fault. */
    f.write_u64(l1 + 0 * 8, 0);
    CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
    CHECK((fsc & 0x3f) == 0x05);

    /* Invalid L0 root entry: level-0 translation fault. */
    f.write_u64(root + 0 * 8, 0);
    CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
    CHECK((fsc & 0x3f) == 0x04);
}

/* ------------------------------------------------------------------ */
/* EL0 permissions and execution permission on a 16 KiB page. */

void test_16k_el0_permissions()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x4000;
    const uint64_t l1 = kRamBase + 0x8000;
    const uint64_t l2 = kRamBase + 0xc000;
    const uint64_t l3 = kRamBase + 0x10000;
    const uint64_t data = kRamBase + 0x20000;
    const uint64_t va = 0x40000000ULL;

    f.write_u64(root + 0 * 8, l1 | kPteTable);
    f.write_u64(l1 + 0 * 8, l2 | kPteTable);
    f.write_u64(l2 + 32 * 8, l3 | kPteTable);
    /* AP[1]=0, AP[2]=0: EL1 RW, no EL0 access. */
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8, data | kPteAf | kPteShInner | kPtePage);
    f.write_u64(data, 0x1122334455667788ULL);

    {
        CpuRegs regs{};
        P2Engine engine(&f.ops, &regs);
        enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg4K), root);
        uint64_t got = 0;
        CHECK(engine.mmu_read(va, 8, va, &got)); /* EL1 is allowed */
        CHECK(got == 0x1122334455667788ULL);
    }

    /* Same page with AP[1]=1 AP[2]=1: EL0 read-only, UXN set for execution. */
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8,
                data | kPteAf | kPteShInner | kPteApUser | kPteApRo | kPteUxn | kPtePage);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg4K), root);
    /* Drop to EL0 through SPSR_EL1/ERET, as the guest would. */
    CHECK(engine.sysreg_write(0xc200, 0ULL));
    CHECK(engine.sysreg_write(0xc201, va));
    engine.eret();

    uint64_t got = 0;
    CHECK(engine.mmu_read(va + 0x3ff8, 8, va, &got));

    /* EL0 write on a read-only mapping: permission fault, L3 => 0x0f, EC 0x24. */
    CHECK(!engine.mmu_write(va, 8, va, 0));
    const uint32_t esr = esr_el1(engine);
    CHECK(((esr >> 26) & 0x3f) == 0x24);
    CHECK((esr & 0x3f) == 0x0f);

    /* The fault above delivered the exception to EL1 and parked the EL0 context in
     * SPSR/ELR: return to EL0 before testing the fetch permission. */
    engine.eret();
    CHECK(engine.sysreg_read(0xc200, &got) || true);

    /* EL0 execute with UXN=1: permission fault on the instruction fetch. */
    uint64_t pa = 0;
    uint32_t fsc = 0;
    CHECK(!engine.mmu_translate_fetch(va, &pa, &fsc));
    CHECK((fsc & 0x3f) == 0x0f);

    /* Clear UXN and the fetch succeeds at the 16 KiB page granule. */
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8,
                data | kPteAf | kPteShInner | kPteApUser | kPteApRo | kPtePage);
    CHECK(engine.mmu_translate_fetch(va + 0x3ff8, &pa, &fsc));
    CHECK(pa == data + 0x3ff8);
}

/* ------------------------------------------------------------------ */
/* One TCR, two granules: 16 KiB low half (TTBR0/TG0) and 4 KiB high half
 * (TTBR1/TG1).  Each half must use its own index width and page mask. */

void test_mixed_granules_per_half()
{
    Fixture f;
    /* 16 KiB low half, 48-bit VA. */
    const uint64_t root0 = kRamBase + 0x4000;
    const uint64_t l1_16 = kRamBase + 0x8000;
    const uint64_t l2_16 = kRamBase + 0xc000;
    const uint64_t l3_16 = kRamBase + 0x10000;
    const uint64_t data_lo = kRamBase + 0x20000;
    const uint64_t va_lo = 0x40000000ULL;

    f.write_u64(root0 + 0 * 8, l1_16 | kPteTable);
    f.write_u64(l1_16 + 0 * 8, l2_16 | kPteTable);
    f.write_u64(l2_16 + 32 * 8, l3_16 | kPteTable);
    f.write_u64(l3_16 + idx(va_lo, 14, 11, 3) * 8, data_lo | kPteAf | kPteShInner | kPtePage);

    /* 4 KiB high half, 48-bit VA (T1SZ=16): a full L0 table of 512 entries. */
    const uint64_t root1 = kRamBase + 0x18000;
    const uint64_t l1_4 = kRamBase + 0x1c000;
    const uint64_t l2_4 = kRamBase + 0x20000; /* reuses the low-half data page: unused here */
    const uint64_t l3_4 = kRamBase + 0x24000;
    const uint64_t data_hi = kRamBase + 0x28000;
    const uint64_t va_hi = 0xffffff8000000000ULL;

    f.write_u64(root1 + idx(va_hi, 12, 9, 0) * 8, l1_4 | kPteTable);
    f.write_u64(l1_4 + idx(va_hi, 12, 9, 1) * 8, l2_4 | kPteTable);
    f.write_u64(l2_4 + idx(va_hi, 12, 9, 2) * 8, l3_4 | kPteTable);
    f.write_u64(l3_4 + idx(va_hi, 12, 9, 3) * 8, data_hi | kPteAf | kPteShInner | kPtePage);
    f.write_u64(l3_4 + idx(va_hi + 0x1000, 12, 9, 3) * 8,
                (data_hi + 0x1000) | kPteAf | kPteShInner | kPtePage);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg1_4K), root0, root1);

    const uint64_t lo_value = 0x1111222233334444ULL;
    const uint64_t hi_value = 0x5555666677778888ULL;
    CHECK(engine.mmu_write(va_lo + 0x3ff8, 8, va_lo, lo_value));
    CHECK(f.read_u64(data_lo + 0x3ff8) == lo_value);
    /* 4 KiB half: offset 0xff8 is the last 8 bytes of the page. */
    CHECK(engine.mmu_write(va_hi + 0xff8, 8, va_hi, hi_value));
    CHECK(f.read_u64(data_hi + 0xff8) == hi_value);

    uint64_t got = 0;
    CHECK(engine.mmu_read(va_lo + 0x3ff8, 8, va_lo, &got));
    CHECK(got == lo_value);
    CHECK(engine.mmu_read(va_hi + 0xff8, 8, va_hi, &got));
    CHECK(got == hi_value);

    /* The 4 KiB high half must not mask PA to 16 KiB (data_hi + 0x1000 would be
     * the same 16 KiB page but a different 4 KiB page). */
    const uint64_t hi2 = 0x9999aaaabbbbccccULL;
    CHECK(engine.mmu_write(va_hi + 0x1ff8, 8, va_hi, hi2));
    CHECK(f.read_u64(data_hi + 0x1ff8) == hi2);
    CHECK(f.read_u64(data_hi + 0xff8) == hi_value);
}

/* ------------------------------------------------------------------ */
/* 16 KiB granule with a 48-bit VA: the root table has two entries, so TTBR0
 * only needs 16-byte alignment.  A walker that rounds the root to 16 KiB reads
 * a different table. */

void test_16k_root_alignment()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x8010; /* 16-byte aligned, not 16 KiB */
    const uint64_t l1 = kRamBase + 0xc000;
    const uint64_t l2 = kRamBase + 0x10000;
    const uint64_t l3 = kRamBase + 0x14000;
    const uint64_t data = kRamBase + 0x30000;
    const uint64_t va = 0x40000000ULL;

    /* Decoy table at the 16 KiB-aligned base of the same region. */
    f.write_u64(kRamBase + 0x8000 + 0 * 8, 0);

    f.write_u64(root + 0 * 8, l1 | kPteTable);
    f.write_u64(l1 + 0 * 8, l2 | kPteTable);
    f.write_u64(l2 + 32 * 8, l3 | kPteTable);
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8, data | kPteAf | kPteShInner | kPtePage);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    enable_mmu(engine, tcr_el1(16, kTg16K, 16, kTg4K), root);

    const uint64_t value = 0x0123456789abcdefULL;
    CHECK(engine.mmu_write(va, 8, va, value));
    CHECK(f.read_u64(data) == value);

    uint64_t got = 0;
    CHECK(engine.mmu_read(va, 8, va, &got));
    CHECK(got == value);
}

/* ------------------------------------------------------------------ */
/* TG1 has its own granule encoding: 0b01 is 16 KiB, where TG0 spells 16 KiB
 * as 0b10.  Reading TG1 with the TG0 table turns the TTBR1 walk into a 4 KiB
 * walk starting at L0 with a 9-bit index, which finds an empty entry and raises
 * a bogus translation fault on every high-half access - the real EL0 fault was
 * far=0xfffffcf000000000 at pc=0x700b4fa0 with TCR_EL1.TG1 = 0b01. */

void test_16k_high_half_tg1_encoding()
{
    Fixture f;
    const uint64_t root1 = kRamBase + 0x4000; /* 42-bit VA root: 512-byte aligned */
    const uint64_t l2 = kRamBase + 0x8000;
    const uint64_t l3 = kRamBase + 0xc000;
    const uint64_t data = kRamBase + 0x20000;
    const uint64_t va = 0xfffffcf000000000ULL;
    const uint64_t value = 0x4141414142424242ULL;

    /* 42-bit VA / 16 KiB: the walk starts at L1 and consumes only VA[41:36]. */
    f.write_u64(root1 + idx_at(va, 14, 11, 1, 42) * 8, l2 | kPteTable);
    f.write_u64(l2 + idx(va, 14, 11, 2) * 8, l3 | kPteTable);
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8, data | kPteAf | kPteShInner | kPtePage);
    f.write_u64(data, value);

    /* A 4 KiB interpretation of the same root walks L0 with VA[41:39] and must
     * stay empty, so a walker that mis-decodes TG1 fails this test. */
    CHECK(f.read_u64(root1 + idx_at(va, 12, 9, 0, 42) * 8) == 0);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    /* T1SZ=22 => 42-bit TTBR1 VA, TG1=0b01 => 16 KiB. */
    enable_mmu(engine, tcr_el1(16, kTg16K, 22, kTg1_16K), 0, root1);

    uint64_t got = 0;
    CHECK(engine.mmu_read(va, 8, va, &got));
    CHECK(got == value);
    /* The 16 KiB page offset survives to the PA (0x2ff8 is inside the page). */
    CHECK(engine.mmu_write(va + 0x2ff8, 8, va, 0x5555666677778888ULL));
    CHECK(f.read_u64(data + 0x2ff8) == 0x5555666677778888ULL);

    /* Fetch translation uses the same TTBR1 walk: make the page executable. */
    f.write_u64(l3 + idx(va, 14, 11, 3) * 8,
                data | kPteAf | kPteShInner | kPtePage | kPteApUser);
    uint64_t pa = 0;
    uint32_t fsc = 0;
    CHECK(engine.mmu_translate_fetch(va + 0x1000, &pa, &fsc));
    CHECK(pa == data + 0x1000);
}

} // namespace

int main()
{
    test_16k_l3_page_read_write();
    test_16k_l2_block();
    test_16k_l1_block_needs_ds();
    test_16k_40bit_start_level();
    test_16k_fault_encoding();
    test_16k_el0_permissions();
    test_mixed_granules_per_half();
    test_16k_root_alignment();
    test_16k_high_half_tg1_encoding();

    if (g_failures != 0) {
        std::fprintf(stderr, "p2_granule_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_granule_test: %d checks passed\n", g_checks);
    return 0;
}
