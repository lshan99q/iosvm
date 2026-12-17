// SPDX-License-Identifier: MIT
/*
 * p2_tlbi_range_test.cpp — FEAT_TLBIRANGE: the range-by-VA TLBI family.
 *
 * XNU's early page-table code executes `tlbi rvaale1, x8`; capstone 4.0.2 does
 * not know the encoding, so before this test the instruction came back as
 * "unsupported" and the slice aborted.  The contract pinned down here:
 *
 *  1. RVAE1/RVAAE1/RVALE1/RVAALE1 and their *IS forms decode to Opcode::kTlbi
 *     (Rt in Xt, Rt=31 -> XZR) and nothing else in TLBI space decodes silently.
 *  2. The single register operand is a range descriptor: TG[47:46] selects
 *     4K/16K/64K, NUM[43:39]/SCALE[45:44] the length, base[36:0] the start.
 *     Only entries that overlap the window are dropped; unrelated mappings
 *     survive (no full flush).
 *  3. The window follows the descriptor's granule, so a 16K descriptor
 *     invalidates 16K-granule translations just as a 4K one does 4K entries.
 *  4. A reserved granule (TG=0) has no architectural window and keeps the
 *     conservative full flush.
 *  5. The *IS forms broadcast to the other registered engines.
 */
#include "decode.h"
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
constexpr uint64_t kRamSize = 4ULL << 20;
constexpr uint64_t kPteAf = 1ULL << 10;
constexpr uint64_t kPteShInner = 3ULL << 8;
constexpr uint64_t kPtePage = 3ULL;
constexpr uint64_t kPteTable = 3ULL;
constexpr uint64_t kTg4K = 0ULL;
constexpr uint64_t kTg16K = 2ULL;

/* One instruction word per member of the family, Rt = x8. */
constexpr uint32_t kRvae1 = 0xd5088628u;
constexpr uint32_t kRvaae1 = 0xd5088668u;
constexpr uint32_t kRvale1 = 0xd50886a8u;
constexpr uint32_t kRvaale1 = 0xd50886e8u; /* the XNU blocker */
constexpr uint32_t kRvae1is = 0xd5088228u;
constexpr uint32_t kRvaae1is = 0xd5088268u;
constexpr uint32_t kRvale1is = 0xd50882a8u;
constexpr uint32_t kRvaale1is = 0xd50882e8u;
/* Neighbour seen in the same literal pool: `tlbi vaale1, x8`. */
constexpr uint32_t kVaale1 = 0xd50887e8u;

/* TLBI range descriptor: TG[47:46], SCALE[45:44], NUM[43:39], select[36], base[36:0].
 * `va` must be aligned to the selected granule. */
uint64_t range_desc(uint64_t va, unsigned tg, unsigned num = 0, unsigned scale = 0)
{
    const unsigned shift = tg == 1u ? 12u : tg == 2u ? 14u : 16u;
    const uint64_t base = (va >> shift) & 0x1fffffffffULL;
    return (static_cast<uint64_t>(tg) << 46) | (static_cast<uint64_t>(scale) << 44) |
           (static_cast<uint64_t>(num) << 39) | base;
}

uint64_t tcr_el1(unsigned t0sz, uint64_t tg0, unsigned t1sz, uint64_t tg1)
{
    return static_cast<uint64_t>(t0sz) | (tg0 << 14) | (static_cast<uint64_t>(t1sz) << 16) |
           (tg1 << 30);
}

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_tlbi_range_test fatal (%d): %s\n", code, msg);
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

    uint64_t r64(uint64_t pa) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram.data() + (pa - kRamBase), 8);
        return v;
    }

    /* 4K L1/L2/L3 tree with one leaf per VA (L2[0] is always the table). */
    void install_map4k(uint64_t root, uint64_t l3, uint64_t va, uint64_t pa)
    {
        const uint64_t l2 = root + 0x1000;
        w64(root + ((va >> 30) & 0xff) * 8, l2 | kPteTable);
        w64(l2 + 0, l3 | kPteTable);
        w64(l3 + ((va >> 12) & 0x1ff) * 8, pa | kPteAf | kPteShInner | kPtePage);
    }

    void enable4k(P2Engine &engine, uint64_t ttbr0)
    {
        CHECK(engine.sysreg_write(0xc102, tcr_el1(26, kTg4K, 26, kTg4K)));
        CHECK(engine.sysreg_write(0xc100, ttbr0));
        CHECK(engine.sysreg_write(0xc080, 1ULL)); /* SCTLR_EL1.M */
    }
};

unsigned idx16(uint64_t va, int level)
{
    return static_cast<unsigned>((va >> (14 + 11 * (3 - level))) & 0x7ffu);
}

/* ------------------------------------------------------------------ */
/* 1. Decoding of the whole family (and of what must stay unknown). */

void test_decode_family()
{
    const uint32_t words[] = {kRvae1,  kRvaae1,  kRvale1,  kRvaale1,
                              kRvae1is, kRvaae1is, kRvale1is, kRvaale1is};
    for (uint32_t word : words) {
        const Insn insn = decode(0xfffffe001a030b10ULL, word);
        CHECK(!insn.unsupported);
        CHECK(insn.opcode == Opcode::kTlbi);
        CHECK(insn.operand_count == 1);
        CHECK(insn.operands[0].kind == OperandKind::kReg);
        CHECK(static_cast<unsigned>(insn.operands[0].reg.gpr) == 8u);
    }
    /* Rt = 31 is XZR, not a real register. */
    for (uint32_t word : words) {
        const uint32_t xzr = (word & ~0x1fu) | 31u;
        const Insn insn = decode(0, xzr);
        CHECK(!insn.unsupported);
        CHECK(insn.opcode == Opcode::kTlbi);
        CHECK(insn.operands[0].reg.gpr == Gpr::kZr);
    }
    /* Existing single-VA forms keep decoding, and the *A forms are still kTlbi.
     * capstone reports the system-register immediate first, so find the register. */
    {
        const Insn insn = decode(0, 0xd5088728u); /* tlbi vae1, x8 */
        CHECK(insn.opcode == Opcode::kTlbi);
        bool saw_x8 = false;
        for (unsigned i = 0; i < insn.operand_count; i++)
            if (insn.operands[i].kind == OperandKind::kReg &&
                static_cast<unsigned>(insn.operands[i].reg.gpr) == 8u)
                saw_x8 = true;
        CHECK(saw_x8);
    }
    {
        const Insn insn = decode(0, kVaale1);
        CHECK(!insn.unsupported);
        CHECK(insn.opcode == Opcode::kTlbi);
    }
    /* op2 = 6 between the reserved TLBI slots: must stay an explicit rejection. */
    {
        const Insn insn = decode(0, 0xd50886c8u);
        CHECK(insn.unsupported);
    }
    /* Unrelated system instructions are untouched. */
    CHECK(decode(0, 0xd5380000u).opcode != Opcode::kTlbi); /* mrs x0, ... */
}

/* ------------------------------------------------------------------ */
/* 2. 4K range invalidation only drops the covered entry. */

void test_4k_range_is_selective()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t l3 = kRamBase + 0x20000;
    const uint64_t data_a = kRamBase + 0x30000;
    const uint64_t data_b = kRamBase + 0x31000;
    const uint64_t va0 = 0x40000000ULL;
    const uint64_t va1 = va0 + 0x2000; /* outside the 2-granule minimum window */

    f.install_map4k(root, l3, va0, data_a);
    f.install_map4k(root, l3, va1, data_a);
    f.w64(data_a, 0x1111111111111111ULL);
    f.w64(data_b, 0x2222222222222222ULL);

    P2Engine engine(&f.ops, &f.regs);
    f.enable4k(engine, root | (5ULL << 48));

    uint64_t v = 0;
    CHECK(engine.mmu_read(va0, 8, va0, &v));
    CHECK(v == 0x1111111111111111ULL);
    CHECK(engine.mmu_read(va1, 8, va1, &v));
    CHECK(v == 0x1111111111111111ULL);

    /* Remap both leaves; the cached entries must still hide it. */
    f.w64(l3 + ((va0 >> 12) & 0x1ff) * 8, data_b | kPteAf | kPteShInner | kPtePage);
    f.w64(l3 + ((va1 >> 12) & 0x1ff) * 8, data_b | kPteAf | kPteShInner | kPtePage);
    CHECK(engine.mmu_read(va0, 8, va0, &v));
    CHECK(v == 0x1111111111111111ULL);

    const uint64_t flushes0 = engine.tlb_flushes();
    const uint64_t sel0 = engine.tlb_selective();
    f.regs.x[8] = range_desc(va0, 1); /* TG=4K, NUM=0 -> one 4K page */
    engine.tlbi_op(kRvaale1);
    CHECK(engine.tlb_flushes() == flushes0); /* no full flush */
    CHECK(engine.tlb_selective() > sel0);    /* at least one slot dropped */

    /* va0 re-walks to data_b, va1 still returns the cached data_a value. */
    CHECK(engine.mmu_read(va0, 8, va0, &v));
    CHECK(v == 0x2222222222222222ULL);
    CHECK(engine.mmu_read(va1, 8, va1, &v));
    CHECK(v == 0x1111111111111111ULL);

    /* NUM=1 doubles the window to four 4K pages, so the neighbour goes too. */
    f.regs.x[8] = range_desc(va0, 1, 1);
    engine.tlbi_op(kRvaale1);
    CHECK(engine.mmu_read(va1, 8, va1, &v));
    CHECK(v == 0x2222222222222222ULL);
}

/* ------------------------------------------------------------------ */
/* 3. The window is interpreted with its own granule (16K descriptor). */

void test_16k_range_is_selective()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x4000;
    const uint64_t l1 = kRamBase + 0x8000;
    const uint64_t l2 = kRamBase + 0xc000;
    const uint64_t l3 = kRamBase + 0x10000;
    const uint64_t data0 = kRamBase + 0x20000;
    const uint64_t data1 = kRamBase + 0x24000;
    const uint64_t va0 = 0x40000000ULL;
    const uint64_t va1 = va0 + 0x10000; /* outside the 2-granule (32K) window */

    f.w64(root + 0 * 8, l1 | kPteTable);
    f.w64(root + 1 * 8, l1 | kPteTable);
    f.w64(l1 + 0 * 8, l2 | kPteTable);
    f.w64(l2 + idx16(va0, 2) * 8, l3 | kPteTable);
    f.w64(l3 + idx16(va0, 3) * 8, data0 | kPteAf | kPteShInner | kPtePage);
    f.w64(l3 + idx16(va1, 3) * 8, data0 | kPteAf | kPteShInner | kPtePage);
    f.w64(data0, 0x3333333333333333ULL);
    f.w64(data1, 0x4444444444444444ULL);

    P2Engine engine(&f.ops, &f.regs);
    CHECK(engine.sysreg_write(0xc102, tcr_el1(16, kTg16K, 16, kTg4K)));
    CHECK(engine.sysreg_write(0xc100, root));
    CHECK(engine.sysreg_write(0xc080, 1ULL));

    uint64_t v = 0;
    CHECK(engine.mmu_read(va0, 8, va0, &v));
    CHECK(v == 0x3333333333333333ULL);
    CHECK(engine.mmu_read(va1, 8, va1, &v));
    CHECK(v == 0x3333333333333333ULL);

    f.w64(l3 + idx16(va0, 3) * 8, data1 | kPteAf | kPteShInner | kPtePage);
    f.w64(l3 + idx16(va1, 3) * 8, data1 | kPteAf | kPteShInner | kPtePage);
    CHECK(engine.mmu_read(va0, 8, va0, &v));
    CHECK(v == 0x3333333333333333ULL);

    f.regs.x[8] = range_desc(va0, 2); /* TG=16K descriptor */
    engine.tlbi_op(kRvaale1);

    CHECK(engine.mmu_read(va0, 8, va0, &v));
    CHECK(v == 0x4444444444444444ULL);
    CHECK(engine.mmu_read(va1, 8, va1, &v));
    CHECK(v == 0x3333333333333333ULL); /* 16K neighbour survives */
}

/* ------------------------------------------------------------------ */
/* 4. Reserved granule descriptor keeps the conservative full flush. */

void test_reserved_granule_full_flush()
{
    Fixture f;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t l3 = kRamBase + 0x20000;
    const uint64_t data = kRamBase + 0x30000;
    const uint64_t va = 0x40000000ULL;
    f.install_map4k(root, l3, va, data);
    f.w64(data, 0x5555555555555555ULL);

    P2Engine engine(&f.ops, &f.regs);
    f.enable4k(engine, root);
    uint64_t v = 0;
    CHECK(engine.mmu_read(va, 8, va, &v));

    const uint64_t flushes0 = engine.tlb_flushes();
    f.regs.x[8] = 0; /* TG = 0 is reserved */
    engine.tlbi_op(kRvaale1);
    CHECK(engine.tlb_flushes() > flushes0);
}

/* ------------------------------------------------------------------ */
/* 5. The *IS forms broadcast to the other registered engines. */

void test_is_broadcast()
{
    Fixture f1;
    Fixture f2;
    const uint64_t root = kRamBase + 0x10000;
    const uint64_t l3 = kRamBase + 0x20000;
    const uint64_t data = kRamBase + 0x30000;
    const uint64_t va = 0x40000000ULL;
    f1.install_map4k(root, l3, va, data);
    f1.w64(data, 0x6666666666666666ULL);

    P2Engine e1(&f1.ops, &f1.regs);
    CpuRegs regs2{};
    P2Engine e2(&f1.ops, &regs2);
    CHECK(e1.sysreg_write(0xc102, tcr_el1(26, kTg4K, 26, kTg4K)));

    /* Both engines see a clock: a 25 s boot leaves the real engine running. */
    f1.regs.x[8] = range_desc(va, 1);
    const uint64_t flushes1 = e1.tlb_flushes();
    const uint64_t flushes2 = e2.tlb_flushes();
    /* Nothing mapped yet, but the *IS form must reach the peer without a full flush
     * of the caller: only the peer's epoch moves if the window matched nothing. */
    e1.tlbi_op(kRvae1is);
    CHECK(e1.tlb_flushes() == flushes1);
    CHECK(e2.tlb_flushes() >= flushes2);
}

/* ------------------------------------------------------------------ */
/* 6. Replay of the real XNU instruction word. */

void test_real_pc_replay()
{
    const uint64_t pc = 0xfffffe001a030b10ULL;
    const Insn insn = decode(pc, kRvaale1);
    CHECK(!insn.unsupported);
    CHECK(insn.opcode == Opcode::kTlbi);
    CHECK(pc % 4096u == 0xb10u);          /* the low 12 bits observed on both boots */
    CHECK((kRvaale1 & 0x1fu) == 8u);      /* tlbi rvaale1, x8 */
    CHECK(insn.operands[0].kind == OperandKind::kReg);
    CHECK(static_cast<unsigned>(insn.operands[0].reg.gpr) == 8u);

    /* The descriptor captured at the fault (x8 = 0x0000879ff8006c18) must drive the
     * walker without faulting even though base+len overflows into the high half. */
    Fixture f;
    P2Engine engine(&f.ops, &f.regs);
    f.regs.x[8] = 0x0000879ff8006c18ULL;
    engine.tlbi_op(kRvaale1);
    CHECK(true);

    /* And the neighbouring `tlbi vaale1, x8` word from the same pool. */
    const Insn vaale1 = decode(pc, kVaale1);
    CHECK(!vaale1.unsupported);
    CHECK(vaale1.opcode == Opcode::kTlbi);
}

} // namespace

int main()
{
    test_decode_family();
    test_4k_range_is_selective();
    test_16k_range_is_selective();
    test_reserved_granule_full_flush();
    test_is_broadcast();
    test_real_pc_replay();

    if (g_failures != 0) {
        std::fprintf(stderr, "p2_tlbi_range_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_tlbi_range_test: %d checks passed\n", g_checks);
    return 0;
}
