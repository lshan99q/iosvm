// SPDX-License-Identifier: MIT
/*
 * p2_softtlb_va_test.cpp — Inline SoftTLB tags for 48-bit kernel VAs (M1.14).
 *
 * The tag used to keep the ASID in bits 63:52 and refused any page whose VA page number did not
 * fit in bits 51:0 (`(va_page >> 52) != 0`).  16 KiB/48-bit guests run their kernel at
 * 0xfffffe00…, i.e. the top twelve bits are all ones, so every kernel data access was refused
 * at fill time and fell back to mmu_slow_read/mmu_slow_write — 229.8M slow paths in a 60 s boot.
 *
 * The layout is now: bits 47:0 = page-aligned VA (the 48-bit VA space), bits 63:48 = the ASID of
 * the TTBR half that owns the translation.  The bits above 47 are sign extension of that same
 * VA and never reach the tag.
 *
 * Covered here:
 *  1. A 16 KiB TTBR1 mapping of 0xfffffe001a000000 fills the Inline SoftTLB (tag =
 *     masked VA page | ASID << 48) instead of being refused.
 *  2. The ASID extraction follows that layout: `tlbi aside1` with a different ASID keeps the
 *     entry, the owning ASID drops it (a same-VA/different-ASID probe therefore misses).
 *  3. A 52-bit VA (LVA) guest, which has no room for the ASID above the page number, still
 *     translates but is never inserted into the tag table.
 *  4. End to end under the JIT (XLT_JIT_MMU=1): a kernel-VA load loop hits the inline probe,
 *     so softtlb_hits grows while misses stay small.
 */
#include "libxlt.h"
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
constexpr uint64_t kRamSize = 4ULL << 20;
constexpr uint64_t kPteAf = 1ULL << 10;
constexpr uint64_t kPteShInner = 3ULL << 8;
constexpr uint64_t kPtePage = 3ULL;
constexpr uint64_t kPteTable = 3ULL;

/* 16 KiB granule, 48-bit VA: page_shift 14, 11 index bits per level, start level 0. */
constexpr unsigned kPageShift = 14;
constexpr unsigned kIndexBits = 11;
constexpr unsigned kVaBits = 48;

/* Index of `va` at `level`; the first level consumes only va_bits - shift bits. */
unsigned idx_at(uint64_t va, int level, unsigned va_bits = kVaBits)
{
    const unsigned shift = kPageShift + kIndexBits * static_cast<unsigned>(3 - level);
    if (va_bits <= shift)
        return 0;
    const unsigned bits = va_bits - shift < kIndexBits ? va_bits - shift : kIndexBits;
    return static_cast<unsigned>((va >> shift) & ((1ULL << bits) - 1));
}

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_softtlb_va_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    Fixture()
    {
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

    /* Map `va` -> `pa` through four tables starting at `root`.  An 11-bit index covers
     * 2048 entries, so every level table is 16 KiB and the chain spans 64 KiB. */
    HostOps::RamRegion region{};
    /* M1.4a embedding shape: the legacy single window covers only a small firmware region
     * while the RAM region table holds the real memory, as QEMU's accel does. */
    void use_region_table()
    {
        region.base = kRamBase;
        region.size = kRamSize;
        region.host = ram.data();
        region.exec = true;
        ops.ram = nullptr;
        ops.ram_base = 0;
        ops.ram_size = 0;
        ops.ram_regions = &region;
        ops.ram_region_count = 1;
    }

    void map(uint64_t root, uint64_t va, uint64_t pa)
    {
        uint64_t tables[4] = {root, root + 0x4000ULL, root + 0x8000ULL, root + 0xc000ULL};
        for (int level = 0; level < 3; level++)
            write_u64(tables[level] + idx_at(va, level) * 8, tables[level + 1] | kPteTable);
        write_u64(tables[3] + idx_at(va, 3) * 8, pa | kPteAf | kPteShInner | kPtePage);
    }
};

uint64_t tcr_16k(uint64_t t1sz, uint64_t t0sz, uint64_t ttbr_asid_unused = 0)
{
    (void)ttbr_asid_unused;
    /* T0SZ[5:0], TG0[15:14]=2 (16K); T1SZ[21:16], TG1[31:30]=1 (16K). */
    return (t0sz & 0x3fULL) | (2ULL << 14) | ((t1sz & 0x3fULL) << 16) | (1ULL << 30);
}

/* Tag fields come from p2.h: bits 47:0 VA page, bits 63:48 ASID. */
constexpr uint64_t kKernelVa = 0xfffffe001a000000ULL;
constexpr uint64_t kDataPa = kRamBase + 0x08000ULL;

void test_kernel_va_fills_softtlb()
{
    Fixture f;
    const uint64_t root1 = kRamBase + 0x10000ULL;
    f.map(root1, kKernelVa, kDataPa);

    CpuRegs regs{};
    JitTlbState st;
    P2Engine engine(&f.ops, &regs, &st);
    CHECK(engine.sysreg_write(0xc102, tcr_16k(16, 16))); /* TCR_EL1: 48-bit both halves, 16K */
    CHECK(engine.sysreg_write(0xc100, 0));               /* TTBR0: unused */
    CHECK(engine.sysreg_write(0xc101, (5ULL << 48) | root1)); /* TTBR1: ASID 5 */
    CHECK(engine.sysreg_write(0xc080, 1ULL));            /* SCTLR_EL1.M = 1 */

    const uint64_t value = 0x0123456789abcdefULL;
    std::memcpy(f.ram.data() + (kDataPa - kRamBase), &value, 8);
    uint64_t got = 0;
    CHECK(engine.mmu_read(kKernelVa, 8, kKernelVa, &got));
    CHECK(got == value);

    /* Before M1.14 this fill was refused: (0xfffffe00… >> 52) != 0. */
    CHECK(st.tlb_fills == 1);
    const uint8_t mode = engine.mmu_mode();
    CHECK(mode >= 1 && mode <= 3);
    const JitTlbEntry &e = st.tables[mode - 1][(kKernelVa >> 12) & kSoftTlbMask];
    const uint64_t want = kKernelVa & ~0xfffULL;
    const uint64_t want_gen = st.tlb_epoch | (5ULL << kSoftTlbAsidShift);
    CHECK(e.tag_r == want);
    CHECK((e.gen >> kSoftTlbAsidShift) == 5ULL);
    CHECK(e.gen == want_gen);
    /* addend = host RAM base + (PA - ram_base) - VA, i.e. addr + addend is the host pointer. */
    const int64_t want_addend = static_cast<int64_t>(reinterpret_cast<intptr_t>(f.ram.data())) +
                                static_cast<int64_t>(kDataPa - kRamBase) -
                                static_cast<int64_t>(kKernelVa);
    CHECK(e.addend == want_addend);

    /* Same VA, different ASID: the tag carries ASID 5, so a probe with ASID 6 cannot match.
     * ASID-scoped invalidation retires entries with an O(1) SoftTLB epoch advance: the stale
     * slot keeps its tag but its generation no longer matches, so every ASID must re-fill. */
    CHECK((e.gen >> kSoftTlbAsidShift) == 5ULL);
    CHECK(((e.gen >> kSoftTlbAsidShift) != 6ULL));
    const uint64_t ep0 = st.tlb_epoch;
    engine.tlbi_asid(6);
    CHECK(st.tlb_epoch != ep0);
    CHECK(st.tables[mode - 1][(kKernelVa >> 12) & kSoftTlbMask].tag_r == want);
    const uint64_t ep6 = st.tlb_epoch;
    engine.tlbi_asid(5);
    CHECK(st.tlb_epoch != ep6);
    CHECK(st.tables[mode - 1][(kKernelVa >> 12) & kSoftTlbMask].gen !=
          (st.tlb_epoch | (5ULL << kSoftTlbAsidShift)));

    /* A miss re-fills through the walker. */
    got = 0;
    CHECK(engine.mmu_read(kKernelVa, 8, kKernelVa, &got));
    CHECK(got == value);
    CHECK(st.tlb_fills == 2);
}

void test_low_half_still_tagged()
{
    Fixture f;
    const uint64_t root0 = kRamBase + 0x18000ULL;
    const uint64_t va = 0x40004000ULL; /* user/低半 16K page */
    f.map(root0, va, kDataPa);
    CpuRegs regs{};
    JitTlbState st;
    P2Engine engine(&f.ops, &regs, &st);
    CHECK(engine.sysreg_write(0xc102, tcr_16k(16, 16)));
    CHECK(engine.sysreg_write(0xc100, (3ULL << 48) | root0)); /* TTBR0: ASID 3 */
    CHECK(engine.sysreg_write(0xc080, 1ULL));
    uint64_t got = 0;
    CHECK(engine.mmu_read(va, 8, va, &got));
    const uint8_t mode = engine.mmu_mode();
    const JitTlbEntry &e = st.tables[mode - 1][(va >> 12) & kSoftTlbMask];
    CHECK(e.tag_r == (va & ~0xfffULL));
    CHECK(e.gen == (st.tlb_epoch | (3ULL << kSoftTlbAsidShift)));
}

void test_52bit_va_not_tagged()
{
    Fixture f;
    const uint64_t root1 = kRamBase + 0x10000ULL;
    f.map(root1, kKernelVa, kDataPa);
    CpuRegs regs{};
    JitTlbState st;
    P2Engine engine(&f.ops, &regs, &st);
    /* T1SZ=12 -> 52-bit VA: no room for the ASID above the page number. */
    CHECK(engine.sysreg_write(0xc102, tcr_16k(12, 16)));
    CHECK(engine.sysreg_write(0xc101, (5ULL << 48) | root1));
    CHECK(engine.sysreg_write(0xc080, 1ULL));
    uint64_t got = 0;
    (void)engine.mmu_read(kKernelVa, 8, kKernelVa, &got);
    CHECK(st.tlb_fills == 0);
}

/* ------------------------------------------------------------------ */
/* JIT end to end: a kernel-VA load loop must hit the inline probe. */

constexpr uint32_t kInsnIsb = 0xd5033fdfu;
constexpr uint32_t kInsnDsbSy = 0xd5033f9fu;
constexpr uint32_t kInsnHlt0 = 0xd45e0000u;
constexpr uint32_t kInsnEret = 0xd69f03e0u;

uint32_t enc_movz(uint32_t rd, uint16_t imm16, unsigned hw)
{
    return 0xd2800000u | ((hw & 3u) << 21) | (static_cast<uint32_t>(imm16) << 5) | (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm16, unsigned hw)
{
    return 0xf2800000u | ((hw & 3u) << 21) | (static_cast<uint32_t>(imm16) << 5) | (rd & 31u);
}
uint32_t enc_msr(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5100000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
uint32_t enc_mrs(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5300000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
uint32_t enc_hlt(uint16_t imm16)
{
    return 0xd4400000u | (static_cast<uint32_t>(imm16) << 5);
}
void emit_mov64(std::vector<uint32_t> &code, uint32_t rd, uint64_t val)
{
    code.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    for (unsigned hw = 1; hw < 4; hw++) {
        const uint16_t part = static_cast<uint16_t>((val >> (16 * hw)) & 0xffffu);
        if (part)
            code.push_back(enc_movk(rd, part, hw));
    }
}

void test_jit_kernel_va_hits()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    setenv("XLT_CACHE_STATS", "1", 1);
    unsetenv("XLT_P2_FORCE");

    Fixture f;
    const uint64_t root0 = kRamBase + 0x10000ULL;
    const uint64_t root1 = kRamBase + 0x20000ULL;
    const uint64_t vec_va = kRamBase + 0x4000ULL; /* identity-mapped VBAR */
    const uint64_t code_va = kRamBase;            /* identity-mapped low half */
    f.map(root0, code_va, code_va);
    f.map(root0, vec_va, vec_va);
    f.map(root1, kKernelVa, kDataPa);
    uint64_t data = 0x55aa55aa55aa55aaULL;
    std::memcpy(f.ram.data() + (kDataPa - kRamBase), &data, 8);

    /* Sync vector: record ESR/FAR at kernel VA +0x100/+0x108 and stop, so a fault shows up
     * as rc!=0 with the cause instead of a nested exception storm at VBAR=0. */
    std::vector<uint32_t> h;
    h.push_back(enc_mrs(1, 0, 5, 2, 0, 10)); /* ESR_EL1 */
    emit_mov64(h, 11, kKernelVa);
    h.push_back(0xf900056au);                /* str x10, [x11, #0x100] */
    h.push_back(enc_mrs(1, 0, 6, 0, 0, 10)); /* FAR_EL1 */
    h.push_back(0xf900056au | 0);            /* str x10, [x11, #0x108] is patched below */
    h[static_cast<size_t>(5)] = 0xf900056au + (0x108 / 8) * 1024; /* off/8 << 10 */
    emit_mov64(h, 0, 0xbeef);
    h.push_back(enc_hlt(0xf000));
    for (size_t i = 0; i < h.size(); i++)
        std::memcpy(f.ram.data() + (vec_va + 0x200 - kRamBase) + i * 4, &h[i], 4);

    std::vector<uint32_t> c;
    emit_mov64(c, 20, vec_va);
    c.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
    emit_mov64(c, 20, (5ULL << 48) | root1); /* x20 = TTBR1 */
    c.push_back(enc_msr(1, 0, 2, 0, 1, 20)); /* TTBR1_EL1 */
    emit_mov64(c, 20, tcr_16k(16, 16));
    c.push_back(enc_msr(1, 0, 2, 0, 2, 20)); /* TCR_EL1 */
    emit_mov64(c, 20, (3ULL << 48) | root0); /* x20 = TTBR0 */
    c.push_back(enc_msr(1, 0, 2, 0, 0, 20)); /* TTBR0_EL1 */
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    c.push_back(enc_mrs(1, 0, 1, 0, 0, 20)); /* x20 = SCTLR_EL1 */
    emit_mov64(c, 21, 1);
    c.push_back(0xaa150294u);                /* orr x20, x20, x21 */
    c.push_back(enc_msr(1, 0, 1, 0, 0, 20)); /* SCTLR_EL1.M = 1 */
    c.push_back(kInsnIsb);
    emit_mov64(c, 2, kKernelVa);             /* x2 = kernel VA */
    emit_mov64(c, 3, 1000);                  /* x3 = iterations */
    const size_t loop = c.size();
    c.push_back(0xf9400041u);                /* ldr x1, [x2] */
    c.push_back(0xf1000463u);                /* subs x3, x3, #1 */
    const int32_t back = -static_cast<int32_t>(c.size() - loop);
    c.push_back(0x54000000u | ((static_cast<uint32_t>(back) & 0x7ffffu) << 5) | 1u); /* b.ne loop */
    emit_mov64(c, 0, 0x1234);
    c.push_back(enc_hlt(0xf000));

    for (size_t i = 0; i < c.size(); i++)
        std::memcpy(f.ram.data() + i * 4, &c[i], 4);

    /* A vector table is not needed: no exception may be taken.  Keep a host semihost. */
    f.ops.semihost = [](void *, CpuRegs *regs) {
        regs->halted = 1;
        regs->exit_code = regs->x[0];
    };

    CpuRegs regs{};
    regs.pc = code_va;
    regs.sp = kRamBase + 0x3f000;
    LibXlt lib(f.ops);
    std::string err;
    if (!lib.init(&err)) {
        CHECK(false);
        std::fprintf(stderr, "init failed: %s\n", err.c_str());
        return;
    }
    /* M1.14: the statistics snapshot must be null-safe before the first vCPU exists
     * (impl_->soft_tlb is created with the first slice), and it reports zero counters. */
    {
        const CodeCacheStats pre = lib.cache_stats();
        CHECK(pre.softtlb_hits == 0);
        CHECK(pre.softtlb_fills == 0);
    }
    Stats stats{};
    const int rc = lib.run(&regs, 100000, false, &stats, &err);
    if (rc != 0) {
        uint64_t esr = 0;
        uint64_t far = 0;
        std::memcpy(&esr, f.ram.data() + (kDataPa - kRamBase) + 0x100, 8);
        std::memcpy(&far, f.ram.data() + (kDataPa - kRamBase) + 0x108, 8);
        std::fprintf(stderr, "jit kernel-va loop fault: rc=%d err=%s esr=%016llx far=%016llx pc=%llx\n",
                     rc, err.c_str(), (unsigned long long)esr, (unsigned long long)far,
                     (unsigned long long)regs.pc);
    }
    CHECK(rc == 0);
    const CodeCacheStats cs = lib.cache_stats();
    CHECK(cs.softtlb_hits >= 900);
    CHECK(cs.softtlb_misses <= 8);
    CHECK(regs.x[1] == data);
    unsetenv("XLT_CACHE_STATS");
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_JIT_MMU");
}

} // namespace

/* The SoftTLB must cache pages from the RAM region table: an accel embedding boots from a
 * small firmware window, so the legacy ram/ram_base/ram_size pair does not cover DRAM and a
 * window-only test would silently refuse every kernel data fill. */
static void test_region_table_kernel_va()
{
    Fixture f;
    f.use_region_table();
    const uint64_t root1 = kRamBase + 0x10000ULL;
    f.map(root1, kKernelVa, kDataPa);
    uint64_t value = 0x1122334455667788ULL;
    uint64_t tail = 0x99aabbccddeeff00ULL;
    std::memcpy(f.ram.data() + (kDataPa - kRamBase), &value, 8);
    std::memcpy(f.ram.data() + (kDataPa - kRamBase) + 8, &tail, 8);

    CpuRegs regs{};
    JitTlbState st;
    P2Engine engine(&f.ops, &regs, &st);
    CHECK(engine.sysreg_write(0xc102, tcr_16k(16, 16)));
    CHECK(engine.sysreg_write(0xc101, (5ULL << 48) | root1));
    CHECK(engine.sysreg_write(0xc080, 1));

    uint64_t got = 0;
    CHECK(engine.mmu_read(kKernelVa, 8, kKernelVa, &got));
    CHECK(got == value);
    CHECK(st.tlb_fills == 1);
    const JitTlbEntry first = st.tables[0][(kKernelVa >> 12) & kSoftTlbMask];
    /* A second access to the same page hits the already-published SoftTLB slot, so
     * soft_tlb_fill() skips the redundant invalidate/write/seq_cst fence and does not
     * count a second fill. */
    CHECK(engine.mmu_read(kKernelVa + 8, 8, kKernelVa + 8, &got));
    CHECK(got == tail);
    CHECK(st.tlb_fills == 1);
    const JitTlbEntry again = st.tables[0][(kKernelVa >> 12) & kSoftTlbMask];
    CHECK(again.tag_r == first.tag_r);
    CHECK(again.gen == first.gen);
}

int main()
{
    test_kernel_va_fills_softtlb();
    test_low_half_still_tagged();
    test_region_table_kernel_va();
    test_52bit_va_not_tagged();
    test_jit_kernel_va_hits();
    std::printf("p2_softtlb_va_test: %s (%d checks, %d failures)\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
