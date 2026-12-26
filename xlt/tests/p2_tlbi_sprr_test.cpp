// SPDX-License-Identifier: MIT
/*
 * p2_tlbi_sprr_test.cpp — stage-1 TLBI (VA/ASID/16K/direct-edge) and Apple SPRR + GXF_ABORT.
 *
 * Covers the two MMU correctness fixes required for iOS27 iBoot2 past GXF/SPRR bring-up:
 *   1. TLBI VAE1/VALE1/VAAE1 and *IS variants:
 *      - VA = sign_extend(operand[43:0]) << 12; ASID = (operand >> 48) & 0xffff.
 *      - 16 KiB granule invalidates all 4 4 KiB SoftTLB sub-slots and matches tlb[] aligned.
 *      - Selective TLBI advances P2Engine::epoch() so JitDirectEdge cannot chain to a stale PA.
 *   2. Apple SPRR permissions + GXF_ABORT:
 *      - When (gxf_regs[kVregSprrConfig] & 1) != 0, permissions come from S3_6_C15_C1_5 (EL0) /
 *        S3_6_C15_C1_6 (EL1) indexed by (AP << 2) | (UXN << 1) | PXN + guarded state.
 *      - Unguarded EL1 instruction fetch of a GL1-executable page triggers EXCP_GXF_ABORT
 *        (ARMFault_GXF_Abort IFSC = (level & 3) | 0xc) and enters guarded mode at GXF_ABORT_EL1.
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
constexpr uint64_t kRamSize = 8ULL << 20;

constexpr uint64_t kPteAf = 1ULL << 10;
constexpr uint64_t kPteShInner = 3ULL << 8;
constexpr uint64_t kPtePage = 3ULL;
constexpr uint64_t kPteTable = 3ULL;

/* 16 KiB granule, 47-bit VA (T0SZ=17, TG0=16K, T1SZ=17, TG1=16K), start level = 1. */
constexpr unsigned kPageShift16K = 14;
constexpr unsigned kIndexBits16K = 11;
constexpr uint64_t kTcr16K47 = 17ULL | (2ULL << 14) | (17ULL << 16) | (1ULL << 30);

constexpr uint32_t kTlbiVae1X0 = 0xd5088720u;    /* tlbi vae1, x0 */
constexpr uint32_t kTlbiVaae1X0 = 0xd5088760u;   /* tlbi vaae1, x0 */
constexpr uint32_t kTlbiVale1IsX0 = 0xd50883a0u; /* tlbi vale1is, x0 */
constexpr uint32_t kHlt0 = 0xd45e0000u;

constexpr uint64_t tlbi_va_op(uint64_t va, uint64_t asid)
{
    return ((asid & 0xffffULL) << 48) | ((va >> 12) & 0xfffffffffffULL);
}

constexpr uint64_t make_sprr_pte(uint64_t pa, unsigned sprr_idx)
{
    const uint64_t ap = (sprr_idx >> 2) & 3ULL;
    const uint64_t uxn = (sprr_idx >> 1) & 1ULL;
    const uint64_t pxn = sprr_idx & 1ULL;
    return (pa & ~0x3fffULL) | (uxn << 54) | (pxn << 53) | kPteAf | kPteShInner | (ap << 6) |
           kPtePage;
}

constexpr uint32_t hvc(uint32_t imm)
{
    return 0xd4000002u | ((imm & 0xffffu) << 5);
}
constexpr uint32_t hvc_vreg_write(unsigned vreg, unsigned rt)
{
    return hvc(0x8000u | ((vreg & 0x1ffu) << 6) | (rt & 0x1fu));
}
constexpr uint32_t hvc_vreg_read(unsigned vreg, unsigned rt)
{
    return hvc(0x8000u | ((vreg & 0x1ffu) << 6) | (1u << 5) | (rt & 0x1fu));
}
constexpr uint32_t movz64(unsigned rd, uint16_t imm, unsigned shift16 = 0)
{
    return 0xd2800000u | ((shift16 & 3u) << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 0x1fu);
}
constexpr uint32_t movk64(unsigned rd, uint16_t imm, unsigned shift16)
{
    return 0xf2800000u | ((shift16 & 3u) << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 0x1fu);
}
constexpr uint32_t ret_insn()
{
    return 0xd65f03c0u;
}
constexpr uint32_t blr_insn(unsigned rn)
{
    return 0xd63f0000u | ((rn & 0x1fu) << 5);
}
constexpr uint32_t br_insn(unsigned rn)
{
    return 0xd61f0000u | ((rn & 0x1fu) << 5);
}
constexpr uint32_t str64_imm(unsigned rt, unsigned rn, unsigned byte_off = 0)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 0x1fu) << 5) | (rt & 0x1fu);
}
constexpr uint32_t dsb_sy()
{
    return 0xd5033f9fu;
}
constexpr uint32_t isb_sy()
{
    return 0xd5033fdfu;
}
constexpr uint32_t genter_insn(unsigned tag)
{
    return 0x00201420u | (tag & 0x1fu);
}
constexpr uint32_t gexit_insn()
{
    return 0x00201400u;
}

unsigned idx16k(uint64_t va, int level)
{
    const unsigned shift = kPageShift16K + kIndexBits16K * static_cast<unsigned>(3 - level);
    return static_cast<unsigned>((va >> shift) & ((1ULL << kIndexBits16K) - 1ULL));
}

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_tlbi_sprr_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}
void semihost_halt(void *, CpuRegs *regs)
{
    regs->halted = true;
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};
    CpuRegs regs{};

    Fixture()
    {
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
        ops.semihost = semihost_halt;
    }

    void w32(uint64_t pa, uint32_t v)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &v, 4);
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

    /* Install a 16 KiB L1->L2->L3 mapping (47-bit VA). */
    void map16k(uint64_t l1, uint64_t l2, uint64_t l3, uint64_t va, uint64_t pte)
    {
        w64(l1 + idx16k(va, 1) * 8, l2 | kPteTable);
        w64(l2 + idx16k(va, 2) * 8, l3 | kPteTable);
        w64(l3 + idx16k(va, 3) * 8, pte);
    }

    /* Emit a 64-bit constant load into `rd` starting at `pa`, returning next PA. */
    uint64_t emit_mov64(uint64_t pa, unsigned rd, uint64_t val)
    {
        w32(pa + 0, movz64(rd, static_cast<uint16_t>(val & 0xffffu), 0));
        w32(pa + 4, movk64(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
        w32(pa + 8, movk64(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
        w32(pa + 12, movk64(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
        return pa + 16;
    }
};

/* Helper: run one short HVC vreg write instruction on a P2Engine with MMU off. */
void write_vreg_via_hvc(Fixture &f, P2Engine &engine, uint64_t scratch_pc, unsigned vreg,
                        uint64_t value)
{
    const uint64_t saved_pc = f.regs.pc;
    const uint64_t saved_x0 = f.regs.x[0];
    f.w32(scratch_pc, hvc_vreg_write(vreg, 0));
    f.regs.x[0] = value;
    f.regs.pc = scratch_pc;
    std::string err;
    CHECK(engine.step_one(&err) == 0);
    f.regs.x[0] = saved_x0;
    f.regs.pc = saved_pc;
}

uint64_t read_vreg_via_hvc(Fixture &f, P2Engine &engine, uint64_t scratch_pc, unsigned vreg)
{
    const uint64_t saved_pc = f.regs.pc;
    const uint64_t saved_x0 = f.regs.x[0];
    f.w32(scratch_pc, hvc_vreg_read(vreg, 0));
    f.regs.x[0] = 0;
    f.regs.pc = scratch_pc;
    std::string err;
    CHECK(engine.step_one(&err) == 0);
    const uint64_t val = f.regs.x[0];
    f.regs.x[0] = saved_x0;
    f.regs.pc = saved_pc;
    return val;
}

/* Program SPRR EL0/EL1 tables and enable SPRR_CONFIG_EL1=1 in a way that works both
 * before and after gxf_msr_vreg() remaps C1_5/C1_6. */
void setup_sprr(Fixture &f, P2Engine &engine, uint64_t scratch_pc, uint64_t el0_table,
                uint64_t el1_table, uint64_t gxf_abort_vec, uint64_t sp_gl11)
{
    /* Write via sysreg first (takes effect after gxf_msr_vreg fixes C1_5/C1_6). */
    engine.sysreg_write(0xf78du, el0_table); /* S3_6_C15_C1_5 */
    engine.sysreg_write(0xf78eu, el1_table); /* S3_6_C15_C1_6 */
    engine.sysreg_write(0xf7c2u, gxf_abort_vec);
    /* HVC vreg slots: 0 = C1_5 (EL0 table), 6 = C1_6 (EL1 table), 7 = SPRR_CONFIG_EL1
     * (C1_0, the enable -- apple-virt.c:1119 / internals.h:511), 4 = GXF_ABORT,
     * 10 = SP_GL11. */
    write_vreg_via_hvc(f, engine, scratch_pc, 0, el0_table);
    write_vreg_via_hvc(f, engine, scratch_pc, 6, el1_table);
    write_vreg_via_hvc(f, engine, scratch_pc, 4, gxf_abort_vec);
    write_vreg_via_hvc(f, engine, scratch_pc, 10, sp_gl11);
    write_vreg_via_hvc(f, engine, scratch_pc, 7, 1ULL);
}

/* --------------------------------------------------------------------------
 * 1. 16K TTBR1 remap + TLBI VAE1: sign-extended VA, ASID matching, all 4
 *    SoftTLB sub-slots cleared, neighbour 16K page preserved, epoch bumped.
 * -------------------------------------------------------------------------- */
void test_tlbi_vae1_16k_ttbr1_all_four_subslots()
{
    Fixture f;
    JitTlbState st{};
    const uint64_t l1 = kRamBase + 0x10000;
    const uint64_t l2 = kRamBase + 0x14000;
    const uint64_t l3 = kRamBase + 0x18000;
    const uint64_t pa_old = kRamBase + 0x20000;
    const uint64_t pa_new = kRamBase + 0x24000;
    const uint64_t pa_nbr = kRamBase + 0x28000;
    const uint64_t va_base = 0xfffffe001a004000ULL;
    const uint64_t va_nbr = 0xfffffe001a008000ULL;
    const uint64_t asid = 3ULL;

    f.map16k(l1, l2, l3, va_base, pa_old | kPteAf | kPteShInner | kPtePage);
    f.map16k(l1, l2, l3, va_nbr, pa_nbr | kPteAf | kPteShInner | kPtePage);
    for (unsigned sub = 0; sub < 4; sub++) {
        f.w64(pa_old + sub * 0x1000ULL, 0x1111000000000000ULL + sub);
        f.w64(pa_new + sub * 0x1000ULL, 0x2222000000000000ULL + sub);
    }
    f.w64(pa_nbr, 0x9999999999999999ULL);

    P2Engine engine(&f.ops, &f.regs, &st);
    CHECK(engine.sysreg_write(0xc102, kTcr16K47));
    CHECK(engine.sysreg_write(0xc101, l1 | (asid << 48)));
    CHECK(engine.sysreg_write(0xc080, 1ULL));

    /* Fill tlb[] (16K) and all 4 4K SoftTLB sub-slots for va_base, plus neighbour. */
    uint64_t v = 0;
    for (unsigned sub = 0; sub < 4; sub++) {
        CHECK(engine.mmu_read(va_base + sub * 0x1000ULL, 8, va_base, &v));
        CHECK(v == 0x1111000000000000ULL + sub);
        const uint64_t slot = ((va_base + sub * 0x1000ULL) >> 12) & kSoftTlbMask;
        CHECK(st.tables[0][slot].tag_r != kSoftTlbInvalid);
    }
    CHECK(engine.mmu_read(va_nbr, 8, va_nbr, &v));
    CHECK(v == 0x9999999999999999ULL);
    const uint64_t nbr_slot = (va_nbr >> 12) & kSoftTlbMask;
    CHECK(st.tables[0][nbr_slot].tag_r != kSoftTlbInvalid);

    /* Remap L3 PTE to pa_new; cached entry must still hide it until TLBI. */
    f.w64(l3 + idx16k(va_base, 3) * 8, pa_new | kPteAf | kPteShInner | kPtePage);
    CHECK(engine.mmu_read(va_base + 0x3000ULL, 8, va_base, &v));
    CHECK(v == 0x1111000000000003ULL);

    /* Wrong ASID (4 != 3): must NOT drop va_base. */
    const uint64_t ep_before_miss = engine.epoch();
    f.regs.x[0] = tlbi_va_op(va_base, 4ULL);
    engine.tlbi_op(kTlbiVae1X0);
    CHECK(engine.epoch() > ep_before_miss);
    CHECK(engine.mmu_read(va_base + 0x1000ULL, 8, va_base, &v));
    CHECK(v == 0x1111000000000001ULL);

    /* Correct ASID (3), passing an unaligned 4K sub-page (+0x2000) inside the 16K granule. */
    const uint64_t flushes0 = engine.tlb_flushes();
    const uint64_t sel0 = engine.tlb_selective();
    const uint64_t ep0 = engine.epoch();
    f.regs.x[0] = tlbi_va_op(va_base + 0x2000ULL, asid);
    engine.tlbi_op(kTlbiVae1X0);

    CHECK(engine.tlb_flushes() == flushes0); /* no full flush */
    CHECK(engine.tlb_selective() >= sel0 + 4);
    CHECK(engine.epoch() > ep0); /* advances epoch for chain invalidation */

    /* All 4 4K SoftTLB slots for va_base must be invalid; neighbour must survive. */
    for (unsigned sub = 0; sub < 4; sub++) {
        const uint64_t slot = ((va_base + sub * 0x1000ULL) >> 12) & kSoftTlbMask;
        CHECK(st.tables[0][slot].tag_r == kSoftTlbInvalid);
        CHECK(st.tables[0][slot].tag_w == kSoftTlbInvalid);
    }
    CHECK(st.tables[0][nbr_slot].tag_r != kSoftTlbInvalid);

    /* Re-reading all 4 subpages must now see pa_new. */
    for (unsigned sub = 0; sub < 4; sub++) {
        CHECK(engine.mmu_read(va_base + sub * 0x1000ULL, 8, va_base, &v));
        CHECK(v == 0x2222000000000000ULL + sub);
    }
}

/* --------------------------------------------------------------------------
 * 2. TLBI VAAE1 (ASID-agnostic) and TLBI VALE1IS (cross-engine broadcast)
 *    on 16K TTBR1 high VAs.
 * -------------------------------------------------------------------------- */
void test_tlbi_vaae1_and_vale1is_16k_ttbr1()
{
    Fixture f;
    CpuRegs regs2{};
    const uint64_t l1 = kRamBase + 0x10000;
    const uint64_t l2 = kRamBase + 0x14000;
    const uint64_t l3 = kRamBase + 0x18000;
    const uint64_t pa_a = kRamBase + 0x20000;
    const uint64_t pa_b = kRamBase + 0x24000;
    const uint64_t pa_c = kRamBase + 0x28000;
    const uint64_t va = 0xfffffe001c000000ULL;

    f.map16k(l1, l2, l3, va, pa_a | kPteAf | kPteShInner | kPtePage);
    f.w64(pa_a + 0x3000ULL, 0xaaaa0000ULL);
    f.w64(pa_b + 0x3000ULL, 0xbbbb0000ULL);
    f.w64(pa_c + 0x3000ULL, 0xcccc0000ULL);

    P2Engine e1(&f.ops, &f.regs);
    P2Engine e2(&f.ops, &regs2);
    for (P2Engine *e : {&e1, &e2}) {
        CHECK(e->sysreg_write(0xc102, kTcr16K47));
        CHECK(e->sysreg_write(0xc101, l1 | (9ULL << 48)));
        CHECK(e->sysreg_write(0xc080, 1ULL));
        uint64_t v = 0;
        CHECK(e->mmu_read(va + 0x3000ULL, 8, va, &v));
        CHECK(v == 0xaaaa0000ULL);
    }

    /* Remap to pa_b and issue VAAE1 with bogus ASID=0x1234 on e1: e1 sees pa_b. */
    f.w64(l3 + idx16k(va, 3) * 8, pa_b | kPteAf | kPteShInner | kPtePage);
    f.regs.x[0] = tlbi_va_op(va + 0x1000ULL, 0x1234ULL);
    e1.tlbi_op(kTlbiVaae1X0);
    uint64_t v = 0;
    CHECK(e1.mmu_read(va + 0x3000ULL, 8, va, &v));
    CHECK(v == 0xbbbb0000ULL);

    /* Remap to pa_c and broadcast VALE1IS with ASID=9 from e1: e2 must also drop it. */
    f.w64(l3 + idx16k(va, 3) * 8, pa_c | kPteAf | kPteShInner | kPtePage);
    const uint64_t ep2_before = e2.epoch();
    f.regs.x[0] = tlbi_va_op(va, 9ULL);
    e1.tlbi_op(kTlbiVale1IsX0);
    CHECK(e2.epoch() > ep2_before);
    CHECK(e1.mmu_read(va + 0x3000ULL, 8, va, &v));
    CHECK(v == 0xcccc0000ULL);
    CHECK(e2.mmu_read(va + 0x3000ULL, 8, va, &v));
    CHECK(v == 0xcccc0000ULL);
}

/* --------------------------------------------------------------------------
 * 3. End-to-end JIT test: JitDirectEdge must not jump to stale PA after
 *    remapping a 16K TTBR1 code page + TLBI VAE1.
 * -------------------------------------------------------------------------- */
void test_tlbi_vae1_invalidates_jit_direct_edge()
{
    Fixture f;
    const uint64_t l1 = kRamBase + 0x10000;
    const uint64_t l2 = kRamBase + 0x14000;
    const uint64_t l3 = kRamBase + 0x18000;
    const uint64_t pa_caller = kRamBase + 0x20000;
    const uint64_t pa_target_a = kRamBase + 0x24000;
    const uint64_t pa_target_b = kRamBase + 0x28000;
    const uint64_t va_caller = 0xfffffe001a000000ULL;
    const uint64_t va_target = 0xfffffe001a004000ULL;
    const uint64_t va_l3 = 0xfffffe001a008000ULL; /* writable alias to L3 table */
    const uint64_t asid = 2ULL;

    f.map16k(l1, l2, l3, va_caller, pa_caller | kPteAf | kPteShInner | kPtePage);
    f.map16k(l1, l2, l3, va_target, pa_target_a | kPteAf | kPteShInner | kPtePage);
    f.map16k(l1, l2, l3, va_l3, l3 | kPteAf | kPteShInner | kPtePage);

    /* Target A returns 0x1111 in x0; target B returns 0x2222 in x0. */
    f.w32(pa_target_a + 0, movz64(0, 0x1111u));
    f.w32(pa_target_a + 4, ret_insn());
    f.w32(pa_target_b + 0, movz64(0, 0x2222u));
    f.w32(pa_target_b + 4, ret_insn());

    /* Caller (runs at va_caller):
     *   Single `bl va_target` site executed in a 4-iteration loop (x15 = 0..3):
     *   - iter 0: compiles va_target->pa_target_a, patches JitDirectEdge -> x10 = 0x1111
     *   - iter 1: takes the patched JitDirectEdge -> x11 = 0x1111
     *   - iter 2: takes the patched JitDirectEdge -> x12 = 0x1111, then remaps
     *             L3[va_target] -> pa_target_b and runs `tlbi vae1, x3; dsb sy; isb`
     *   - iter 3: re-executes the EXACT SAME `bl va_target` (whose JitDirectEdge was
     *             patched to pa_target_a!). Must NOT take the stale direct edge -> x13 = 0x2222.
     */
    auto emit_bl = [](uint64_t from, uint64_t to) -> uint32_t {
        const int64_t diff = static_cast<int64_t>(to - from) >> 2;
        return 0x94000000u | (static_cast<uint32_t>(diff) & 0x03ffffffu);
    };
    auto emit_b = [](uint64_t from, uint64_t to) -> uint32_t {
        const int64_t diff = static_cast<int64_t>(to - from) >> 2;
        return 0x14000000u | (static_cast<uint32_t>(diff) & 0x03ffffffu);
    };
    auto emit_b_ne = [](uint64_t from, uint64_t to) -> uint32_t {
        const int64_t diff = static_cast<int64_t>(to - from) >> 2;
        return 0x54000001u | ((static_cast<uint32_t>(diff) & 0x7ffffu) << 5);
    };
    auto emit_b_lt = [](uint64_t from, uint64_t to) -> uint32_t {
        const int64_t diff = static_cast<int64_t>(to - from) >> 2;
        return 0x5400000bu | ((static_cast<uint32_t>(diff) & 0x7ffffu) << 5);
    };
    auto emit_add_imm = [](unsigned rd, unsigned rn, uint32_t imm12) -> uint32_t {
        return 0x91000000u | ((imm12 & 0xfffu) << 10) | ((rn & 0x1fu) << 5) | (rd & 0x1fu);
    };
    auto emit_cmp_imm = [](unsigned rn, uint32_t imm12) -> uint32_t {
        return 0xf100001fu | ((imm12 & 0xfffu) << 10) | ((rn & 0x1fu) << 5);
    };
    auto emit_lsl_add_store = [&]() {
        /* Store x0 to [x6, x15, lsl #3]: str x0, [x6, x15, lsl #3] */
        return 0xf82f78c0u;
    };

    const uint64_t va_results = 0xfffffe001a00c000ULL;
    const uint64_t pa_results = kRamBase + 0x2c000;
    f.map16k(l1, l2, l3, va_results, pa_results | kPteAf | kPteShInner | kPtePage);

    uint64_t off = 0;
    const uint64_t loop_off = off;
    /* loop: bl va_target */
    f.w32(pa_caller + off, emit_bl(va_caller + off, va_target));
    off += 4;
    /* str x0, [x6, x15, lsl #3] */
    f.w32(pa_caller + off, emit_lsl_add_store());
    off += 4;
    /* cmp x15, #2 ; b.ne skip_remap */
    f.w32(pa_caller + off, emit_cmp_imm(15, 2));
    off += 4;
    const uint64_t bne_off = off;
    off += 4; /* patched below */
    /* Remap L3[va_target] -> pa_target_b and execute selective TLBI VAE1. */
    f.w32(pa_caller + off, str64_imm(1, 2, 0));
    off += 4;
    f.w32(pa_caller + off, dsb_sy());
    off += 4;
    f.w32(pa_caller + off, 0xd5088723u); /* tlbi vae1, x3 */
    off += 4;
    f.w32(pa_caller + off, dsb_sy());
    off += 4;
    f.w32(pa_caller + off, isb_sy());
    off += 4;
    const uint64_t skip_off = off;
    f.w32(pa_caller + bne_off, emit_b_ne(va_caller + bne_off, va_caller + skip_off));
    /* skip_remap: add x15, x15, #1 ; cmp x15, #4 ; b.lt loop ; hlt #0 */
    f.w32(pa_caller + off, emit_add_imm(15, 15, 1));
    off += 4;
    f.w32(pa_caller + off, emit_cmp_imm(15, 4));
    off += 4;
    f.w32(pa_caller + off, emit_b_lt(va_caller + off, va_caller + loop_off));
    off += 4;
    f.w32(pa_caller + off, kHlt0);
    (void)emit_b;

    /* Test with direct-edge chaining enabled in JIT MMU mode (JIT threshold=1 so
     * blocks compile immediately and patch JitDirectEdge before TLBI). */
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    LibXlt xlt(f.ops);
    std::string err;
    CHECK(xlt.init(&err));

    f.regs.x[1] = pa_target_b | kPteAf | kPteShInner | kPtePage;
    f.regs.x[2] = va_l3 + idx16k(va_target, 3) * 8;
    f.regs.x[3] = tlbi_va_op(va_target, asid);
    f.regs.x[6] = va_results;
    f.regs.x[15] = 0;

    /* Flat bootstrap at boot_pa enables 16K MMU and jumps to va_caller via BR x4. */
    const uint64_t boot_pa = kRamBase + 0x40000;
    const uint64_t l1_0 = kRamBase + 0x50000;
    const uint64_t l2_0 = kRamBase + 0x54000;
    const uint64_t l3_0 = kRamBase + 0x58000;
    f.map16k(l1_0, l2_0, l3_0, boot_pa, boot_pa | kPteAf | kPteShInner | kPtePage);

    uint64_t p = boot_pa;
    p = f.emit_mov64(p, 5, kTcr16K47);
    f.w32(p, 0xd5182045u); /* msr tcr_el1, x5 */
    p += 4;
    p = f.emit_mov64(p, 5, l1_0);
    f.w32(p, 0xd5182005u); /* msr ttbr0_el1, x5 */
    p += 4;
    p = f.emit_mov64(p, 5, l1 | (asid << 48));
    f.w32(p, 0xd5182025u); /* msr ttbr1_el1, x5 */
    p += 4;
    p = f.emit_mov64(p, 5, 1ULL);
    f.w32(p, 0xd5181005u); /* msr sctlr_el1, x5 */
    p += 4;
    f.w32(p, isb_sy());
    p += 4;
    p = f.emit_mov64(p, 4, va_caller);
    f.w32(p, br_insn(4));

    f.regs.pc = boot_pa;
    Stats stats{};
    CHECK(xlt.run(&f.regs, 100000, false, &stats, &err) == 0);
    if (!err.empty())
        std::fprintf(stderr, "jit direct edge test err: %s\n", err.c_str());
    CHECK(f.regs.halted != 0);
    CHECK(f.r64(pa_results + 0) == 0x1111u);
    CHECK(f.r64(pa_results + 8) == 0x1111u);
    CHECK(f.r64(pa_results + 16) == 0x1111u);
    CHECK(f.r64(pa_results + 24) == 0x2222u);
    const CodeCacheStats cs = xlt.cache_stats();
    CHECK(cs.chained_hops > 0);
    CHECK(cs.chain_flushes > 0);
}

/* --------------------------------------------------------------------------
 * 4. SPRR EL1/GL1 permission matrix (iBoot2 table 0x2020a52a302abae6 + edge
 *    cases attr=0x9 execute-only and attr=0x7 GL=RX/EL=RW->none), including
 *    TLB-hit permission re-check.
 * -------------------------------------------------------------------------- */
void test_sprr_el1_and_gl1_permissions()
{
    Fixture f;
    const uint64_t l1 = kRamBase + 0x10000;
    const uint64_t l2 = kRamBase + 0x14000;
    const uint64_t l3 = kRamBase + 0x18000;
    const uint64_t scratch_pc = kRamBase + 0x20000;
    const uint64_t data_pa = kRamBase + 0x24000;
    const uint64_t genter_pa = kRamBase + 0x28000;
    const uint64_t gl1_entry_pa = kRamBase + 0x2c000;

    /* iBoot2's EL1 SPRR table (0x2020a52a302abae6):
     *   idx 0: 0x6 -> GL=RX (1), EL=R  (2)
     *   idx 1: 0xe -> GL=RW (3), EL=R  (2)
     *   idx 3: 0xb -> GL=R  (2), EL=RW (3)
     *   idx 6: 0x0 -> GL=0  (0), EL=0  (0)
     *   idx 10: 0x5 -> GL=RX (1), EL=RX (1)
     * Replace idx 12 with 0x9 (GL=R, EL=RX -> EL execute-only) and
     *         idx 14 with 0x7 (GL=RX, EL=RW -> EL none, GL=RX -> GXF_ABORT). */
    const uint64_t kEl1Table = 0x2729a52a302abae6ULL;
    const uint64_t va_base = 0xfffffe001e000000ULL;

    const unsigned idxs[] = {0, 1, 3, 6, 10, 12, 14};
    for (unsigned idx : idxs) {
        const uint64_t va = va_base + static_cast<uint64_t>(idx) * 0x4000ULL;
        f.map16k(l1, l2, l3, va, make_sprr_pte(data_pa, idx));
    }
    f.w64(data_pa, 0x123456789abcdef0ULL);

    P2Engine engine(&f.ops, &f.regs);
    setup_sprr(f, engine, scratch_pc, 0ULL, kEl1Table, 0xfffffe001f000000ULL, 0xfffffe001f010000ULL);
    CHECK(engine.sysreg_write(0xc102, kTcr16K47));
    CHECK(engine.sysreg_write(0xc101, l1));
    CHECK(engine.sysreg_write(0xc080, 1ULL));

    auto va_for = [&](unsigned idx) { return va_base + static_cast<uint64_t>(idx) * 0x4000ULL; };

    /* --- Unguarded EL1 --- */
    uint64_t v = 0;
    uint64_t pa = 0;
    uint32_t fsc = 0;

    /* idx 0 (0x6: GL=RX, EL=R): read OK (also warms tlb[]), write FAULT, exec GXF_ABORT. */
    CHECK(engine.mmu_read(va_for(0), 8, va_for(0), &v));
    CHECK(v == 0x123456789abcdef0ULL);
    CHECK(!engine.mmu_write(va_for(0), 8, va_for(0), 0x55ULL)); /* must not falsely hit tlb[] */
    CHECK(!engine.mmu_translate_fetch(va_for(0), &pa, &fsc));
    CHECK((fsc & 0x3fu) == 0x0fu);      /* L3 permission fault */
    CHECK((fsc & (1u << 16)) != 0u);    /* GXF_ABORT flag set! */

    /* idx 1 (0xe: GL=RW, EL=R): read OK, write FAULT, exec normal perm fault (no GXF_ABORT). */
    CHECK(engine.mmu_read(va_for(1), 8, va_for(1), &v));
    CHECK(!engine.mmu_write(va_for(1), 8, va_for(1), 0x55ULL));
    CHECK(!engine.mmu_translate_fetch(va_for(1), &pa, &fsc));
    CHECK(fsc == 0x0fu); /* no GXF_ABORT bit since GL is RW, not RX */

    /* idx 3 (0xb: GL=R, EL=RW): read OK, write OK, exec FAULT (no GXF_ABORT). */
    CHECK(engine.mmu_read(va_for(3), 8, va_for(3), &v));
    CHECK(engine.mmu_write(va_for(3), 8, va_for(3), 0xdeadbeefULL));
    CHECK(f.r64(data_pa) == 0xdeadbeefULL);
    CHECK(!engine.mmu_translate_fetch(va_for(3), &pa, &fsc));
    CHECK(fsc == 0x0fu);

    /* idx 6 (0x0: none/none): all denied. */
    CHECK(!engine.mmu_read(va_for(6), 8, va_for(6), &v));
    CHECK(!engine.mmu_write(va_for(6), 8, va_for(6), 1ULL));
    CHECK(!engine.mmu_translate_fetch(va_for(6), &pa, &fsc));
    CHECK(fsc == 0x0fu);

    /* idx 10 (0x5: GL=RX, EL=RX): read OK, write FAULT, exec OK. */
    CHECK(engine.mmu_read(va_for(10), 8, va_for(10), &v));
    CHECK(!engine.mmu_write(va_for(10), 8, va_for(10), 1ULL));
    CHECK(engine.mmu_translate_fetch(va_for(10), &pa, &fsc));
    CHECK(pa == data_pa);

    /* idx 12 (0x9: GL=R, EL=RX -> execute-only in unguarded EL): read FAULT, exec OK. */
    CHECK(!engine.mmu_read(va_for(12), 8, va_for(12), &v));
    CHECK(engine.mmu_translate_fetch(va_for(12), &pa, &fsc));
    CHECK(pa == data_pa);

    /* idx 14 (0x7: GL=RX, EL=RW -> no R/W in EL): read FAULT, write FAULT, exec GXF_ABORT. */
    CHECK(!engine.mmu_read(va_for(14), 8, va_for(14), &v));
    CHECK(!engine.mmu_write(va_for(14), 8, va_for(14), 1ULL));
    CHECK(!engine.mmu_translate_fetch(va_for(14), &pa, &fsc));
    CHECK((fsc & 0x3fu) == 0x0fu);
    CHECK((fsc & (1u << 16)) != 0u);

    /* --- Enter guarded GL1 via in-band GENTER and re-check permissions --- */
    CHECK(engine.sysreg_write(0xc080, 0ULL)); /* MMU off to run one GENTER step */
    CHECK(engine.sysreg_write(0xf7c1u, gl1_entry_pa));
    f.w32(genter_pa, genter_insn(0));
    f.regs.pc = genter_pa;
    std::string err;
    CHECK(engine.step_one(&err) == 0);
    CHECK(engine.guarded());
    CHECK(engine.sysreg_write(0xc080, 1ULL)); /* MMU back on in guarded mode */

    /* idx 0 (GL=RX): read OK, write FAULT, exec OK! */
    CHECK(engine.mmu_read(va_for(0), 8, va_for(0), &v));
    CHECK(!engine.mmu_write(va_for(0), 8, va_for(0), 1ULL));
    CHECK(engine.mmu_translate_fetch(va_for(0), &pa, &fsc));
    CHECK(pa == data_pa);

    /* idx 1 (GL=RW): read OK, write OK, exec FAULT! */
    CHECK(engine.mmu_read(va_for(1), 8, va_for(1), &v));
    CHECK(engine.mmu_write(va_for(1), 8, va_for(1), 0xfeedfaceULL));
    CHECK(f.r64(data_pa) == 0xfeedfaceULL);
    CHECK(!engine.mmu_translate_fetch(va_for(1), &pa, &fsc));
    CHECK(fsc == 0x0fu);

    /* idx 3 (GL=R): read OK, write FAULT, exec FAULT! */
    CHECK(engine.mmu_read(va_for(3), 8, va_for(3), &v));
    CHECK(!engine.mmu_write(va_for(3), 8, va_for(3), 1ULL));
    CHECK(!engine.mmu_translate_fetch(va_for(3), &pa, &fsc));
    CHECK(fsc == 0x0fu);

    /* idx 14 (GL=RX): read OK, exec OK! */
    CHECK(engine.mmu_read(va_for(14), 8, va_for(14), &v));
    CHECK(engine.mmu_translate_fetch(va_for(14), &pa, &fsc));
    CHECK(pa == data_pa);
}

/* --------------------------------------------------------------------------
 * 5. SPRR EL0 table (S3_6_C15_C1_5) used when executing at EL0.
 * -------------------------------------------------------------------------- */
void test_sprr_el0_table()
{
    Fixture f;
    const uint64_t l1 = kRamBase + 0x10000;
    const uint64_t l2 = kRamBase + 0x14000;
    const uint64_t l3 = kRamBase + 0x18000;
    const uint64_t scratch_pc = kRamBase + 0x20000;
    const uint64_t data_pa = kRamBase + 0x24000;
    const uint64_t va_ro = 0x40000000ULL;
    const uint64_t va_rw = 0x40004000ULL;
    const uint64_t va_rx = 0x40008000ULL;
    const uint64_t va_no = 0x4000c000ULL;

    /* EL0 table (C1_5): idx 0 = 0 (none), idx 1 = 2 (EL0=R), idx 2 = 3 (EL0=RW),
     * idx 3 = 1 (EL0=RX).  EL1 table (C1_6) deliberately all zeros to prove C1_5 is read. */
    const uint64_t kEl0Table = (2ULL << 4) | (3ULL << 8) | (1ULL << 12);

    f.map16k(l1, l2, l3, va_no, make_sprr_pte(data_pa, 0));
    f.map16k(l1, l2, l3, va_ro, make_sprr_pte(data_pa, 1));
    f.map16k(l1, l2, l3, va_rw, make_sprr_pte(data_pa, 2));
    f.map16k(l1, l2, l3, va_rx, make_sprr_pte(data_pa, 3));
    f.w64(data_pa, 0x0102030405060708ULL);

    P2Engine engine(&f.ops, &f.regs);
    setup_sprr(f, engine, scratch_pc, kEl0Table, 0ULL, 0ULL, 0ULL);
    CHECK(engine.sysreg_write(0xc102, kTcr16K47));
    CHECK(engine.sysreg_write(0xc100, l1));
    CHECK(engine.sysreg_write(0xc080, 1ULL));

    /* Drop to EL0 via ERET (SPSR_EL1 = 0 -> EL0t). */
    const uint64_t eret_pa = kRamBase + 0x30000;
    f.map16k(l1, l2, l3, eret_pa, make_sprr_pte(eret_pa, 3));
    auto enter_el0 = [&]() {
        CHECK(engine.sysreg_write(0xc080, 0ULL));
        CHECK(engine.sysreg_write(0xc200, 0ULL));  /* SPSR_EL1 = EL0t */
        CHECK(engine.sysreg_write(0xc201, va_rx)); /* ELR_EL1 */
        f.w32(eret_pa, 0xd69f03e0u);               /* eret */
        f.regs.pc = eret_pa;
        std::string err;
        CHECK(engine.step_one(&err) == 0);
        CHECK((engine.pstate() & 0xcu) == 0u); /* now at EL0 */
        CHECK(engine.sysreg_write(0xc080, 1ULL));
    };

    enter_el0();
    uint64_t v = 0;
    uint64_t pa = 0;
    uint32_t fsc = 0;
    /* Check allowed EL0 accesses first (faulting accesses deliver an exception to EL1). */
    CHECK(engine.mmu_read(va_ro, 8, va_rx, &v));
    CHECK(v == 0x0102030405060708ULL);
    CHECK(engine.mmu_write(va_rw, 8, va_rx, 0x55667788ULL));
    CHECK(f.r64(data_pa) == 0x55667788ULL);
    CHECK(!engine.mmu_translate_fetch(va_rw, &pa, &fsc));
    CHECK(engine.mmu_translate_fetch(va_rx, &pa, &fsc));
    CHECK(pa == data_pa);
    /* Denied EL0 read/write must fault at EL0. */
    CHECK(!engine.mmu_read(va_no, 8, va_rx, &v));
    enter_el0();
    CHECK(!engine.mmu_write(va_ro, 8, va_rx, 0x99ULL));
}

/* --------------------------------------------------------------------------
 * 6. Full execution GXF_ABORT delivery: unguarded EL1 branches into a GL1-only
 *    page (idx 0, attr=0x6) -> enters guarded world at GXF_ABORT_EL1 with
 *    ELR_GL11, SPSR_GL11, ESR (EC=0x21, IFSC=0x0f), FAR, SP_GL11, GXF_STATUS|=1.
 *    Tested in interpreter mode (P2Engine::run) AND JIT mode (LibXlt::run).
 * -------------------------------------------------------------------------- */
void test_gxf_abort_delivery_interp_and_jit()
{
    const uint64_t kEl1Table = 0x2020a52a302abae6ULL;
    const uint64_t va_el1 = 0xfffffe001a000000ULL;
    const uint64_t va_gl1_code = 0xfffffe001a004000ULL;
    const uint64_t va_gxf_abort = 0xfffffe001a008000ULL;
    const uint64_t va_vbar = 0xfffffe001a00c000ULL;
    const uint64_t kSpEl1 = 0xfffffe001a040000ULL;
    const uint64_t kSpGl1 = 0xfffffe001a080000ULL;

    /* --- 6a. Interpreter path (P2Engine::run) --- */
    {
        Fixture f;
        const uint64_t l1 = kRamBase + 0x10000;
        const uint64_t l2 = kRamBase + 0x14000;
        const uint64_t l3 = kRamBase + 0x18000;
        const uint64_t scratch_pc = kRamBase + 0x1c000;
        const uint64_t pa_el1 = kRamBase + 0x20000;
        const uint64_t pa_gl1 = kRamBase + 0x24000;
        const uint64_t pa_abort = kRamBase + 0x28000;
        const uint64_t pa_vbar = kRamBase + 0x2c000;

        f.map16k(l1, l2, l3, va_el1, make_sprr_pte(pa_el1, 10));      /* EL1=RX, GL1=RX */
        f.map16k(l1, l2, l3, va_gl1_code, make_sprr_pte(pa_gl1, 0));  /* EL1=R,  GL1=RX */
        f.map16k(l1, l2, l3, va_gxf_abort, make_sprr_pte(pa_abort, 0));
        f.map16k(l1, l2, l3, va_vbar, make_sprr_pte(pa_vbar, 10));

        /* EL1 code: branch to va_gl1_code (must trigger GXF_ABORT, never execute pa_gl1). */
        uint64_t p = f.emit_mov64(pa_el1, 1, va_gl1_code);
        f.w32(p, br_insn(1));

        /* GL1 target: marker 0xbad0 (must NOT run when branched from unguarded EL1). */
        f.w32(pa_gl1 + 0, movz64(20, 0xbad0u));
        f.w32(pa_gl1 + 4, kHlt0);

        /* VBAR+0x200 (normal sync vector): marker 0xbad1 (must NOT run). */
        f.w32(pa_vbar + 0x200, movz64(20, 0xbad1u));
        f.w32(pa_vbar + 0x204, kHlt0);

        /* GXF_ABORT handler (GL1): capture SP into x21, mark x20=0xabcd, halt. */
        f.w32(pa_abort + 0, 0x910003f5u); /* add x21, sp, #0 */
        f.w32(pa_abort + 4, movz64(20, 0xabcdu));
        f.w32(pa_abort + 8, kHlt0);

        P2Engine engine(&f.ops, &f.regs);
        setup_sprr(f, engine, scratch_pc, 0ULL, kEl1Table, va_gxf_abort, kSpGl1);
        CHECK(engine.sysreg_write(0xc102, kTcr16K47));
        CHECK(engine.sysreg_write(0xc101, l1));
        CHECK(engine.sysreg_write(0xc600, va_vbar));
        CHECK(engine.sysreg_write(0xc080, 1ULL));

        f.regs.pc = va_el1;
        f.regs.sp = kSpEl1;
        uint64_t executed = 0;
        std::string err;
        CHECK(engine.run(32, &executed, &err) == 0);
        CHECK(err.empty());
        CHECK(f.regs.halted != 0);
        CHECK(f.regs.x[20] == 0xabcdu);
        CHECK(f.regs.x[21] == kSpGl1);
        CHECK(engine.guarded());

        /* Verify architectural GXF_ABORT state. */
        uint64_t esr = 0, far = 0;
        CHECK(engine.sysreg_read(0xc290, &esr));
        CHECK(engine.sysreg_read(0xc300, &far));
        CHECK(esr == ((0x21ULL << 26) | (1ULL << 25) | 0x0fULL));
        CHECK(far == va_gl1_code);

        /* Check GL1 bank registers via HVC read (MMU off). */
        CHECK(engine.sysreg_write(0xc080, 0ULL));
        CHECK((read_vreg_via_hvc(f, engine, scratch_pc, 2) & 1ULL) == 1ULL); /* GXF_STATUS */
        CHECK((read_vreg_via_hvc(f, engine, scratch_pc, 9) & 1ULL) == 0ULL); /* ASPSR_GL11 */
        CHECK(read_vreg_via_hvc(f, engine, scratch_pc, 15) == va_gl1_code);  /* ELR_GL11 */
        CHECK(read_vreg_via_hvc(f, engine, scratch_pc, 14) == esr);          /* ESR_GL11 */
        CHECK(read_vreg_via_hvc(f, engine, scratch_pc, 16) == va_gl1_code);  /* FAR_GL11 */
    }

    /* --- 6b. JIT path (LibXlt::run with XLT_JIT_MMU=1) --- */
    {
        Fixture f;
        const uint64_t l1 = kRamBase + 0x10000;
        const uint64_t l2 = kRamBase + 0x14000;
        const uint64_t l3 = kRamBase + 0x18000;
        const uint64_t l1_0 = kRamBase + 0x50000;
        const uint64_t l2_0 = kRamBase + 0x54000;
        const uint64_t l3_0 = kRamBase + 0x58000;
        const uint64_t boot_pa = kRamBase + 0x40000;
        const uint64_t pa_el1 = kRamBase + 0x20000;
        const uint64_t pa_gl1 = kRamBase + 0x24000;
        const uint64_t pa_abort = kRamBase + 0x28000;

        f.map16k(l1_0, l2_0, l3_0, boot_pa, make_sprr_pte(boot_pa, 10));
        f.map16k(l1, l2, l3, va_el1, make_sprr_pte(pa_el1, 10));
        f.map16k(l1, l2, l3, va_gl1_code, make_sprr_pte(pa_gl1, 0));
        f.map16k(l1, l2, l3, va_gxf_abort, make_sprr_pte(pa_abort, 0));

        /* Bootstrap: configure SPRR + GXF_ABORT_EL1 + SP_GL11 + MMU, jump to va_el1. */
        uint64_t p = boot_pa;
        p = f.emit_mov64(p, 5, kEl1Table);
        f.w32(p, hvc_vreg_write(0, 5)); /* C1_5: EL0 permission table */
        p += 4;
        f.w32(p, hvc_vreg_write(6, 5)); /* C1_6: EL1 permission table */
        p += 4;
        p = f.emit_mov64(p, 5, va_gxf_abort);
        f.w32(p, hvc_vreg_write(4, 5));
        p += 4;
        p = f.emit_mov64(p, 5, kSpGl1);
        f.w32(p, hvc_vreg_write(10, 5));
        p += 4;
        p = f.emit_mov64(p, 5, 1ULL);
        f.w32(p, hvc_vreg_write(7, 5)); /* SPRR_CONFIG_EL1 = 1 */
        p += 4;
        p = f.emit_mov64(p, 5, kTcr16K47);
        f.w32(p, 0xd5182045u); /* msr tcr_el1, x5 */
        p += 4;
        p = f.emit_mov64(p, 5, l1_0);
        f.w32(p, 0xd5182005u); /* msr ttbr0_el1, x5 */
        p += 4;
        p = f.emit_mov64(p, 5, l1);
        f.w32(p, 0xd5182025u); /* msr ttbr1_el1, x5 */
        p += 4;
        p = f.emit_mov64(p, 5, 1ULL);
        f.w32(p, 0xd5181005u); /* msr sctlr_el1, x5 */
        p += 4;
        f.w32(p, isb_sy());
        p += 4;
        p = f.emit_mov64(p, 4, va_el1);
        f.w32(p, br_insn(4));

        /* EL1 code: branch to va_gl1_code. */
        uint64_t q = f.emit_mov64(pa_el1, 1, va_gl1_code);
        f.w32(q, br_insn(1));

        /* GL1 target: must NOT execute from unguarded EL1. */
        f.w32(pa_gl1 + 0, movz64(20, 0xbad0u));
        f.w32(pa_gl1 + 4, kHlt0);

        /* GXF_ABORT handler: record SP in x21, mark x20=0x7777, GEXIT back?
         * Keep it minimal: verify handler ran in guarded mode and halt. */
        f.w32(pa_abort + 0, 0x910003f5u); /* add x21, sp, #0 */
        f.w32(pa_abort + 4, movz64(20, 0x7777u));
        f.w32(pa_abort + 8, kHlt0);

        setenv("XLT_JIT_MMU", "1", 1);
        LibXlt xlt(f.ops);
        std::string err;
        CHECK(xlt.init(&err));
        f.regs.pc = boot_pa;
        f.regs.sp = kSpEl1;
        Stats stats{};
        CHECK(xlt.run(&f.regs, 200, false, &stats, &err) == 0);
        if (!err.empty())
            std::fprintf(stderr, "jit gxf_abort test err: %s\n", err.c_str());
        CHECK(f.regs.halted != 0);
        CHECK(f.regs.x[20] == 0x7777u);
        CHECK(f.regs.x[21] == kSpGl1);
        (void)gexit_insn;
    }
}

/* --------------------------------------------------------------------------
 * 7. Per-EL SPRR SoftTLB epoch slots: ping-ponging EL1 SPRR_PERM_EL1 reuses
 *    its SoftTLB slot with zero flushes/PTWs, keeps EL0 epochs untouched,
 *    enforces permission isolation between slots, and real TLBI resets all.
 * -------------------------------------------------------------------------- */
void test_sprr_epoch_slots_and_el_isolation()
{
    Fixture f;
    JitTlbState st{};
    const uint64_t l1 = kRamBase + 0x10000;
    const uint64_t l2 = kRamBase + 0x14000;
    const uint64_t l3 = kRamBase + 0x18000;
    const uint64_t pa_data = kRamBase + 0x20000;
    const uint64_t va_data = 0xfffffe001a004000ULL;
    const uint64_t scratch_pc = kRamBase + 0x1000;

    /* idx 2: permA = 0x...a.. (RO for EL1), permB = 0x...b.. (RW for EL1). */
    const uint64_t kEl1PermA = 0x2020a52a302abae6ULL;
    const uint64_t kEl1PermB = 0x2020a52a302abbe6ULL;
    const uint64_t kEl0PermA = 0x2010002030100000ULL;
    const uint64_t kEl0PermB = 0x2010003030100000ULL;

    f.map16k(l1, l2, l3, va_data, make_sprr_pte(pa_data, 2));
    f.w64(pa_data, 0x123456789abcdef0ULL);

    P2Engine engine(&f.ops, &f.regs, &st);
    setup_sprr(f, engine, scratch_pc, kEl0PermA, kEl1PermA, 0ULL, 0ULL);
    CHECK(engine.sysreg_write(0xc102, kTcr16K47));
    CHECK(engine.sysreg_write(0xc101, l1));
    CHECK(engine.sysreg_write(0xc080, 1ULL));

    uint64_t v = 0;
    CHECK(engine.mmu_read(va_data, 8, va_data, &v));
    CHECK(v == 0x123456789abcdef0ULL);
    CHECK(!engine.mmu_write(va_data, 8, va_data, 0x55ULL)); /* RO under permA */

    const uint64_t ep_el1_a = st.tlb_epoch_hi;
    const uint64_t ep_el0_a = st.tlb_epoch_el0;
    const uint64_t flushes0 = st.tlb_flushes;
    const uint64_t ptw0 = st.ptw_walks;

    /* Switch EL1 SPRR A -> B via MSR S3_6_C15_C1_6 (enc 0xf78e). */
    CHECK(engine.sysreg_write(0xf78e, kEl1PermB));
    const uint64_t ep_el1_b = st.tlb_epoch_hi;
    CHECK(ep_el1_b != ep_el1_a);           /* distinct slot prevents stale permA hit */
    CHECK(st.tlb_epoch_el0 == ep_el0_a);   /* EL0 completely unaffected */
    CHECK(st.tlb_flushes == flushes0);     /* zero SoftTLB epoch flush */
    CHECK(engine.mmu_write(va_data, 8, va_data, 0xfeedfaceULL)); /* RW under permB */
    CHECK(st.ptw_walks == ptw0);           /* P2 raw-PTE tlb[] hit: zero PTW! */

    /* Switch EL1 SPRR B -> A: restores exact slot A with zero flushes and zero PTW. */
    CHECK(engine.sysreg_write(0xf78e, kEl1PermA));
    CHECK(st.tlb_epoch_hi == ep_el1_a);
    CHECK(st.tlb_flushes == flushes0);
    CHECK(!engine.mmu_write(va_data, 8, va_data, 0xdeadbeefULL)); /* RO enforced again */
    CHECK(engine.mmu_read(va_data, 8, va_data, &v));
    CHECK(v == 0xfeedfaceULL);

    /* Switch EL0 SPRR via MSR S3_6_C15_C1_5 (enc 0xf78d): EL1 epoch untouched! */
    CHECK(engine.sysreg_write(0xf78d, kEl0PermB));
    CHECK(st.tlb_epoch_hi == ep_el1_a);
    CHECK(st.tlb_epoch_el0 != ep_el0_a);
    CHECK(engine.sysreg_write(0xf78d, kEl0PermA));
    CHECK(st.tlb_epoch_el0 == ep_el0_a);

    /* Real TLBI VMALLE1 advances base epoch so neither old slot A nor B can match. */
    engine.tlbi_op(0xd508871fu); /* TLBI VMALLE1 */
    CHECK(st.tlb_epoch_hi != ep_el1_a);
    CHECK(st.tlb_epoch_hi != ep_el1_b);
    CHECK(engine.sysreg_write(0xf78e, kEl1PermB));
    CHECK(st.tlb_epoch_hi != ep_el1_b);
}

} // namespace

int main()
{
    test_tlbi_vae1_16k_ttbr1_all_four_subslots();
    test_tlbi_vaae1_and_vale1is_16k_ttbr1();
    test_tlbi_vae1_invalidates_jit_direct_edge();
    test_sprr_el1_and_gl1_permissions();
    test_sprr_el0_table();
    test_gxf_abort_delivery_interp_and_jit();
    test_sprr_epoch_slots_and_el_isolation();

    if (g_failures != 0) {
        std::fprintf(stderr, "p2_tlbi_sprr_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_tlbi_sprr_test: %d checks passed\n", g_checks);
    return 0;
}
