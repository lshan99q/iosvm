// SPDX-License-Identifier: MIT
/*
 * translate_root_test.cpp — root translation-table alignment for the
 * __ARM64_PMAP_SUBPAGE_L1__ 4 KiB / 38-bit VA geometry used by
 * DEVELOPMENT_ARM64_BCM2837.
 *
 * That geometry gives the level-1 table only 8 index bits (VA[37:30]), so the
 * table has 256 8-byte entries = 2 KiB and the hardware only requires the
 * TTBR0 base to be 2 KiB aligned.  XNU regularly places such a root at page
 * offset 0x800.  The walker must mask the TTBR base to the table size rather
 * than to the 4 KiB granule, otherwise it reads the other half of the page
 * (a different pmap's table, or plain data) and reports a translation fault
 * for a mapping that exists.
 *
 * Regression: a 4 KiB-aligned root (the ordinary case) must keep working.
 */
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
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
constexpr uint64_t kRamSize = 4ULL << 20;

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "translate_root_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

constexpr uint64_t kPteAf = 1ULL << 10;
constexpr uint64_t kPteShInner = 3ULL << 8;
constexpr uint64_t kPtePage = 3ULL; /* valid page descriptor */
constexpr uint64_t kPteTable = 3ULL; /* valid table descriptor */
constexpr uint64_t kPteBlock = 1ULL; /* valid L1/L2 block descriptor */

struct RootFixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    RootFixture()
    {
        std::memset(&ops, 0, sizeof(ops));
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

    /* Build a 2-level-plus-leaf hierarchy rooted at `root_pa`, mapping
     * `va == 0x4000` (level-1 index 0, level-2 index 0, leaf index 4) to
     * `data_pa` and `va == 0x40000000` (level-1 index 1, level-2 index 0,
     * leaf index 0) to the same page. */
    void install_map(uint64_t root_pa, uint64_t l2_pa, uint64_t l3_pa, uint64_t data_pa)
    {
        write_u64(root_pa + 0 * 8, l2_pa | kPteTable);
        write_u64(root_pa + 1 * 8, l2_pa | kPteTable);
        write_u64(l2_pa + 0 * 8, l3_pa | kPteTable);
        write_u64(l3_pa + 4 * 8, data_pa | kPteAf | kPteShInner | kPtePage);
        write_u64(l3_pa + 0 * 8, data_pa | kPteAf | kPteShInner | kPtePage);
    }

    /* Configure TTBR0/TCR/SCTLR for the 38-bit VA, 4 KiB granule layout. */
    void enable_mmu(P2Engine &engine, uint64_t ttbr0)
    {
        CHECK(engine.sysreg_write(0xc102, 26ULL)); /* TCR_EL1: T0SZ=26, TG0=4K */
        CHECK(engine.sysreg_write(0xc080, 1ULL));  /* SCTLR_EL1.M = 1 */
        CHECK(engine.sysreg_write(0xc100, ttbr0)); /* TTBR0_EL1 */
    }
};

/* The exact geometry that stalls the iOS 7 GB boot: root at 0x...800. */
void test_two_kib_root_at_page_offset_0x800()
{
    RootFixture f;
    const uint64_t root = kRamBase + 0x800;   /* 2 KiB aligned, 4 KiB page +0x800 */
    const uint64_t l2 = kRamBase + 0x1000;
    const uint64_t l3 = kRamBase + 0x2000;
    const uint64_t data = kRamBase + 0x10000;

    f.install_map(root, l2, l3, data);
    /* The 4 KiB-aligned half of the root page holds unrelated data (this is
     * another pmap's root table or a scratch page in the real kernel).  If the
     * walker rounds the TTBR base down to 4 KiB it will read this instead and
     * see a translation fault. */
    f.write_u64(kRamBase + 0 * 8, 0); /* decoyL1[0] = fault */

    const uint64_t value = 0x1122334455667788ULL;
    f.write_u64(data + 0x0, value);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    f.enable_mmu(engine, root);

    uint64_t got = 0;
    const bool ok_low = engine.mmu_read(0x4000ULL, 8, 0x8000ULL, &got);
    CHECK(ok_low);
    CHECK(got == value);
    if (!ok_low)
        std::fprintf(stderr, "  2KiB-root: VA 0x4000 was not translated\n");

    got = 0;
    const bool ok_high = engine.mmu_read(0x40000000ULL, 8, 0x8000ULL, &got);
    CHECK(ok_high);
    CHECK(got == value);
}

/* A decoy table in the other half of the page must never be used: if it were,
 * the walk would silently return a different physical page (the observed
 * failure mode is a wrong PTE, here a wrong PA). */
void test_two_kib_root_ignores_decoy_half()
{
    RootFixture f;
    const uint64_t root = kRamBase + 0x800;
    const uint64_t l2 = kRamBase + 0x1000;
    const uint64_t l3 = kRamBase + 0x2000;
    const uint64_t data = kRamBase + 0x10000;

    /* Decoy hierarchy at the 4 KiB-aligned base of the same page. */
    const uint64_t decoy_l2 = kRamBase + 0x3000;
    const uint64_t decoy_l3 = kRamBase + 0x4000;
    const uint64_t decoy_data = kRamBase + 0x20000;
    f.write_u64(kRamBase + 0 * 8, decoy_l2 | kPteTable);
    f.write_u64(decoy_l2 + 0 * 8, decoy_l3 | kPteTable);
    f.write_u64(decoy_l3 + 4 * 8, decoy_data | kPteAf | kPteShInner | kPtePage);

    f.install_map(root, l2, l3, data);
    const uint64_t value = 0x1122334455667788ULL;
    f.write_u64(data + 0x0, value);
    f.write_u64(decoy_data + 0x0, 0xdead0000dead0000ULL);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    f.enable_mmu(engine, root);

    uint64_t got = 0;
    CHECK(engine.mmu_read(0x4000ULL, 8, 0x8000ULL, &got));
    CHECK(got == value);
}

/* TTBR0 carries an ASID in bits 63:48 and unspecified high bits: EDK2 writes
 * TTBR0 = 0xff000000006000 (ASID 0xff, base 0x6000) before enabling the MMU.
 * The walker must reduce the base to the 48-bit TTBR base field before
 * applying the root-table alignment, otherwise it reads PA 0xff000000006000,
 * which is not RAM at all (the engine aborts with "guest MMIO read failed"). */
void test_ttbr0_with_asid_high_bits()
{
    RootFixture f;
    const uint64_t root = kRamBase + 0x800;
    const uint64_t l2 = kRamBase + 0x1000;
    const uint64_t l3 = kRamBase + 0x2000;
    const uint64_t data = kRamBase + 0x10000;

    f.install_map(root, l2, l3, data);
    const uint64_t value = 0x0badf00dcafef00dULL;
    f.write_u64(data + 0x0, value);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    f.enable_mmu(engine, 0xff00000000000000ULL | root);

    uint64_t got = 0;
    CHECK(engine.mmu_read(0x4000ULL, 8, 0x8000ULL, &got));
    if (got != value)
        std::fprintf(stderr, "  asid: got %016llx want %016llx\n",
                     (unsigned long long)got, (unsigned long long)value);
    CHECK(got == value);
}


/* Engine data-path write/read round-trip on the same PA: rules out a lost
 * write or an alias in the RAM access path that the 2 KiB-root walk uses. */
void test_phys_write_read_roundtrip()
{
    RootFixture f;
    const uint64_t root = kRamBase + 0x800; /* 2 KiB aligned, page offset 0x800 */
    const uint64_t l2 = kRamBase + 0x2000;
    const uint64_t l3 = kRamBase + 0x3000;
    const uint64_t data = kRamBase + 0x20000;

    f.install_map(root, l2, l3, data);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    f.enable_mmu(engine, root);

    for (unsigned i = 0; i < 1000; i++) {
        const uint64_t want = 0xdeadbeef00000000ULL | i;
        CHECK(engine.mmu_write(0x4008ULL, 8, 0x9000ULL, want));
        uint64_t got = 0;
        CHECK(engine.mmu_read(0x4008ULL, 8, 0x9000ULL, &got));
        CHECK(got == want);
        CHECK(f.read_u64(data + 0x8) == want);
    }
    CHECK(f.read_u64(data + 0x0) == 0);
}

/* Ordinary 4 KiB-aligned root must keep working (pre-fix behaviour). */
void test_four_kib_aligned_root_regression()
{
    RootFixture f;
    const uint64_t root = kRamBase + 0x5000; /* 4 KiB aligned */
    const uint64_t l2 = kRamBase + 0x6000;
    const uint64_t l3 = kRamBase + 0x7000;
    const uint64_t data = kRamBase + 0x10000;

    f.install_map(root, l2, l3, data);
    const uint64_t value = 0x99aabbccddeeff00ULL;
    f.write_u64(data + 0x0, value);

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    f.enable_mmu(engine, root);

    uint64_t got = 0;
    CHECK(engine.mmu_read(0x4000ULL, 8, 0x8000ULL, &got));
    CHECK(got == value);
}

} // namespace

int main()
{
    test_two_kib_root_at_page_offset_0x800();
    test_two_kib_root_ignores_decoy_half();
    test_ttbr0_with_asid_high_bits();
    test_four_kib_aligned_root_regression();
    test_phys_write_read_roundtrip();

    if (g_failures != 0) {
        std::fprintf(stderr, "translate_root_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("translate_root_test: %d checks passed\n", g_checks);
    return 0;
}
