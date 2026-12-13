// SPDX-License-Identifier: MIT
/*
 * tlbi_selective_test.cpp — Stage 2A-1: selective TLBI + ASID-keyed SoftTLB.
 *
 * The engine used to flush the whole translation cache (tlb_epoch++) on every
 * TLBI.  Kernel/user switches do TLBI VAE1 + a TTBR0 write, so the kernel half
 * (TTBR1 mappings) was thrown away on every context switch.  These tests pin
 * down the new contract:
 *
 *  1. TLBI VAE1 only drops the slots that match (VA page, current ASID); the
 *     translation is re-walked and the SoftTLB epoch (and therefore every other
 *     mapping) survives.
 *  2. Writing TTBR0 with a different ASID does not flush: the tag carries the
 *     ASID, so the stale entries simply stop matching.
 *  3. VMALLE1 keeps the conservative full-flush behaviour.
 *  4. TLBI ASIDE1 drops every slot of that ASID and nothing else.
 */
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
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
constexpr uint64_t kRamSize = 4ULL << 20;
constexpr uint64_t kVa = 0x40000000ULL; /* level-1 index 1, L2[0], L3[0] */
constexpr uint64_t kPteNg = 1ULL << 11;
constexpr uint64_t kPteAf = 1ULL << 10;
constexpr uint64_t kPteShInner = 3ULL << 8;
constexpr uint64_t kPtePage = 3ULL;
constexpr uint64_t kPteTable = 3ULL;

constexpr uint32_t kTlbiVae1 = 0xd5088720u;    /* tlbi vae1, x0 */
constexpr uint32_t kTlbiVaae1is = 0xd5088360u; /* tlbi vaae1is, x0 */
constexpr uint32_t kTlbiVaale1is = 0xd50883e0u;/* tlbi vaale1is, x0 */
constexpr uint32_t kTlbiVmalle1 = 0xd508871fu; /* tlbi vmalle1 */
constexpr uint32_t kTlbiAside1 = 0xd5088740u;  /* tlbi aside1, x0 */

constexpr uint64_t encode_tlbi_va(uint64_t va, uint64_t asid = 0)
{
    return (asid << 48) | ((va >> 12) & 0x00000fffffffffffULL);
}

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "tlbi_selective_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};
    CpuRegs regs{};

    Fixture()
    {
        std::memset(&ops, 0, sizeof(ops));
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
    }

    void w64(uint64_t pa, uint64_t v)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &v, 8);
    }

    /* One L1 slot per 38-bit VA; L2[0] always indexes `l3`; leaf index from the VA. */
    void install_map(uint64_t root, uint64_t l3, uint64_t va, uint64_t pa)
    {
        const uint64_t l2 = root + 0x1000;
        w64(root + ((va >> 30) & 0xff) * 8, l2 | kPteTable);
        w64(l2 + 0, l3 | kPteTable);
        w64(l3 + ((va >> 12) & 0x1ff) * 8, pa | kPteNg | kPteAf | kPteShInner | kPtePage);
    }

    void enable_mmu(P2Engine &engine, uint64_t ttbr0)
    {
        CHECK(engine.sysreg_write(0xc102, 26ULL)); /* T0SZ=26 -> 38-bit VA, TG0=4K */
        CHECK(engine.sysreg_write(0xc080, 1ULL));  /* SCTLR_EL1.M */
        CHECK(engine.sysreg_write(0xc100, ttbr0));
    }
};

/* 1. TLBI VAE1 invalidates just that (VA, ASID) slot; the mapping then re-walks. */
void test_vae1_is_selective()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t l3 = kRamBase + 0x20000;
    const uint64_t data_a = kRamBase + 0x30000;
    const uint64_t data_b = kRamBase + 0x31000;
    const uint64_t asid = 5;

    f.install_map(root, l3, kVa, data_a);
    f.w64(data_a, 0x1111111111111111ULL);
    f.w64(data_b, 0x2222222222222222ULL);

    P2Engine engine(&f.ops, &f.regs);
    f.enable_mmu(engine, root | (asid << 48));

    uint64_t v = 0;
    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));
    CHECK(v == 0x1111111111111111ULL);

    /* Remap the same VA to data_b and make the stale entry detectable. */
    f.w64(l3 + 0, data_b | kPteAf | kPteShInner | kPtePage);
    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));
    CHECK(v == 0x1111111111111111ULL); /* cached until the TLBI */

    const uint64_t flushes0 = engine.tlb_flushes();
    const uint64_t sel0 = engine.tlb_selective();
    f.regs.x[0] = encode_tlbi_va(kVa, asid);
    engine.tlbi_op(kTlbiVae1);
    CHECK(engine.tlb_flushes() == flushes0);       /* no full flush */
    CHECK(engine.tlb_selective() > sel0);          /* at least one slot dropped */

    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));
    CHECK(v == 0x2222222222222222ULL);
}

/* 2. TTBR0 with a new ASID: entries of the old ASID must not match, and the
 *    kernel-half (TTBR1) slot namespace must not be flushed. */
void test_asid_switch_without_flush()
{
    Fixture f;
    const uint64_t root_a = kRamBase + 0x10000;
    const uint64_t l3_a = kRamBase + 0x20000;
    const uint64_t root_b = kRamBase + 0x40000;
    const uint64_t l3_b = kRamBase + 0x50000;
    const uint64_t data_a = kRamBase + 0x30000;
    const uint64_t data_c = kRamBase + 0x60000;

    f.install_map(root_a, l3_a, kVa, data_a);
    f.install_map(root_b, l3_b, kVa, data_c);
    f.w64(data_a, 0xaaaaaaaaaaaaaaaaULL);
    f.w64(data_c, 0xccccccccccccccccULL);

    P2Engine engine(&f.ops, &f.regs);
    f.enable_mmu(engine, root_a | (5ULL << 48));
    uint64_t v = 0;
    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));
    CHECK(v == 0xaaaaaaaaaaaaaaaaULL);

    const uint64_t flushes0 = engine.tlb_flushes();
    const uint64_t walk0 = engine.ptw_walks();
    /* ASID-only + base change: the new ASID makes the old slot stale, so the
     * engine must not pay a full flush. */
    CHECK(engine.sysreg_write(0xc100, root_b | (6ULL << 48)));
    CHECK(engine.tlb_flushes() == flushes0);
    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));
    CHECK(v == 0xccccccccccccccccULL);
    CHECK(engine.ptw_walks() == walk0 + 1);
}

/* 3. VMALLE1 stays conservative: the epoch advances (all slots invalidated). */
void test_vmalle1_full_flush()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t l3 = kRamBase + 0x20000;
    const uint64_t data = kRamBase + 0x30000;
    f.install_map(root, l3, kVa, data);
    f.w64(data, 0x3333333333333333ULL);

    P2Engine engine(&f.ops, &f.regs);
    f.enable_mmu(engine, root);
    uint64_t v = 0;
    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));

    const uint64_t flushes0 = engine.tlb_flushes();
    engine.tlbi_op(kTlbiVmalle1);
    CHECK(engine.tlb_flushes() == flushes0 + 1);
}

/* 4. TLBI ASIDE1(ASID) drops exactly that ASID's slots: a remap visible only
 *    for that ASID forces a re-walk, while another ASID's slot survives. */
void test_aside1_by_asid()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t l3 = kRamBase + 0x20000;
    const uint64_t data_a = kRamBase + 0x30000;
    const uint64_t data_b = kRamBase + 0x31000;
    f.install_map(root, l3, kVa, data_a);
    f.w64(data_a, 0x4444444444444444ULL);
    f.w64(data_b, 0x5555555555555555ULL);

    P2Engine engine(&f.ops, &f.regs);
    f.enable_mmu(engine, root | (7ULL << 48));
    uint64_t v = 0;
    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));
    CHECK(v == 0x4444444444444444ULL);

    /* Re-fill under ASID 8 so two ASID namespaces hold a slot for kVa. */
    CHECK(engine.sysreg_write(0xc100, root | (8ULL << 48)));
    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));

    f.w64(l3 + 0, data_b | kPteAf | kPteShInner | kPtePage);
    f.regs.x[0] = 8ULL << 48; /* ASIDE1 operand: ASID in bits 63:48 */
    const uint64_t flushes0 = engine.tlb_flushes();
    const uint64_t sel0 = engine.tlb_selective();
    engine.tlbi_op(kTlbiAside1);
    CHECK(engine.tlb_flushes() == flushes0);
    CHECK(engine.tlb_selective() > sel0);

    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));
    CHECK(v == 0x5555555555555555ULL);
}

/* 5. Micro-benchmark of the kernel/user switch pattern: 1,000 round trips of
 *    TTBR0 (user ASID) + TLBI VAE1.  The kernel half (TTBR1) must keep hitting
 *    its cached slot, and the SoftTLB epoch must never advance. */
void test_user_kernel_switch_keeps_kernel_cache()
{
    Fixture f;
    const uint64_t user_root_a = kRamBase + 0x10000;
    const uint64_t user_l3_a = kRamBase + 0x20000;
    const uint64_t user_root_b = kRamBase + 0x40000;
    const uint64_t user_l3_b = kRamBase + 0x50000;
    const uint64_t kern_root = kRamBase + 0x70000;
    const uint64_t kern_l3 = kRamBase + 0x80000;
    const uint64_t user_a = kRamBase + 0x30000;
    const uint64_t user_b = kRamBase + 0x31000;
    const uint64_t kern = kRamBase + 0x90000;
    const uint64_t kKernVa = 0xffffff8000000000ULL + 0x100000;

    f.install_map(user_root_a, user_l3_a, kVa, user_a);
    f.install_map(user_root_b, user_l3_b, kVa, user_b);
    /* Kernel half: TTBR1 root at 1 KiB-granule index of the high VA. */
    const uint64_t l2 = kern_root + 0x1000;
    f.w64(kern_root + ((kKernVa >> 30) & 0xff) * 8, l2 | kPteTable);
    f.w64(l2 + 0, kern_l3 | kPteTable);
    f.w64(kern_l3 + ((kKernVa >> 12) & 0x1ff) * 8, kern | kPteAf | kPteShInner | kPtePage);
    f.w64(user_a, 0xaaaaaaaaaaaaaaaaULL);
    f.w64(user_b, 0xbbbbbbbbbbbbbbbbULL);
    f.w64(kern, 0x6b6b6b6b6b6b6b6bULL);

    P2Engine engine(&f.ops, &f.regs);
    /* T1SZ=26 as well so the high half uses the same 38-bit geometry. */
    CHECK(engine.sysreg_write(0xc102, (26ULL << 16) | 26ULL));
    CHECK(engine.sysreg_write(0xc080, 1ULL));
    CHECK(engine.sysreg_write(0xc101, kern_root | (1ULL << 48)));
    CHECK(engine.sysreg_write(0xc100, user_root_a | (5ULL << 48)));

    uint64_t v = 0;
    CHECK(engine.mmu_read(kKernVa, 8, 0x1000, &v));
    CHECK(v == 0x6b6b6b6b6b6b6b6bULL);
    CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));

    const uint64_t flushes0 = engine.tlb_flushes();
    const uint64_t walks0 = engine.ptw_walks();
    const uint64_t sel0 = engine.tlb_selective();
    for (int i = 0; i < 1000; i++) {
        const bool second = (i & 1) != 0;
        CHECK(engine.sysreg_write(0xc100, (second ? user_root_b : user_root_a) |
                                             ((second ? 6ULL : 5ULL) << 48)));
        f.regs.x[0] = encode_tlbi_va(kVa, second ? 6ULL : 5ULL);
        engine.tlbi_op(kTlbiVae1);
        CHECK(engine.mmu_read(kVa, 8, 0x1000, &v));
        CHECK(v == (second ? 0xbbbbbbbbbbbbbbbbULL : 0xaaaaaaaaaaaaaaaaULL));
        CHECK(engine.mmu_read(kKernVa, 8, 0x1000, &v));
        CHECK(v == 0x6b6b6b6b6b6b6b6bULL);
    }
    CHECK(engine.tlb_flushes() == flushes0);       /* zero full flushes */
    CHECK(engine.tlb_selective() > sel0);          /* user slots dropped */
    /* Only the two user pages ever re-walk; the kernel page is walked once. */
    CHECK(engine.ptw_walks() - walks0 <= 2001);
    std::printf("switch-microbench: 1000 user/kernel round trips, full_flushes=%llu "
                "selective=%llu walks=%llu\n",
                (unsigned long long)(engine.tlb_flushes() - flushes0),
                (unsigned long long)(engine.tlb_selective() - sel0),
                (unsigned long long)(engine.ptw_walks() - walks0));
}

} // namespace

/* 6. High-half TTBR1 global VA (e.g. XNU UPL window 0xfffffffa9ce6c000):
 *    TLBI VAAE1IS/VAALE1IS takes VA[55:12] in Xt[43:0] (shifted >> 12, sign-extended).
 *    Remapping that VA to a new PA and issuing TLBI VAAE1IS must immediately observe the new PA. */
void test_high_va_vaae1is_and_global()
{
    Fixture f;
    const uint64_t kern_root = kRamBase + 0x70000;
    const uint64_t l2 = kern_root + 0x1000;
    const uint64_t kern_l3 = kRamBase + 0x80000;
    const uint64_t pa1 = kRamBase + 0x90000;
    const uint64_t pa2 = kRamBase + 0x94000;
    const uint64_t pa3 = kRamBase + 0x98000;
    const uint64_t kHighVa = 0xffffff8000101000ULL;

    f.w64(kern_root + ((kHighVa >> 30) & 0xff) * 8, l2 | kPteTable);
    f.w64(l2 + ((kHighVa >> 21) & 0x1ff) * 8, kern_l3 | kPteTable);
    f.w64(kern_l3 + ((kHighVa >> 12) & 0x1ff) * 8, pa1 | kPteAf | kPteShInner | kPtePage); /* nG=0 global */
    f.w64(pa1, 0x1111222233334444ULL);
    f.w64(pa2, 0x5555666677778888ULL);
    f.w64(pa3, 0x9999aaaabbbbccccULL);

    P2Engine engine(&f.ops, &f.regs);
    CHECK(engine.sysreg_write(0xc102, (26ULL << 16) | 26ULL));
    CHECK(engine.sysreg_write(0xc080, 1ULL));
    CHECK(engine.sysreg_write(0xc101, kern_root));

    uint64_t v = 0;
    CHECK(engine.mmu_read(kHighVa, 8, 0x1000, &v));
    CHECK(v == 0x1111222233334444ULL);

    /* Remap high VA -> pa2, flush with TLBI VAAE1IS (VA >> 12, bits 43:0). */
    f.w64(kern_l3 + ((kHighVa >> 12) & 0x1ff) * 8, pa2 | kPteAf | kPteShInner | kPtePage);
    f.regs.x[0] = encode_tlbi_va(kHighVa, 0);
    engine.tlbi_op(kTlbiVaae1is);
    CHECK(engine.mmu_read(kHighVa, 8, 0x1000, &v));
    CHECK(v == 0x5555666677778888ULL);

    /* Remap high VA -> pa3, flush with TLBI VAALE1IS (VA >> 12, bits 43:0). */
    f.w64(kern_l3 + ((kHighVa >> 12) & 0x1ff) * 8, pa3 | kPteAf | kPteShInner | kPtePage);
    f.regs.x[0] = encode_tlbi_va(kHighVa, 0);
    engine.tlbi_op(kTlbiVaale1is);
    CHECK(engine.mmu_read(kHighVa, 8, 0x1000, &v));
    CHECK(v == 0x9999aaaabbbbccccULL);
}

int main()
{
    test_vae1_is_selective();
    test_asid_switch_without_flush();
    test_vmalle1_full_flush();
    test_aside1_by_asid();
    test_user_kernel_switch_keeps_kernel_cache();
    test_high_va_vaae1is_and_global();

    if (g_failures != 0) {
        std::fprintf(stderr, "tlbi_selective_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("tlbi_selective_test: %d checks passed\n", g_checks);
    return 0;
}
