/*
 * jit_mmu_test.cpp — P3.1 JIT-MMU safety-net unit tests.
 *
 * Exercises under XLT_JIT_MMU=1:
 *  1) Precise Data Abort handoff (RO write & unmapped read): verifies ELR_EL1, ESR_EL1,
 *     FAR_EL1, SPSR_EL1.NZCV, SP, and mid-block GPRs flushed through exit_bb before P2's
 *     take_exception(), plus ERET via kStepInP2.
 *  2) DC ZVA 64-byte aligned zeroing store in both flat JIT and MMU-JIT, plus RO-page fault.
 *  3) Single-step / fault handoff without host_fatal for AT S1E1R, SVC, undefined encoding
 *     (0xe7ffdeff -> EC=0x00), and misaligned LSE LDADD (DFSC=0x21).
 *  4) Intra-page backward-edge IRQ budget + gic_active decoupling: a tight spin loop in JIT
 *     yields back to the dispatcher so a pending timer IRQ (PPI 30) is delivered at +0x280.
 *  5) Default-off regression guard: with XLT_JIT_MMU unset, MMU-on stays on P2 (HEAD behaviour).
 */
#include "code_cache.h"
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

using namespace xlt;

namespace
{

int g_checks = 0;
int g_failures = 0;
int g_fatal_hits = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
uint64_t g_host_writes = 0;
void dummy_write(void *, uint64_t, uint64_t value, unsigned)
{
    g_host_writes++;
    (void)value;
}
void test_semihost(void *, CpuRegs *regs)
{
    regs->halted = 1;
    regs->exit_code = regs->x[0];
}
[[noreturn]] void test_fatal(void *, const char *msg, int code)
{
    g_fatal_hits++;
    std::fprintf(stderr, "UNEXPECTED FATAL (%d): %s\n", code, msg);
    std::exit(code != 0 ? code : 70);
}

/* Tiny AArch64 encoder helpers for self-contained guest programs. */
constexpr uint32_t kInsnNop = 0xd503201fu;
constexpr uint32_t kInsnRet = 0xd65f03c0u;
constexpr uint32_t kInsnEret = 0xd69f03e0u;
constexpr uint32_t kInsnIsb = 0xd5033fdfu;
constexpr uint32_t kInsnDsbSy = 0xd5033f9fu;
constexpr uint32_t kInsnTlbiVmalle1 = 0xd508871fu;
constexpr uint32_t kInsnIcIallu = 0xd508751fu;
constexpr uint32_t kInsnHlt0 = 0xd4400000u;
constexpr uint32_t kInsnHltSemi = 0xd45e0000u; /* hlt #0xf000 */
constexpr uint32_t kInsnUdfApple = 0xe7ffdeffu;

uint32_t enc_b(int32_t insn_offset)
{
    return 0x14000000u | (static_cast<uint32_t>(insn_offset) & 0x03ffffffu);
}
uint32_t enc_blr(uint32_t rn)
{
    return 0xd63f0000u | ((rn & 31u) << 5);
}
uint32_t enc_ldr_lit64(uint32_t rt, int32_t insn_offset)
{
    return 0x58000000u | ((static_cast<uint32_t>(insn_offset) & 0x7ffffu) << 5) | (rt & 31u);
}
uint32_t enc_str_uoff32_reg(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xb9000000u | (((byte_off / 4u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_add_reg64(uint32_t rd, uint32_t rn, uint32_t rm)
{
    return 0x8b000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_sub_imm_s(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0xf1000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_cbnz64(uint32_t rt, int32_t insn_offset)
{
    uint32_t imm19 = static_cast<uint32_t>(insn_offset) & 0x7ffffu;
    return 0xb5000000u | (imm19 << 5) | (rt & 31u);
}

uint32_t enc_movz(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xf2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_add_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0x91000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_sub_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0xd1000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_adds_xzr_xzr_xzr()
{
    /* adds xzr, xzr, xzr (shifted register: Rn=31 is XZR) -> Z=1, N=C=V=0 (0x40000000) */
    return 0xab1f03ffu;
}
uint32_t enc_str_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_ldr_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_str_uoff32(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xb9000000u | (((byte_off / 4u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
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
uint32_t enc_svc(uint16_t imm16)
{
    return 0xd4000001u | (static_cast<uint32_t>(imm16) << 5);
}
uint32_t enc_dc_zva(uint32_t rt)
{
    return 0xd50b7420u | (rt & 31u);
}
uint32_t enc_at_s1e1r(uint32_t rt)
{
    /* SYS #0, c7, c8, #0, Xt -> AT S1E1R */
    return 0xd5087800u | (rt & 31u);
}
uint32_t enc_ldadd64(uint32_t rs, uint32_t rn, uint32_t rt)
{
    /* LDADD Xs, Xt, [Xn]: 0xf8200000 | (rs<<16) | (rn<<5) | rt */
    return 0xf8200000u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_cbz64(uint32_t rt, int32_t insn_offset)
{
    uint32_t imm19 = static_cast<uint32_t>(insn_offset) & 0x7ffffu;
    return 0xb4000000u | (imm19 << 5) | (rt & 31u);
}
uint32_t enc_msr_daifclr(uint32_t imm4)
{
    return 0xd50340ffu | ((imm4 & 0xfu) << 8);
}
uint32_t enc_msr_pan(uint32_t imm1)
{
    /* MSR PAN, #imm: 0xd500409f | ((imm1 & 1) << 8) */
    return 0xd500409fu | ((imm1 & 1u) << 8);
}
uint32_t enc_ldxr64(uint32_t rt, uint32_t rn)
{
    /* LDXR Xt, [Xn]: 0xc85f7c00 | (rn << 5) | rt */
    return 0xc85f7c00u | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_stxr64(uint32_t rs, uint32_t rt, uint32_t rn)
{
    /* STXR Ws, Xt, [Xn]: 0xc8007c00 | (rs << 16) | (rn << 5) | rt */
    return 0xc8007c00u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u);
}

void emit_mov64(std::vector<uint32_t> &code, uint32_t rd, uint64_t val)
{
    code.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}

struct GuestFixture {
    static constexpr uint64_t kBase = 0x40000000ULL;
    static constexpr uint64_t kSize = 8ULL << 20; /* 8 MiB */

    /* Layout inside RAM:
     *  0x40001000 : main code
     *  0x40008000 : VBAR_EL1 (2 KiB aligned; +0x200 sync EL1h, +0x280 IRQ EL1h)
     *  0x40010000 : L1 table (4 KiB)
     *  0x40011000 : L2 table (4 KiB)
     *  0x40012000 : L3 table for 0x40000000..0x401fffff (512 * 4 KiB = 2 MiB)
     *  0x40020000 : RW data / log page
     *  0x40021000 : RO data page (AP[2]=1)
     *  0x40022000 : unmapped page (L3 entry = 0)
     *  0x40030000 : stack top
     */
    static constexpr uint64_t kCodeAddr = kBase + 0x1000ULL;
    static constexpr uint64_t kVbarAddr = kBase + 0x8000ULL;
    static constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
    static constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
    static constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
    static constexpr uint64_t kRwPage = kBase + 0x20000ULL;
    static constexpr uint64_t kRoPage = kBase + 0x21000ULL;
    static constexpr uint64_t kUnmappedPage = kBase + 0x22000ULL;
    static constexpr uint64_t kStackTop = kBase + 0x30000ULL;

    std::vector<uint8_t> ram;
    HostOps ops{};

    GuestFixture() : ram(kSize, 0)
    {
        ops.ram = ram.data();
        ops.ram_base = kBase;
        ops.ram_size = kSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.semihost = test_semihost;
        ops.fatal = test_fatal;
        setup_tables();
    }

    void write_u64(uint64_t addr, uint64_t v)
    {
        std::memcpy(ram.data() + (addr - kBase), &v, 8);
    }
    uint64_t read_u64(uint64_t addr) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram.data() + (addr - kBase), 8);
        return v;
    }
    void write_code(uint64_t addr, const std::vector<uint32_t> &insns)
    {
        for (size_t i = 0; i < insns.size(); i++) {
            uint32_t w = insns[i];
            std::memcpy(ram.data() + (addr - kBase) + i * 4, &w, 4);
        }
    }

    void setup_tables()
    {
        /* 39-bit VA (T0SZ=25, start level 1), 4 KiB granule. */
        /* L1[0] = 1 GiB device block 0x00000000 (GIC/UART). */
        write_u64(kL1Addr + 0 * 8, 0x00000000ULL | (1ULL << 10) | (1ULL << 2) | 1ULL);
        /* L1[1] -> L2 (covers 0x40000000..0x7fffffff). */
        write_u64(kL1Addr + 1 * 8, kL2Addr | 3ULL);
        /* L2[0] -> L3 (covers 0x40000000..0x401fffff). */
        write_u64(kL2Addr + 0 * 8, kL3Addr | 3ULL);
        /* Map all 512 L3 pages RW+AF+SH_INNER, except kRoPage (AP[2]=1) and kUnmappedPage (0). */
        for (uint64_t i = 0; i < 512; i++) {
            uint64_t pa = kBase + i * 0x1000ULL;
            uint64_t desc = pa | (1ULL << 10) | (3ULL << 8) | 3ULL; /* AF|ISH|PAGE */
            if (pa == kRoPage)
                desc |= (1ULL << 7); /* AP[2]=1 -> RO */
            if (pa == kUnmappedPage)
                desc = 0; /* unmapped -> L3 translation fault */
            write_u64(kL3Addr + i * 8, desc);
        }
    }

    /* Emit EL1 MMU-enable prologue: sets VBAR, MAIR, TCR (T0SZ=25), TTBR0, SCTLR.M=1, ISB. */
    void emit_enable_mmu(std::vector<uint32_t> &c)
    {
        emit_mov64(c, 20, kVbarAddr);
        c.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
        emit_mov64(c, 20, 0x00000000000000ffULL);
        c.push_back(enc_msr(1, 0, 10, 2, 0, 20)); /* MAIR_EL1 */
        emit_mov64(c, 20, 25ULL);                 /* T0SZ=25, TG0=4K */
        c.push_back(enc_msr(1, 0, 2, 0, 2, 20));  /* TCR_EL1 */
        emit_mov64(c, 20, kL1Addr);
        c.push_back(enc_msr(1, 0, 2, 0, 0, 20));  /* TTBR0_EL1 */
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        c.push_back(enc_mrs(1, 0, 1, 0, 0, 20));  /* MRS x20, SCTLR_EL1 */
        emit_mov64(c, 21, 1ULL);
        c.push_back(0xaa150294u);                 /* orr x20, x20, x21 */
        c.push_back(enc_msr(1, 0, 1, 0, 0, 20));  /* SCTLR_EL1.M = 1 */
        c.push_back(kInsnIsb);
    }

    /* Standard sync handler at VBAR+0x200: records {esr, far, elr, spsr, sp, x1, x2} into
     * [kRwPage + slot*64], increments slot counter at [kRwPage + 0xf00], advances ELR+=4, ERET. */
    void install_sync_handler()
    {
        std::vector<uint32_t> h;
        emit_mov64(h, 24, kRwPage);
        h.push_back(enc_ldr_uoff64(25, 24, 0xf00));      /* x25 = count */
        h.push_back(0xd37ae73au);                        /* lsl x26, x25, #6 (count*64) */
        h.push_back(0x8b1a031au);                        /* add x26, x24, x26 */
        h.push_back(enc_mrs(1, 0, 5, 2, 0, 27));         /* ESR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 0));
        h.push_back(enc_mrs(1, 0, 6, 0, 0, 27));         /* FAR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 8));
        h.push_back(enc_mrs(1, 0, 4, 0, 1, 27));         /* ELR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 16));
        h.push_back(enc_add_imm(28, 27, 4));
        h.push_back(enc_msr(1, 0, 4, 0, 1, 28));         /* ELR_EL1 = ELR + 4 */
        h.push_back(enc_mrs(1, 0, 4, 0, 0, 27));         /* SPSR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 24));
        h.push_back(enc_add_imm(27, 31, 0));             /* x27 = SP */
        h.push_back(enc_str_uoff64(27, 26, 32));
        h.push_back(enc_str_uoff64(1, 26, 40));          /* x1 */
        h.push_back(enc_str_uoff64(2, 26, 48));          /* x2 */
        h.push_back(enc_add_imm(25, 25, 1));
        h.push_back(enc_str_uoff64(25, 24, 0xf00));
        h.push_back(kInsnEret);
        write_code(kVbarAddr + 0x200ULL, h);
    }

    int run(CpuRegs *regs, Stats *stats, std::string *err, CodeCacheStats *cstats = nullptr,
            uint64_t max_insns = 500000, uint64_t *wall_ns_out = nullptr,
            uint64_t *opt_jit_ns_out = nullptr)
    {
        regs->pc = kCodeAddr;
        regs->sp = kStackTop;
        regs->halted = 0;
        LibXlt lib(ops);
        if (!lib.init(err))
            return -1;
        const int rc = lib.run(regs, max_insns, false, stats, err);
        if (cstats != nullptr)
            *cstats = lib.cache_stats();
        if (wall_ns_out != nullptr)
            *wall_ns_out = lib.wall_ns();
        if (opt_jit_ns_out != nullptr)
            *opt_jit_ns_out = lib.opt_jit_ns();
        return rc;
    }
};

void test_fault_handoff_and_fallbacks()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");

    GuestFixture f;
    f.install_sync_handler();

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);

    /* Case A: mid-block register/SP/NZCV mutation followed by RO-page Data Abort. */
    emit_mov64(c, 1, 0x1122334455667788ULL);
    emit_mov64(c, 2, 0xaabbccddeeff0011ULL);
    emit_mov64(c, 3, GuestFixture::kRoPage + 0x10ULL);
    c.push_back(enc_sub_imm(31, 31, 0x40));  /* SP -= 0x40 inside the faulting JIT block */
    c.push_back(enc_adds_xzr_xzr_xzr());     /* NZCV = Z=1 (0x40000000) inside the block */
    const uint64_t pc_ro_store = GuestFixture::kCodeAddr + c.size() * 4;
    c.push_back(enc_str_uoff64(1, 3, 0));    /* Fault #0: RO write -> EC=0x25, ISS=0x4f */

    /* Case B: unmapped read Data Abort; destination x4 must stay untouched. */
    emit_mov64(c, 4, 0xdeadbeefcafebabeULL);
    emit_mov64(c, 5, GuestFixture::kUnmappedPage + 0x28ULL);
    const uint64_t pc_unmap_load = GuestFixture::kCodeAddr + c.size() * 4;
    c.push_back(enc_ldr_uoff64(4, 5, 0));    /* Fault #1: L3 trans fault -> EC=0x25, ISS=0x07 */

    /* Case C: AT S1E1R -> P2 single-step populates PAR_EL1 (saved to x6). */
    emit_mov64(c, 7, GuestFixture::kRwPage + 0x123ULL);
    c.push_back(enc_at_s1e1r(7));
    c.push_back(enc_mrs(1, 0, 7, 4, 0, 6));  /* MRS x6, PAR_EL1 */

    /* Case D: SVC #0x42 -> EC=0x15, ISS=0x42, ELR=pc+4. */
    const uint64_t pc_svc = GuestFixture::kCodeAddr + c.size() * 4;
    c.push_back(enc_svc(0x42));              /* Fault #2 (note handler adds +4 to ELR) */
    c.push_back(kInsnNop);                   /* skipped because handler advances ELR+=4 */

    /* Case E: Apple undefined sentinel 0xe7ffdeff -> EC=0x00, ELR=pc. */
    const uint64_t pc_udf = GuestFixture::kCodeAddr + c.size() * 4;
    c.push_back(kInsnUdfApple);              /* Fault #3 */

    /* Case F: misaligned 8-byte LSE LDADD -> DFSC=0x21, WnR=0, FAR=kRwPage+0x801. */
    emit_mov64(c, 8, GuestFixture::kRwPage + 0x801ULL);
    emit_mov64(c, 9, 1ULL);
    const uint64_t pc_lse_align = GuestFixture::kCodeAddr + c.size() * 4;
    c.push_back(enc_ldadd64(9, 8, 10));      /* Fault #4 */

    c.push_back(enc_movz(0, 0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_fault_handoff err: %s\n", err.c_str());
    CHECK(g_fatal_hits == 0);
    CHECK(stats.blocks_translated >= 4);
    CHECK(stats.blocks_executed >= 4);
    CHECK(f.read_u64(GuestFixture::kRwPage + 0xf00) == 5ULL);

    /* Fault #0: RO write */
    const uint64_t b0 = GuestFixture::kRwPage + 0 * 64;
    CHECK(f.read_u64(b0 + 0) == ((0x25ULL << 26) | (1ULL << 25) | 0x4fULL));
    CHECK(f.read_u64(b0 + 8) == GuestFixture::kRoPage + 0x10ULL);
    CHECK(f.read_u64(b0 + 16) == pc_ro_store);
    CHECK((f.read_u64(b0 + 24) & 0xf0000000ULL) == 0x40000000ULL);
    CHECK(f.read_u64(b0 + 32) == GuestFixture::kStackTop - 0x40ULL);
    CHECK(f.read_u64(b0 + 40) == 0x1122334455667788ULL);
    CHECK(f.read_u64(b0 + 48) == 0xaabbccddeeff0011ULL);
    CHECK(regs.sp == GuestFixture::kStackTop - 0x40ULL);

    /* Fault #1: unmapped read (x4 untouched) */
    const uint64_t b1 = GuestFixture::kRwPage + 1 * 64;
    CHECK(f.read_u64(b1 + 0) == ((0x25ULL << 26) | (1ULL << 25) | 0x07ULL));
    CHECK(f.read_u64(b1 + 8) == GuestFixture::kUnmappedPage + 0x28ULL);
    CHECK(f.read_u64(b1 + 16) == pc_unmap_load);
    CHECK(regs.x[4] == 0xdeadbeefcafebabeULL);

    /* Case C: AT S1E1R PAR_EL1 valid (F=0, PA=kRwPage) */
    CHECK((regs.x[6] & 1ULL) == 0);
    CHECK((regs.x[6] & 0x0000fffffffff000ULL) == GuestFixture::kRwPage);

    /* Fault #2: SVC #0x42 */
    const uint64_t b2 = GuestFixture::kRwPage + 2 * 64;
    CHECK(f.read_u64(b2 + 0) == ((0x15ULL << 26) | (1ULL << 25) | 0x42ULL));
    CHECK(f.read_u64(b2 + 16) == pc_svc + 4);

    /* Fault #3: undefined encoding 0xe7ffdeff */
    const uint64_t b3 = GuestFixture::kRwPage + 3 * 64;
    CHECK(f.read_u64(b3 + 0) == ((0x00ULL << 26) | (1ULL << 25)));
    CHECK(f.read_u64(b3 + 16) == pc_udf);

    /* Fault #4: misaligned LSE LDADD -> DFSC=0x21, WnR=0 */
    const uint64_t b4 = GuestFixture::kRwPage + 4 * 64;
    CHECK(f.read_u64(b4 + 0) == ((0x25ULL << 26) | (1ULL << 25) | 0x21ULL));
    CHECK(f.read_u64(b4 + 8) == GuestFixture::kRwPage + 0x801ULL);
    CHECK(f.read_u64(b4 + 16) == pc_lse_align);
}

void test_dc_zva()
{
    /* 1) Flat JIT (default mode, MMU off) */
    unsetenv("XLT_JIT_MMU");
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");
    {
        GuestFixture f;
        const uint64_t buf = GuestFixture::kRwPage + 0x400ULL;
        std::memset(f.ram.data() + (buf - GuestFixture::kBase), 0xa5, 128);
        std::vector<uint32_t> c;
        emit_mov64(c, 1, buf + 23); /* unaligned inside 64B line */
        c.push_back(enc_dc_zva(1));
        c.push_back(enc_movz(0, 0, 0));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats stats{};
        std::string err;
        CHECK(f.run(&regs, &stats, &err) == 0);
        bool zero_ok = true;
        for (size_t i = 0; i < 64; i++)
            zero_ok &= (f.ram[(buf - GuestFixture::kBase) + i] == 0);
        bool guard_ok = true;
        for (size_t i = 64; i < 128; i++)
            guard_ok &= (f.ram[(buf - GuestFixture::kBase) + i] == 0xa5);
        CHECK(zero_ok);
        CHECK(guard_ok);
    }

    /* 2) MMU-JIT: DC ZVA on RW page succeeds; DC ZVA on RO page faults cleanly to P2. */
    setenv("XLT_JIT_MMU", "1", 1);
    {
        GuestFixture f;
        f.install_sync_handler();
        const uint64_t buf = GuestFixture::kRwPage + 0x400ULL;
        std::memset(f.ram.data() + (buf - GuestFixture::kBase), 0x5a, 128);
        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 1, buf + 17);
        c.push_back(enc_dc_zva(1));
        emit_mov64(c, 2, GuestFixture::kRoPage + 0x40ULL + 9);
        const uint64_t pc_ro_zva = GuestFixture::kCodeAddr + c.size() * 4;
        c.push_back(enc_dc_zva(2)); /* Fault #0: RO write at kRoPage + 0x40 */
        c.push_back(enc_movz(0, 0, 0));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats stats{};
        std::string err;
        CHECK(f.run(&regs, &stats, &err) == 0);
        bool zero_ok = true;
        for (size_t i = 0; i < 64; i++)
            zero_ok &= (f.ram[(buf - GuestFixture::kBase) + i] == 0);
        bool guard_ok = true;
        for (size_t i = 64; i < 128; i++)
            guard_ok &= (f.ram[(buf - GuestFixture::kBase) + i] == 0x5a);
        CHECK(zero_ok);
        CHECK(guard_ok);
        CHECK(f.read_u64(GuestFixture::kRwPage + 0xf00) == 1ULL);
        CHECK(f.read_u64(GuestFixture::kRwPage + 0) == ((0x25ULL << 26) | (1ULL << 25) | 0x4fULL));
        CHECK(f.read_u64(GuestFixture::kRwPage + 8) == GuestFixture::kRoPage + 0x40ULL);
        CHECK(f.read_u64(GuestFixture::kRwPage + 16) == pc_ro_zva);
    }
}

void test_backward_loop_irq_budget_and_gic_decouple()
{
    setenv("XLT_JIT_MMU", "1", 1);
    unsetenv("XLT_P2_FORCE");

    GuestFixture f;
    /* IRQ handler at VBAR + 0x280: ack ICC_IAR1_EL1, disable CNTP_CTL_EL0, EOI, set x11=1, ERET. */
    {
        std::vector<uint32_t> ih;
        ih.push_back(enc_mrs(1, 0, 12, 12, 0, 22)); /* MRS x22, ICC_IAR1_EL1 */
        ih.push_back(enc_movz(23, 0, 0));
        ih.push_back(enc_msr(1, 3, 14, 2, 1, 23));  /* MSR CNTP_CTL_EL0, x23 (disable timer) */
        ih.push_back(enc_msr(1, 0, 12, 12, 1, 22)); /* MSR ICC_EOIR1_EL1, x22 */
        ih.push_back(enc_movz(11, 1, 0));           /* x11 = 1 (break spin loop) */
        ih.push_back(kInsnEret);
        f.write_code(GuestFixture::kVbarAddr + 0x280ULL, ih);
    }

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);

    /* Configure GICv3 distributor + redistributor (sets gic_active=true!) + PPI 30 (timer). */
    emit_mov64(c, 1, 0x08000000ULL);                /* GICD_CTLR */
    emit_mov64(c, 2, 0x52ULL);                      /* DS|ARE|EnableGrp1NS */
    c.push_back(enc_str_uoff32(2, 1, 0));
    emit_mov64(c, 1, 0x080b0080ULL);                /* GICR_IGROUPR0 */
    emit_mov64(c, 2, 1ULL << 30);
    c.push_back(enc_str_uoff32(2, 1, 0));
    emit_mov64(c, 1, 0x080b0100ULL);                /* GICR_ISENABLER0 */
    c.push_back(enc_str_uoff32(2, 1, 0));
    emit_mov64(c, 2, 0xffULL);
    c.push_back(enc_msr(1, 0, 4, 6, 0, 2));         /* ICC_PMR_EL1 = 0xff */
    emit_mov64(c, 2, 1ULL);
    c.push_back(enc_msr(1, 0, 12, 12, 7, 2));       /* ICC_IGRPEN1_EL1 = 1 */

    /* Arm physical timer ~20 ms in the future (1250000 ticks @ 62.5 MHz) so LLVM compiles
     * and enters the tight intra-page spin loop, executing >=4096 iterations before relying
     * on the backward-edge IRQ budget to exit back to the dispatcher and take PPI 30. */
    emit_mov64(c, 2, 1250000ULL);
    c.push_back(enc_msr(1, 3, 14, 2, 0, 2));        /* CNTP_TVAL_EL0 = 1250000 (~20 ms) */
    c.push_back(enc_movz(2, 1, 0));
    c.push_back(enc_msr(1, 3, 14, 2, 1, 2));        /* CNTP_CTL_EL0 = 1 */
    c.push_back(enc_movz(10, 0, 0));
    c.push_back(enc_movz(11, 0, 0));
    c.push_back(enc_msr_daifclr(2));                /* unmask IRQ (DAIF.I = 0) */

    /* Tight intra-page backward loop: without backward-edge budget this would spin forever. */
    c.push_back(enc_add_imm(10, 10, 1));            /* loop: x10++ */
    c.push_back(enc_cbz64(11, -1));                 /* cbz x11, loop */

    c.push_back(enc_movz(0, 0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_irq_budget err: %s\n", err.c_str());
    CHECK(regs.x[11] == 1ULL);
    CHECK(regs.x[10] >= 4096ULL);
    CHECK(stats.blocks_translated >= 3);
}

void test_default_on_and_opt_out()
{
    /* 1) Default (XLT_JIT_MMU unset): P3.2 enables JIT-MMU by default. */
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");
    {
        GuestFixture f;
        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        c.push_back(enc_movz(0, 42, 0));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats stats{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &stats, &err, &cs) == 0);
        CHECK(regs.exit_code == 42ULL);
        CHECK(cs.lookups > 0);
        CHECK(cs.live_modules > 0);
    }

    /* 2) Opt-out (XLT_JIT_MMU=0): post-MMU code stays on P2 (legacy behaviour). */
    setenv("XLT_JIT_MMU", "0", 1);
    {
        GuestFixture f;
        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        c.push_back(enc_movz(0, 42, 0));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats stats{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &stats, &err, &cs) == 0);
        CHECK(regs.exit_code == 42ULL);
        CHECK(stats.blocks_translated <= 5);
        CHECK(cs.lookups == 0);
    }
    unsetenv("XLT_JIT_MMU");
}

void test_cross_page_splitting()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");

    GuestFixture f;
    f.install_sync_handler();

    /* Non-contiguous physical pages mapped to adjacent virtual pages:
     *   VA_A = 0x40040000 -> PA_A = 0x40040000
     *   VA_B = 0x40041000 -> PA_B = 0x40050000 (non-contiguous!)
     *   VA_C = 0x40042000 -> unmapped (L3 = 0)
     *   VA_L0 = 0x40044000 -> PA_L0 = 0x40044000
     *   VA_L1 = 0x40045000 -> PA_L1 = 0x40055000 (non-contiguous, for straddling literal!) */
    const uint64_t va_a = GuestFixture::kBase + 0x40000ULL;
    const uint64_t va_b = GuestFixture::kBase + 0x41000ULL;
    const uint64_t pa_b = GuestFixture::kBase + 0x50000ULL;
    const uint64_t va_c = GuestFixture::kBase + 0x42000ULL;
    const uint64_t va_l0 = GuestFixture::kBase + 0x44000ULL;
    const uint64_t va_l1 = GuestFixture::kBase + 0x45000ULL;
    const uint64_t pa_l1 = GuestFixture::kBase + 0x55000ULL;

    f.write_u64(GuestFixture::kL3Addr + ((va_b - GuestFixture::kBase) >> 12) * 8,
                pa_b | (1ULL << 10) | (3ULL << 8) | 3ULL);
    f.write_u64(GuestFixture::kL3Addr + ((va_c - GuestFixture::kBase) >> 12) * 8, 0ULL);
    f.write_u64(GuestFixture::kL3Addr + ((va_l1 - GuestFixture::kBase) >> 12) * 8,
                pa_l1 | (1ULL << 10) | (3ULL << 8) | 3ULL);

    /* Literal in VA_B + 0x40 (physically at PA_B + 0x40). */
    f.write_u64(pa_b + 0x40ULL, 0x13572468ace0bdf1ULL);

    /* 8-byte literal straddling VA_L0 + 0xffc (lo32 in PA_L0) and VA_L1 + 0x000 (hi32 in PA_L1). */
    {
        uint32_t lo32 = 0x11223344u;
        uint32_t hi32 = 0x55667788u;
        std::memcpy(f.ram.data() + (va_l0 + 0xffcULL - GuestFixture::kBase), &lo32, 4);
        std::memcpy(f.ram.data() + (pa_l1 - GuestFixture::kBase), &hi32, 4);
    }

    /* Page A tail starting at VA_A + 0xff0:
     *   0xff0: ldr x2, [pc + 0x50] -> VA_B + 0x40 (cross-page literal!)
     *   0xff4: add x1, x1, #1
     *   0xff8: add x1, x1, #2
     *   0xffc: add x1, x1, #4 -> sequential fallthrough into VA_B + 0x000 (PA_B)! */
    {
        std::vector<uint32_t> pa_tail;
        pa_tail.push_back(enc_ldr_lit64(2, 0x50 / 4));
        pa_tail.push_back(enc_add_imm(1, 1, 1));
        pa_tail.push_back(enc_add_imm(1, 1, 2));
        pa_tail.push_back(enc_add_imm(1, 1, 4));
        f.write_code(va_a + 0xff0ULL, pa_tail);
    }

    /* Page B head at PA_B + 0x000 (mapped at VA_B + 0x000):
     *   0x000: add x1, x1, #8
     *   0x004: b VA_B + 0xff4 (jump to tail of page B) */
    {
        std::vector<uint32_t> pb_head;
        pb_head.push_back(enc_add_imm(1, 1, 8));
        pb_head.push_back(enc_b(static_cast<int32_t>((0xff4 - 0x004) / 4)));
        f.write_code(pa_b, pb_head);
    }

    /* Page B tail at PA_B + 0xff4 (mapped at VA_B + 0xff4):
     *   0xff4: ldr x4, [pc + 0x1c] -> VA_C + 0x10 (unmapped cross-page literal -> Data Abort #0!)
     *   0xff8: movz x12, #0
     *   0xffc: cbz x12, VA_L0 + 0xfec (taken cross-page branch; fallthrough VA_C is unmapped!) */
    const uint64_t pc_unmap_lit = va_b + 0xff4ULL;
    {
        std::vector<uint32_t> pb_tail;
        pb_tail.push_back(enc_ldr_lit64(4, 0x1c / 4));
        pb_tail.push_back(enc_movz(12, 0, 0));
        pb_tail.push_back(enc_cbz64(12, static_cast<int32_t>((va_l0 + 0xfecULL - (va_b + 0xffcULL)) / 4)));
        f.write_code(pa_b + 0xff4ULL, pb_tail);
    }

    /* Page L0 tail at VA_L0 + 0xfec:
     *   0xfec: ldr x3, [pc + 0x10] -> VA_L0 + 0xffc (straddles PA_L0 + PA_L1!)
     *   0xff0: ret (returns to main) */
    {
        std::vector<uint32_t> pl0_tail;
        pl0_tail.push_back(enc_ldr_lit64(3, 0x10 / 4));
        pl0_tail.push_back(kInsnRet);
        f.write_code(va_l0 + 0xfecULL, pl0_tail);
    }

    /* Main program: enable MMU, init x1=0, x4=sentinel, call VA_A + 0xff0, then halt. */
    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);
    c.push_back(enc_movz(1, 0, 0));
    emit_mov64(c, 4, 0xfeedface12345678ULL);
    emit_mov64(c, 15, va_a + 0xff0ULL);
    c.push_back(enc_blr(15));
    c.push_back(enc_movz(0, 0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    CodeCacheStats cs{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err, &cs);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_cross_page err: %s\n", err.c_str());
    CHECK(regs.x[1] == 15ULL);                        /* 1 + 2 + 4 (page A) + 8 (page B) */
    CHECK(regs.x[2] == 0x13572468ace0bdf1ULL);        /* cross-page literal from PA_B */
    CHECK(regs.x[3] == 0x5566778811223344ULL);        /* straddling literal PA_L0 + PA_L1 */
    CHECK(regs.x[4] == 0xfeedface12345678ULL);        /* unmapped cross-page literal untouched */
    CHECK(cs.page_splits >= 2);                       /* sequential split + cross-page branch */
    CHECK(f.read_u64(GuestFixture::kRwPage + 0xf00) == 1ULL);
    CHECK(f.read_u64(GuestFixture::kRwPage + 0) == ((0x25ULL << 26) | (1ULL << 25) | 0x07ULL));
    CHECK(f.read_u64(GuestFixture::kRwPage + 8) == va_c + 0x10ULL);
    CHECK(f.read_u64(GuestFixture::kRwPage + 16) == pc_unmap_lit);
}

void test_epoch_and_resource_tracker_reclaim()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    setenv("XLT_ORPHAN_RECLAIM_LIMIT", "1", 1);
    unsetenv("XLT_P2_FORCE");

    GuestFixture f;
    /* Self-modifying target at 0x40060000:
     *   0x0: movz x0, #imm  (patched each round!)
     *   0x4: ret */
    const uint64_t smc_va = GuestFixture::kBase + 0x60000ULL;
    f.write_code(smc_va, {enc_movz(0, 0, 0), kInsnRet});

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);
    emit_mov64(c, 10, smc_va);
    c.push_back(enc_movz(11, 1, 0));                  /* round = 1 */
    c.push_back(enc_movz(12, 0, 0));                  /* sum = 0 */
    emit_mov64(c, 13, 0xd2800000ULL);                 /* base encoding of movz x0, #0 */
    c.push_back(enc_movz(14, 12, 0));                 /* limit = 12 */

    /* loop: patch [smc_va] = 0xd2800000 | (round << 5), IC IALLU, ISB, BLR smc_va, sum += x0 */
    const size_t loop_idx = c.size();
    c.push_back(0xd37be96fu);                         /* lsl x15, x11, #5 */
    c.push_back(0xaa0f01afu);                         /* orr x15, x13, x15 */
    c.push_back(enc_str_uoff32_reg(15, 10, 0));       /* str w15, [x10] */
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIcIallu);                        /* ic_verify_gen++ + orphan reclaim */
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    c.push_back(enc_blr(10));                         /* call patched smc_va -> x0 = round */
    c.push_back(enc_add_reg64(12, 12, 0));            /* sum += x0 */
    c.push_back(enc_add_imm(11, 11, 1));              /* round++ */
    c.push_back(enc_sub_imm_s(14, 14, 1));            /* limit-- */
    c.push_back(enc_cbnz64(14, static_cast<int32_t>(loop_idx) - static_cast<int32_t>(c.size())));

    c.push_back(enc_movz(0, 0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    CodeCacheStats cs{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err, &cs);
    unsetenv("XLT_ORPHAN_RECLAIM_LIMIT");
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_smc_reclaim err: %s\n", err.c_str());
    CHECK(regs.x[12] == 78ULL);                       /* 1+2+...+12 */
    CHECK(cs.epoch_flushes >= 11);
    CHECK(cs.modules_reclaimed >= 11);
    CHECK(cs.live_modules <= 16);
    CHECK(cs.recompiles >= 11);
}

void test_ic_iallu_preserves_unchanged_and_catches_midpage_smc()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_ORPHAN_RECLAIM_LIMIT");
    unsetenv("XLT_P2_FORCE");

    GuestFixture f;
    /* Unchanged callee at 0x40061000: returns 7. Must survive 16 IC IALLUs with 0 epoch flushes. */
    const uint64_t stable_va = GuestFixture::kBase + 0x61000ULL;
    f.write_code(stable_va, {enc_movz(0, 7, 0), kInsnRet});

    /* Mid-page SMC callee at 0x40062000:
     *   0x000..0x1fc: 128 NOPs (unchanged 128-byte prologue so code_fp does NOT change!)
     *   0x200: movz x0, #imm  (patched each round beyond the 128-byte code_fp window!)
     *   0x204: ret
     * Proves lazy full-4 KiB page hash detects mid-page SMC even when BlockKey.code_fp matches. */
    const uint64_t mid_smc_va = GuestFixture::kBase + 0x62000ULL;
    std::vector<uint32_t> smc_body(128, 0xd503201fu); /* 128 * NOP = 512 bytes (0x200) */
    smc_body.push_back(enc_movz(0, 0, 0));
    smc_body.push_back(kInsnRet);
    f.write_code(mid_smc_va, smc_body);

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);
    emit_mov64(c, 9, stable_va);
    emit_mov64(c, 10, mid_smc_va);
    emit_mov64(c, 16, mid_smc_va + 0x200ULL);
    c.push_back(enc_movz(11, 1, 0));                  /* round = 1 */
    c.push_back(enc_movz(12, 0, 0));                  /* smc_sum = 0 */
    c.push_back(enc_movz(17, 0, 0));                  /* stable_sum = 0 */
    emit_mov64(c, 13, 0xd2800000ULL);                 /* base movz x0, #0 */
    c.push_back(enc_movz(14, 16, 0));                 /* limit = 16 */

    const size_t loop_idx = c.size();
    c.push_back(0xd37be96fu);                         /* lsl x15, x11, #5 */
    c.push_back(0xaa0f01afu);                         /* orr x15, x13, x15 */
    c.push_back(enc_str_uoff32_reg(15, 16, 0));       /* str w15, [mid_smc_va + 0x200] */
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIcIallu);
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    c.push_back(enc_blr(9));                          /* call stable_va -> 7 */
    c.push_back(enc_add_reg64(17, 17, 0));            /* stable_sum += 7 */
    c.push_back(enc_blr(10));                         /* call mid_smc_va -> round */
    c.push_back(enc_add_reg64(12, 12, 0));            /* smc_sum += round */
    c.push_back(enc_add_imm(11, 11, 1));              /* round++ */
    c.push_back(enc_sub_imm_s(14, 14, 1));            /* limit-- */
    c.push_back(enc_cbnz64(14, static_cast<int32_t>(loop_idx) - static_cast<int32_t>(c.size())));

    c.push_back(enc_movz(0, 0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    CodeCacheStats cs{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err, &cs);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_ic_iallu_preserves err: %s\n", err.c_str());
    CHECK(regs.x[17] == 16ULL * 7ULL);                /* stable_va returned 7 every round */
    CHECK(regs.x[12] == 136ULL);                      /* 1+2+...+16 (mid-page SMC caught!) */
    CHECK(cs.epoch_flushes == 0);                     /* unchanged ORC JIT blocks preserved! */
    CHECK(cs.modules_reclaimed == 0);
    /* Only mid_smc_va (+ its tail block past 0x200) recompiled across 16 rounds; stable_va
     * and the main loop stayed resident in L2 (recompiles <= 32, far below 3*16=48). */
    CHECK(cs.recompiles >= 15);
    CHECK(cs.recompiles <= 32);
}

void test_page_attribute_changes()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");

    GuestFixture f;
    /* Custom sync handler at VBAR + 0x200 that repairs PTEs in-place and retries the SAME ELR:
     *   - Logs {esr, far, elr} into [kRwPage + slot*32] and increments [kRwPage + 0xf00]
     *   - Computes L3 PTE address for FAR: kL3Addr + (((FAR - kBase) >> 12) << 3)
     *   - Repairs:
     *       * sets AF (bit 10)
     *       * clears AP[2] RO (bit 7)
     *       * clears PXN (bit 53)
     *     Note: if FAR == kRoPage, deliberately omits TLBI to prove RO->RW upgrade without TLBI!
     *     For XN / AF faults, issues DSB + TLBI VMALLE1 + DSB + ISB before ERET! */
    {
        std::vector<uint32_t> h;
        emit_mov64(h, 24, GuestFixture::kRwPage);
        h.push_back(enc_ldr_uoff64(25, 24, 0xf00));   /* count */
        h.push_back(0xd37be73au);                     /* lsl x26, x25, #5 (count*32) */
        h.push_back(enc_add_reg64(26, 24, 26));
        h.push_back(enc_mrs(1, 0, 5, 2, 0, 27));      /* ESR */
        h.push_back(enc_str_uoff64(27, 26, 0));
        h.push_back(enc_mrs(1, 0, 6, 0, 0, 28));      /* FAR */
        h.push_back(enc_str_uoff64(28, 26, 8));
        h.push_back(enc_mrs(1, 0, 4, 0, 1, 29));      /* ELR (kept unchanged for retry!) */
        h.push_back(enc_str_uoff64(29, 26, 16));
        h.push_back(enc_add_imm(25, 25, 1));
        h.push_back(enc_str_uoff64(25, 24, 0xf00));

        /* Compute L3 entry ptr in x26 = kL3Addr + (((FAR - kBase) >> 12) << 3). */
        emit_mov64(h, 22, GuestFixture::kBase);
        h.push_back(0xcb16039au);                     /* sub x26, x28, x22 */
        h.push_back(0xd34cfc7au);                     /* lsr x26, x26, #12 (ubfx) -> fix below */
        /* Replace with exact ubfx x26, x26, #12, #9 (0xd34c535a) then lsl #3 (0xd37df35a) */
        h.pop_back();
        h.push_back(0xd34c535au);                     /* ubfx x26, x26, #12, #9 */
        h.push_back(0xd37df35au);                     /* lsl x26, x26, #3 */
        emit_mov64(h, 22, GuestFixture::kL3Addr);
        h.push_back(enc_add_reg64(26, 22, 26));
        h.push_back(enc_ldr_uoff64(23, 26, 0));       /* old PTE */
        emit_mov64(h, 22, 1ULL << 10);                /* AF */
        h.push_back(0xaa1602f7u);                     /* orr x23, x23, x22 */
        emit_mov64(h, 22, (1ULL << 7) | (1ULL << 53));/* AP[2] | PXN */
        h.push_back(0x8a3602f7u);                     /* bic x23, x23, x22 */
        h.push_back(enc_str_uoff64(23, 26, 0));       /* write updated PTE */

        /* Skip TLBI when FAR == kRoPage (tests RO->RW upgrade without TLBI). */
        emit_mov64(h, 22, GuestFixture::kRoPage);
        h.push_back(0xeb16039fu);                     /* cmp x28, x22 */
        h.push_back(0x540000a0u);                     /* b.eq +5 insns (skip TLBI) */
        h.push_back(kInsnDsbSy);
        h.push_back(kInsnTlbiVmalle1);
        h.push_back(kInsnDsbSy);
        h.push_back(kInsnIsb);
        h.push_back(kInsnEret);
        f.write_code(GuestFixture::kVbarAddr + 0x200ULL, h);
    }

    /* Pages for remap + XN + AF tests:
     *   va_alias = 0x40070000 (initially -> pa_fn1 = 0x40070000; later -> pa_fn2 = 0x40071000)
     *   va_af_data = 0x40072000 (RW data page whose AF will be cleared) */
    const uint64_t va_alias = GuestFixture::kBase + 0x70000ULL;
    const uint64_t pa_fn1 = GuestFixture::kBase + 0x70000ULL;
    const uint64_t pa_fn2 = GuestFixture::kBase + 0x71000ULL;
    const uint64_t va_af_data = GuestFixture::kBase + 0x72000ULL;
    const uint64_t pte_alias = GuestFixture::kL3Addr + ((va_alias - GuestFixture::kBase) >> 12) * 8;
    const uint64_t pte_af_data =
        GuestFixture::kL3Addr + ((va_af_data - GuestFixture::kBase) >> 12) * 8;

    f.write_code(pa_fn1, {enc_movz(0, 0x1111, 0), kInsnRet});
    f.write_code(pa_fn2, {enc_movz(0, 0x2222, 0), kInsnRet});
    f.write_u64(va_af_data, 0x9988776655443322ULL);

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);

    /* 1) RO -> RW without TLBI: read kRoPage first to populate TLB as RO, then write -> fault #0
     *    -> handler clears AP[2] without TLBI -> retry succeeds! */
    emit_mov64(c, 1, GuestFixture::kRoPage);
    c.push_back(enc_ldr_uoff64(2, 1, 0));             /* warm TLB entry as RO */
    emit_mov64(c, 3, 0xcafebabe12345678ULL);
    c.push_back(enc_str_uoff64(3, 1, 0));             /* fault #0 (DFSC 0x0f), retried without TLBI */
    c.push_back(enc_ldr_uoff64(4, 1, 0));             /* verify write landed */

    /* 2) VA -> PA remap (pa_fn1 -> pa_fn2 -> pa_fn1) with TLBI. */
    emit_mov64(c, 5, va_alias);
    c.push_back(enc_blr(5));                          /* x0 = 0x1111 */
    c.push_back(enc_add_imm(6, 0, 0));                /* x6 = 0x1111 */
    emit_mov64(c, 15, pte_alias);
    emit_mov64(c, 16, pa_fn2 | (1ULL << 10) | (3ULL << 8) | 3ULL);
    c.push_back(enc_str_uoff64(16, 15, 0));
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnTlbiVmalle1);
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    c.push_back(enc_blr(5));                          /* x0 = 0x2222 */
    c.push_back(enc_add_imm(7, 0, 0));                /* x7 = 0x2222 */

    /* 3) Executable -> PXN=1 + TLBI: cached code at va_alias MUST fault (I-Abort #1, IFSC 0x0f),
     *    handler clears PXN + TLBI, retry returns 0x2222! */
    emit_mov64(c, 16, pa_fn2 | (1ULL << 53) | (1ULL << 10) | (3ULL << 8) | 3ULL);
    c.push_back(enc_str_uoff64(16, 15, 0));
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnTlbiVmalle1);
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    c.push_back(enc_blr(5));                          /* fault #1 (I-Abort IFSC 0x0f), retried -> 0x2222 */
    c.push_back(enc_add_imm(8, 0, 0));                /* x8 = 0x2222 */

    /* 4) AF clear (AF=0) + TLBI on BOTH cached code page (I-Abort #2, IFSC 0x0b) AND data page
     *    (Data Abort #3, DFSC 0x0b)! */
    emit_mov64(c, 16, pa_fn2 | (3ULL << 8) | 3ULL);   /* AF=0 */
    c.push_back(enc_str_uoff64(16, 15, 0));
    emit_mov64(c, 17, pte_af_data);
    emit_mov64(c, 18, va_af_data | (3ULL << 8) | 3ULL); /* AF=0 */
    c.push_back(enc_str_uoff64(18, 17, 0));
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnTlbiVmalle1);
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    c.push_back(enc_blr(5));                          /* fault #2 (I-Abort IFSC 0x0b), retried -> 0x2222 */
    c.push_back(enc_add_imm(9, 0, 0));                /* x9 = 0x2222 */
    emit_mov64(c, 19, va_af_data);
    c.push_back(enc_ldr_uoff64(10, 19, 0));           /* fault #3 (D-Abort DFSC 0x0b), retried */

    c.push_back(enc_movz(0, 0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    CodeCacheStats cs{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err, &cs);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_page_attrs err: %s\n", err.c_str());
    CHECK(regs.x[4] == 0xcafebabe12345678ULL);
    CHECK(regs.x[6] == 0x1111ULL);
    CHECK(regs.x[7] == 0x2222ULL);
    CHECK(regs.x[8] == 0x2222ULL);
    CHECK(regs.x[9] == 0x2222ULL);
    CHECK(regs.x[10] == 0x9988776655443322ULL);
    CHECK(f.read_u64(GuestFixture::kRwPage + 0xf00) == 4ULL);
    /* #0 RO write permission fault (EC 0x25, WnR=1, DFSC 0x0f) */
    CHECK(f.read_u64(GuestFixture::kRwPage + 0 * 32) == ((0x25ULL << 26) | (1ULL << 25) | 0x4fULL));
    /* #1 PXN instruction abort (EC 0x21, IFSC 0x0f) */
    CHECK(f.read_u64(GuestFixture::kRwPage + 1 * 32) == ((0x21ULL << 26) | (1ULL << 25) | 0x0fULL));
    CHECK(f.read_u64(GuestFixture::kRwPage + 1 * 32 + 8) == va_alias);
    /* #2 AF=0 instruction abort (EC 0x21, IFSC 0x0b) */
    CHECK(f.read_u64(GuestFixture::kRwPage + 2 * 32) == ((0x21ULL << 26) | (1ULL << 25) | 0x0bULL));
    CHECK(f.read_u64(GuestFixture::kRwPage + 2 * 32 + 8) == va_alias);
    /* #3 AF=0 data abort (EC 0x25, DFSC 0x0b) */
    CHECK(f.read_u64(GuestFixture::kRwPage + 3 * 32) == ((0x25ULL << 26) | (1ULL << 25) | 0x0bULL));
    CHECK(f.read_u64(GuestFixture::kRwPage + 3 * 32 + 8) == va_af_data);
}

void test_code_cache_microbench()
{
    setenv("XLT_JIT_MMU", "1", 1);
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_P2_FORCE");
    /* This test verifies L1 conflict -> L2 hit behaviour; block chaining would
     * satisfy most of the repeated jumps before the dispatcher sees them. */
    setenv("XLT_CHAIN_BUDGET", "0", 1);

    GuestFixture f;
    /* Place five helpers whose VAs intentionally collide in the 32K-set, 4-way L1 index
     * (((va >> 2) ^ (va >> 16)) & 0x7fff):
     *   fn1 = 0x40080000 -> index 0x5e3f (with mode 1's 0x9e37)
     *   fn2 = 0x400a0008 (toggle VA bits 3 and 17, which cancel in the index)
     *   fn3 = 0x400e0018 (toggle VA bits 4 and 18)
     *   fn4 = 0x40060038 (toggle VA bits 5 and 19)
     *   fn5 = 0x40160078 (toggle VA bits 6 and 20)
     * Five blocks in a four-way set overflow to L2 every round.
     * Verify L2 catches every collision with 0 recompiles and >99% total hit rate! */
    const uint64_t fn1 = GuestFixture::kBase + 0x80000ULL;
    const uint64_t fn2 = GuestFixture::kBase + 0xa0008ULL;
    const uint64_t fn3 = GuestFixture::kBase + 0xe0018ULL;
    const uint64_t fn4 = GuestFixture::kBase + 0x60038ULL;
    const uint64_t fn5 = GuestFixture::kBase + 0x160078ULL;
    f.write_code(fn1, {enc_add_imm(0, 0, 3), kInsnRet});
    f.write_code(fn2, {enc_add_imm(0, 0, 5), kInsnRet});
    f.write_code(fn3, {enc_add_imm(0, 0, 7), kInsnRet});
    f.write_code(fn4, {enc_add_imm(0, 0, 9), kInsnRet});
    f.write_code(fn5, {enc_add_imm(0, 0, 11), kInsnRet});

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);
    emit_mov64(c, 10, fn1);
    emit_mov64(c, 11, fn2);
    emit_mov64(c, 13, fn3);
    emit_mov64(c, 14, fn4);
    emit_mov64(c, 15, fn5);
    c.push_back(enc_movz(0, 0, 0));
    c.push_back(enc_movz(12, 2000, 0));               /* 2000 iterations * 7 lookups = 14000 lookups */
    const size_t loop_idx = c.size();
    c.push_back(enc_blr(10));
    c.push_back(enc_blr(11));
    c.push_back(enc_blr(13));
    c.push_back(enc_blr(14));
    c.push_back(enc_blr(15));
    c.push_back(enc_sub_imm_s(12, 12, 1));
    c.push_back(enc_cbnz64(12, static_cast<int32_t>(loop_idx) - static_cast<int32_t>(c.size())));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    CodeCacheStats cs{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err, &cs, 2000000);
    CHECK(rc == 0);
    CHECK(regs.exit_code == 70000ULL);                /* 2000 * (3 + 5 + 7 + 9 + 11) */
    CHECK(cs.recompiles == 0);                        /* L2 eliminates all L1 conflict recompiles */
    CHECK(cs.l2_hits >= 9900);                        /* confirms L1 collision actually hit L2 */
    const uint64_t hits = cs.l1_hits + cs.l2_hits;
    CHECK(cs.lookups + cs.chained_hops + cs.tier0_blocks >= 12000);
    CHECK(hits * 100 >= cs.lookups * 99);             /* >= 99% hit rate */
    std::printf("  microbench: lookups=%llu l1=%llu l2=%llu chains=%llu misses=%llu recompiles=%llu "
                "hit_rate=%.2f%% live_mods=%llu\n",
                static_cast<unsigned long long>(cs.lookups),
                static_cast<unsigned long long>(cs.l1_hits),
                static_cast<unsigned long long>(cs.l2_hits),
                static_cast<unsigned long long>(cs.chained_hops),
                static_cast<unsigned long long>(cs.misses),
                static_cast<unsigned long long>(cs.recompiles),
                100.0 * static_cast<double>(hits) / static_cast<double>(cs.lookups),
                static_cast<unsigned long long>(cs.live_modules));
    unsetenv("XLT_CHAIN_BUDGET");
}

void test_softtlb_invalidation_and_mmu_off()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    setenv("XLT_SOFTTLB", "1", 1);
    setenv("XLT_CACHE_STATS", "1", 1);
    unsetenv("XLT_P2_FORCE");

    GuestFixture f;
    f.install_sync_handler();

    /* Pages:
     *  va_data = 0x40074000 -> initially pa_d1 (0x40074000), later remapped to pa_d2 (0x40075000)
     *  va_user = 0x40076000 -> EL0-accessible page (AP[1]=1) to test 3-table PAN isolation */
    const uint64_t va_data = GuestFixture::kBase + 0x74000ULL;
    const uint64_t pa_d1 = GuestFixture::kBase + 0x74000ULL;
    const uint64_t pa_d2 = GuestFixture::kBase + 0x75000ULL;
    const uint64_t va_user = GuestFixture::kBase + 0x76000ULL;
    const uint64_t pte_data = GuestFixture::kL3Addr + ((va_data - GuestFixture::kBase) >> 12) * 8;
    const uint64_t pte_user = GuestFixture::kL3Addr + ((va_user - GuestFixture::kBase) >> 12) * 8;

    f.write_u64(pa_d1, 0xaaaa111122223333ULL);
    f.write_u64(pa_d2, 0xbbbb444455556666ULL);
    f.write_u64(va_user, 0xcccc777788889999ULL);
    f.write_u64(pte_user, va_user | (1ULL << 6) | (1ULL << 10) | (3ULL << 8) | 3ULL); /* AP[1]=1 */

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);

    /* 1) Warm SoftTLB with va_data -> pa_d1, then hit fast path on 2nd load. */
    emit_mov64(c, 1, va_data);
    c.push_back(enc_ldr_uoff64(2, 1, 0)); /* miss -> fill */
    c.push_back(enc_ldr_uoff64(3, 1, 0)); /* Inline SoftTLB HIT! */

    /* 2) Remap va_data -> pa_d2 + TLBI VMALLE1 (O(1) tlb_epoch++) -> must read pa_d2. */
    emit_mov64(c, 10, pte_data);
    emit_mov64(c, 11, pa_d2 | (1ULL << 10) | (3ULL << 8) | 3ULL);
    c.push_back(enc_str_uoff64(11, 10, 0));
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnTlbiVmalle1);
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    c.push_back(enc_ldr_uoff64(4, 1, 0)); /* miss on bumped tlb_epoch -> reads pa_d2 */
    c.push_back(enc_ldr_uoff64(5, 1, 0)); /* hit on new epoch -> reads pa_d2 */

    /* 3) 3-table PAN isolation: warm tables[0] (PAN=0) with va_user, then flip PAN=1 (tables[1])
     *    -> must fault (EC 0x25, DFSC 0x0f), then PAN=0 -> succeeds again! */
    emit_mov64(c, 6, va_user);
    c.push_back(enc_ldr_uoff64(7, 6, 0)); /* PAN=0: fills tables[0] -> 0xcccc... */
    c.push_back(enc_msr_pan(1));          /* switch to tables[1] (El1Pan1) */
    emit_mov64(c, 8, 0xdead0000dead0000ULL);
    const uint64_t pc_pan_fault = GuestFixture::kCodeAddr + c.size() * 4;
    c.push_back(enc_ldr_uoff64(8, 6, 0)); /* PAN=1: Fault #0 (EC 0x25, DFSC 0x0f), x8 untouched */
    c.push_back(enc_msr_pan(0));          /* back to tables[0] (El1Pan0) */
    c.push_back(enc_ldr_uoff64(9, 6, 0)); /* PAN=0: hits tables[0] -> 0xcccc... */

    /* 4) Disable MMU (SCTLR.M = 0) -> flat read of 0x40074000 must see physical pa_d1 (0xaaaa...),
     *    then re-enable MMU (SCTLR.M = 1) -> translated read of va_data sees pa_d2 (0xbbbb...). */
    c.push_back(enc_mrs(1, 0, 1, 0, 0, 20)); /* SCTLR_EL1 */
    emit_mov64(c, 21, 1ULL);
    c.push_back(0x8a350294u);                /* bic x20, x20, x21 (M=0) */
    c.push_back(enc_msr(1, 0, 1, 0, 0, 20));
    c.push_back(kInsnIsb);
    c.push_back(enc_ldr_uoff64(12, 1, 0));   /* MMU OFF: physical pa_d1 = 0xaaaa... */
    c.push_back(0xaa150294u);                /* orr x20, x20, x21 (M=1) */
    c.push_back(enc_msr(1, 0, 1, 0, 0, 20));
    c.push_back(kInsnIsb);
    c.push_back(enc_ldr_uoff64(13, 1, 0));   /* MMU ON: translated pa_d2 = 0xbbbb... */

    c.push_back(enc_movz(0, 0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    CodeCacheStats cs{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err, &cs);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_softtlb_inval err: %s\n", err.c_str());
    CHECK(regs.x[2] == 0xaaaa111122223333ULL);
    CHECK(regs.x[3] == 0xaaaa111122223333ULL);
    CHECK(regs.x[4] == 0xbbbb444455556666ULL);
    CHECK(regs.x[5] == 0xbbbb444455556666ULL);
    CHECK(regs.x[7] == 0xcccc777788889999ULL);
    CHECK(regs.x[8] == 0xdead0000dead0000ULL);
    CHECK(regs.x[9] == 0xcccc777788889999ULL);
    CHECK(regs.x[12] == 0xaaaa111122223333ULL);
    CHECK(regs.x[13] == 0xbbbb444455556666ULL);
    CHECK(cs.softtlb_hits >= 3);
    CHECK(cs.softtlb_fills >= 4);
    CHECK(cs.softtlb_flushes >= 3);
    CHECK(f.read_u64(GuestFixture::kRwPage + 0xf00) == 1ULL);
    CHECK(f.read_u64(GuestFixture::kRwPage + 0) == ((0x25ULL << 26) | (1ULL << 25) | 0x0fULL));
    CHECK(f.read_u64(GuestFixture::kRwPage + 8) == va_user);
    CHECK(f.read_u64(GuestFixture::kRwPage + 16) == pc_pan_fault);
    unsetenv("XLT_CACHE_STATS");
}

void test_exclusive_pa_aliasing()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    setenv("XLT_SOFTTLB", "1", 1);
    unsetenv("XLT_P2_FORCE");

    GuestFixture f;
    /* Map va1 (0x40078000) and va2 (0x40079000) to the SAME physical page pa_shared (0x40078000). */
    const uint64_t va1 = GuestFixture::kBase + 0x78000ULL;
    const uint64_t va2 = GuestFixture::kBase + 0x79000ULL;
    const uint64_t pa_shared = GuestFixture::kBase + 0x78000ULL;
    f.write_u64(GuestFixture::kL3Addr + ((va2 - GuestFixture::kBase) >> 12) * 8,
                pa_shared | (1ULL << 10) | (3ULL << 8) | 3ULL);
    f.write_u64(pa_shared, 0x1010101010101010ULL);

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);
    emit_mov64(c, 1, va1);
    emit_mov64(c, 2, va2);

    /* Warm va2 into Inline SoftTLB before arming exclusive monitor. */
    c.push_back(enc_ldr_uoff64(3, 2, 0));

    /* Case A: LDXR [va1], then normal STR [va2] (same PA!) -> STXR [va1] MUST fail (w5 == 1). */
    c.push_back(enc_ldxr64(4, 1));
    emit_mov64(c, 6, 0x2020202020202020ULL);
    c.push_back(enc_str_uoff64(6, 2, 0)); /* must invalidate PA reservation even though va2 is in SoftTLB! */
    emit_mov64(c, 7, 0x3030303030303030ULL);
    c.push_back(enc_stxr64(5, 7, 1));     /* w5 == 1 (failed), memory stays 0x2020... */
    c.push_back(enc_ldr_uoff64(8, 1, 0)); /* x8 == 0x2020... */

    /* Case B: LDXR [va1], then uncontended STXR [va2] (same PA!) -> MUST succeed (w9 == 0). */
    c.push_back(enc_ldxr64(10, 1));
    emit_mov64(c, 11, 0x4040404040404040ULL);
    c.push_back(enc_stxr64(9, 11, 2));    /* w9 == 0 (succeeded via matching PA) */
    c.push_back(enc_ldr_uoff64(12, 1, 0));/* x12 == 0x4040... */

    c.push_back(enc_movz(0, 0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_excl_pa err: %s\n", err.c_str());
    CHECK(regs.x[5] == 1ULL);
    CHECK(regs.x[8] == 0x2020202020202020ULL);
    CHECK(regs.x[9] == 0ULL);
    CHECK(regs.x[12] == 0x4040404040404040ULL);
}

void test_softtlb_mmu_throughput_bench()
{
    unsetenv("XLT_JIT_THRESHOLD");
    setenv("XLT_HOT_THRESHOLD", "64", 1);
    /* Memory-heavy MMU microbench: 16 distinct 4 KiB pages (64 KiB working set),
     * 100 outer calls x 2,000 inner loop iterations = 200,000 iterations:
     * each iteration executes 2 loads + 1 store + 5 ALU/branch insns = 8 insns/iter
     * (~1.6M guest insns, 600,000 MMU data accesses). Outer call triggers Cold->Hot O2 promotion. */
    const uint64_t fn_addr = GuestFixture::kBase + 0xa0000ULL;
    const uint64_t data_base = GuestFixture::kBase + 0xb0000ULL; /* 16 pages: 0xb0000..0xbffff */

    auto build_bench = [&](GuestFixture &f) {
        /* Seed 16 pages with deterministic non-zero data. */
        for (uint64_t p = 0; p < 16; p++) {
            f.write_u64(data_base + p * 0x1000ULL, 0x10001ULL * (p + 1));
            f.write_u64(data_base + p * 0x1000ULL + 8, 0x20003ULL * (p + 1));
        }
        /* Helper fn(x0=acc, x1=data_base, x2=2000): loops over 16 pages doing 2 loads + 1 store */
        std::vector<uint32_t> fn;
        fn.push_back(enc_movz(3, 0, 0)); /* idx = 0 */
        const size_t lidx = fn.size();
        fn.push_back(0x92400c64u);                 /* and x4, x3, #0xf (page 0..15) */
        fn.push_back(0xd374cc84u);                 /* lsl x4, x4, #12 (page * 4096) */
        fn.push_back(enc_add_reg64(4, 1, 4));      /* x4 = data_base + page*4096 */
        fn.push_back(enc_ldr_uoff64(5, 4, 0));     /* load #1 */
        fn.push_back(enc_ldr_uoff64(6, 4, 8));     /* load #2 */
        fn.push_back(enc_add_reg64(5, 5, 6));      /* x5 = v0 + v1 */
        fn.push_back(enc_str_uoff64(5, 4, 0));     /* store #1 */
        fn.push_back(enc_add_reg64(0, 0, 5));      /* acc += x5 */
        fn.push_back(enc_add_imm(3, 3, 1));        /* idx++ */
        fn.push_back(enc_sub_imm_s(2, 2, 1));      /* count-- */
        fn.push_back(enc_cbnz64(2, static_cast<int32_t>(lidx) - static_cast<int32_t>(fn.size())));
        fn.push_back(kInsnRet);
        f.write_code(fn_addr, fn);

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        c.push_back(enc_movz(0, 0, 0));            /* acc = 0 */
        emit_mov64(c, 1, data_base);
        emit_mov64(c, 10, fn_addr);
        c.push_back(enc_movz(11, 100, 0));         /* 100 outer calls -> triggers hot O2 tier at 64 */
        const size_t oidx = c.size();
        c.push_back(enc_movz(2, 2000, 0));
        c.push_back(enc_blr(10));
        c.push_back(enc_sub_imm_s(11, 11, 1));
        c.push_back(enc_cbnz64(11, static_cast<int32_t>(oidx) - static_cast<int32_t>(c.size())));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);
    };

    struct BenchResult {
        uint64_t acc = 0;
        uint64_t wall_ns = 0;
        uint64_t opt_jit_ns = 0;
        uint64_t insns = 0;
        CodeCacheStats cs{};
    };
    auto run_mode = [&](const char *label, bool p2_force, bool soft_tlb, bool count_hits) {
        if (p2_force) {
            setenv("XLT_P2_FORCE", "1", 1);
            setenv("XLT_JIT_MMU", "0", 1);
        } else {
            unsetenv("XLT_P2_FORCE");
            setenv("XLT_JIT_MMU", "1", 1);
            setenv("XLT_SOFTTLB", soft_tlb ? "1" : "0", 1);
        }
        if (count_hits)
            setenv("XLT_CACHE_STATS", "1", 1);
        else
            unsetenv("XLT_CACHE_STATS");
        unsetenv("XLT_OPT");

        GuestFixture f;
        build_bench(f);
        CpuRegs regs{};
        Stats stats{};
        BenchResult r{};
        std::string err;
        const int rc = f.run(&regs, &stats, &err, &r.cs, 10000000, &r.wall_ns, &r.opt_jit_ns);
        CHECK(rc == 0);
        if (rc != 0)
            std::fprintf(stderr, "bench %s err: %s\n", label, err.c_str());
        r.acc = regs.exit_code;
        r.insns = stats.instructions_executed;
        const uint64_t exec_ns = r.wall_ns > r.opt_jit_ns ? (r.wall_ns - r.opt_jit_ns) : 1;
        /* Exact dynamic guest insns for the 200k-iter loop = 200,000 * 11 = 2,200,000 + overhead. */
        const double mips = 2200000.0 / (static_cast<double>(exec_ns) / 1e3);
        const uint64_t tot_tlb = r.cs.softtlb_hits + r.cs.softtlb_misses;
        const double tlb_pct =
            tot_tlb ? (100.0 * static_cast<double>(r.cs.softtlb_hits) / static_cast<double>(tot_tlb))
                    : 0.0;
        std::printf("  mmu-bench %-16s wall=%.1fms compile=%.1fms exec=%.1fms mips=%.1f "
                    "ptw_walks=%llu stlb_hits=%llu stlb_misses=%llu stlb_rate=%.2f%% tiers=%llu\n",
                    label, static_cast<double>(r.wall_ns) / 1e6,
                    static_cast<double>(r.opt_jit_ns) / 1e6, static_cast<double>(exec_ns) / 1e6,
                    mips, static_cast<unsigned long long>(r.cs.ptw_walks),
                    static_cast<unsigned long long>(r.cs.softtlb_hits),
                    static_cast<unsigned long long>(r.cs.softtlb_misses), tlb_pct,
                    static_cast<unsigned long long>(r.cs.tier_promotions));
        return r;
    };

    BenchResult r_p2 = run_mode("P2-interp", true, false, false);
    BenchResult r_p32 = run_mode("P3.2-slowpath", false, false, false);
    BenchResult r_p33_stats = run_mode("P3.3-stlb+stats", false, true, true);
    BenchResult r_p33 = run_mode("P3.3-stlb-fast", false, true, false);

    CHECK(r_p2.acc == r_p32.acc);
    CHECK(r_p2.acc == r_p33_stats.acc);
    CHECK(r_p2.acc == r_p33.acc);
    /* P3.3 Inline SoftTLB must absorb >=99.9% of the 600,000 MMU data accesses! */
    CHECK(r_p33_stats.cs.softtlb_hits >= 599000);
    CHECK(r_p33_stats.cs.softtlb_misses <= 100);
    CHECK(r_p33_stats.cs.ptw_walks <= 64);
    unsetenv("XLT_HOT_THRESHOLD");
    /* Also test a 1024-page (4 MiB) working set exceeding p2.tlb[512] (2 MiB) while fitting
     * inside P3.3's 2048-entry Inline SoftTLB (8 MiB): directly models t218's PTW thrashing. */
    auto run_large_ws = [&](const char *label, bool soft_tlb) {
        unsetenv("XLT_P2_FORCE");
        setenv("XLT_JIT_MMU", "1", 1);
        setenv("XLT_SOFTTLB", soft_tlb ? "1" : "0", 1);
        setenv("XLT_CACHE_STATS", "1", 1);
        unsetenv("XLT_OPT");

        GuestFixture f;
        /* Map 4 MiB [0x40200000..0x405fffff] using two 2 MiB L2 blocks (L2[1], L2[2]). */
        f.write_u64(GuestFixture::kL2Addr + 1 * 8,
                    (GuestFixture::kBase + 0x200000ULL) | (1ULL << 10) | (3ULL << 8) | 1ULL);
        f.write_u64(GuestFixture::kL2Addr + 2 * 8,
                    (GuestFixture::kBase + 0x400000ULL) | (1ULL << 10) | (3ULL << 8) | 1ULL);
        const uint64_t ws_base = GuestFixture::kBase + 0x200000ULL;
        for (uint64_t p = 0; p < 1024; p++)
            f.write_u64(ws_base + p * 0x1000ULL, p + 1);

        /* Sweep all 1024 pages x 100 passes = 102,400 loads + 102,400 stores = 204,800 accesses. */
        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        c.push_back(enc_movz(0, 0, 0));
        emit_mov64(c, 1, ws_base);
        c.push_back(enc_movz(2, 100, 0)); /* 100 passes */
        const size_t outer = c.size();
        c.push_back(enc_movz(3, 0, 0)); /* p = 0 */
        const size_t inner = c.size();
        c.push_back(0xd374cc64u); /* lsl x4, x3, #12 */
        c.push_back(enc_add_reg64(4, 1, 4));
        c.push_back(enc_ldr_uoff64(5, 4, 0));
        c.push_back(enc_add_imm(5, 5, 1));
        c.push_back(enc_str_uoff64(5, 4, 0));
        c.push_back(enc_add_reg64(0, 0, 5));
        c.push_back(enc_add_imm(3, 3, 1));
        c.push_back(0xf110007fu); /* cmp x3, #1024 (imm12=0x400 -> 0xf110007f) */
        c.push_back(0x54000001u |
                    ((static_cast<uint32_t>(static_cast<int32_t>(inner) - static_cast<int32_t>(c.size())) &
                      0x7ffffu)
                     << 5)); /* b.ne inner */
        c.push_back(enc_sub_imm_s(2, 2, 1));
        c.push_back(enc_cbnz64(2, static_cast<int32_t>(outer) - static_cast<int32_t>(c.size())));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats stats{};
        BenchResult r{};
        std::string err;
        CHECK(f.run(&regs, &stats, &err, &r.cs, 10000000, &r.wall_ns, &r.opt_jit_ns) == 0);
        r.acc = regs.exit_code;
        const uint64_t exec_ns = r.wall_ns > r.opt_jit_ns ? (r.wall_ns - r.opt_jit_ns) : 1;
        const double mips = (102400.0 * 9.0) / (static_cast<double>(exec_ns) / 1e3);
        const uint64_t tot = r.cs.softtlb_hits + r.cs.softtlb_misses;
        const double pct = tot ? 100.0 * static_cast<double>(r.cs.softtlb_hits) / static_cast<double>(tot) : 0.0;
        std::printf("  ws-4MiB   %-16s exec=%.1fms mips=%.1f ptw_walks=%llu "
                    "stlb_hits=%llu stlb_misses=%llu stlb_rate=%.2f%%\n",
                    label, static_cast<double>(exec_ns) / 1e6, mips,
                    static_cast<unsigned long long>(r.cs.ptw_walks),
                    static_cast<unsigned long long>(r.cs.softtlb_hits),
                    static_cast<unsigned long long>(r.cs.softtlb_misses), pct);
        return r;
    };

    BenchResult ws_p32 = run_large_ws("P3.2-slowpath", false);
    BenchResult ws_p33 = run_large_ws("P3.3-stlb", true);
    CHECK(ws_p32.acc == ws_p33.acc);
    /* P3.2 thrashes p2.tlb[512] -> ~102,400 PTW walks; P3.3 fits in 2048-entry SoftTLB -> ~1,026 walks! */
    CHECK(ws_p32.cs.ptw_walks >= 90000);
    CHECK(ws_p33.cs.ptw_walks <= 1100);
    CHECK(ws_p33.cs.softtlb_hits >= 203000);

    /* Cleanup env */
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_SOFTTLB");
    unsetenv("XLT_CACHE_STATS");
}

/* t236: IC IVAU selective compiled-page invalidation + per-page eviction + SMC.
 * 1) A 256-line IC IVAU loop over uncompiled memory (like EDK2 InvalidateInstructionCacheRange)
 *    must cause 0 epoch_flushes, 0 recompiles, and 0 modules_reclaimed.
 * 2) Patching an already-compiled target page and running IC IVAU (both direct VA and PA alias)
 *    must evict only that page so the new code executes while unrelated blocks stay cached. */
void test_ic_ivau_selective_and_smc()
{
    unsetenv("XLT_JIT_MMU");
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");

    /* Part 1: 256-line IC IVAU loop targeting uncompiled RAM (0x40050000..0x40054000). */
    {
        GuestFixture f;
        f.setup_tables();
        const uint64_t helper_pc = GuestFixture::kCodeAddr + 0x1000ULL; /* separate page */
        /* helper: ic ivau, x0; ret (exact replica of EDK2 0x13280) */
        f.write_code(helper_pc, {0xd50b7520u, kInsnRet});

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 19, GuestFixture::kBase + 0x50000ULL); /* uncompiled buffer */
        emit_mov64(c, 20, helper_pc);
        c.push_back(enc_movz(21, 256, 0)); /* 256 cache lines = 16 KiB */
        const size_t loop = c.size();
        c.push_back(0xaa1303e0u); /* mov x0, x19 */
        c.push_back(enc_add_imm(19, 19, 64));
        c.push_back(enc_blr(20));
        c.push_back(enc_sub_imm_s(21, 21, 1));
        c.push_back(enc_cbnz64(21, static_cast<int32_t>(loop) - static_cast<int32_t>(c.size())));
        c.push_back(enc_movz(0, 0x77, 0));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats stats{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &stats, &err, &cs, 200000) == 0);
        CHECK(regs.exit_code == 0x77);
        CHECK(cs.epoch_flushes == 0);
        CHECK(cs.recompiles == 0);
        CHECK(cs.modules_reclaimed == 0);
        CHECK(cs.l1_hits + cs.chained_hops >= 250);
    }

    /* Part 2: True SMC via IC IVAU on a compiled page (direct VA + PA alias). */
    {
        GuestFixture f;
        f.setup_tables();
        const uint64_t target_pa = GuestFixture::kBase + 0x40000ULL;
        const uint64_t alias_va = GuestFixture::kBase + 0x44000ULL;
        /* Alias alias_va -> target_pa (RWX, AF|ISH|PAGE). */
        f.write_u64(GuestFixture::kL3Addr + ((alias_va - GuestFixture::kBase) >> 12) * 8,
                    target_pa | (1ULL << 10) | (3ULL << 8) | 3ULL);
        const uint64_t unrelated_pc = GuestFixture::kBase + 0x41000ULL;

        /* target_pa initially returns 0x11; unrelated_pc returns 0x55. */
        f.write_code(target_pa, {enc_movz(0, 0x11, 0), kInsnRet});
        f.write_code(unrelated_pc, {enc_movz(0, 0x55, 0), kInsnRet});

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 19, target_pa);
        emit_mov64(c, 20, alias_va);
        emit_mov64(c, 21, unrelated_pc);

        /* Call target_pa (0x11) and unrelated_pc (0x55) -> both compiled. */
        c.push_back(enc_blr(19));
        c.push_back(0xaa0003f6u); /* mov x22, x0 (0x11) */
        c.push_back(enc_blr(21));
        c.push_back(enc_add_reg64(22, 22, 0)); /* x22 = 0x66 */

        /* Patch target_pa -> movz x0, #0x22 and IC IVAU via direct VA (x19). */
        emit_mov64(c, 1, enc_movz(0, 0x22, 0));
        c.push_back(enc_str_uoff32(1, 19, 0));
        c.push_back(0xd50b7520u | 19u); /* ic ivau, x19 */
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        c.push_back(enc_blr(19));
        c.push_back(enc_add_reg64(22, 22, 0)); /* x22 = 0x88 */

        /* Patch via alias_va -> movz x0, #0x33 and IC IVAU via alias VA (x20). */
        emit_mov64(c, 1, enc_movz(0, 0x33, 0));
        c.push_back(enc_str_uoff32(1, 20, 0));
        c.push_back(0xd50b7520u | 20u); /* ic ivau, x20 */
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        c.push_back(enc_blr(19));              /* execute at target_pa! */
        c.push_back(enc_add_reg64(22, 22, 0)); /* x22 = 0xbb */

        /* Call unrelated_pc again (still cached, no global flush!). */
        c.push_back(enc_blr(21));
        c.push_back(enc_add_reg64(0, 22, 0)); /* x0 = 0x110 */
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats stats{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &stats, &err, &cs, 200000) == 0);
        CHECK(regs.exit_code == 0x110);
        CHECK(cs.epoch_flushes == 0);
        CHECK(cs.recompiles == 2);
    }
}

/* M1.22b: iBoot2 clears/rewrites a code page and only issues TLBI VMALLE1 (no IC IVAU at all,
 * exactly like the 0xaca000e4 cache-clear helper).  The stale JIT translation must not be
 * re-entered: the dispatcher keys blocks on the guest code bytes, so the second call has to
 * recompile from RAM and observe the new instruction.  An untouched page must stay cached. */
void test_tlbi_invalidates_stale_translation()
{
    unsetenv("XLT_JIT_MMU");
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");

    GuestFixture f;
    f.setup_tables();
    const uint64_t target_pa = GuestFixture::kBase + 0x60000ULL; /* rewritten code page */
    const uint64_t other_pc = GuestFixture::kBase + 0x61000ULL;  /* untouched code page */

    f.write_code(target_pa, {enc_movz(0, 0x11, 0), kInsnRet});
    f.write_code(other_pc, {enc_movz(0, 0x55, 0), kInsnRet});

    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);
    emit_mov64(c, 19, target_pa);
    emit_mov64(c, 20, other_pc);

    c.push_back(enc_blr(19));              /* compile + run target: x0 = 0x11 */
    c.push_back(0xaa0003f6u);              /* mov x22, x0 */
    c.push_back(enc_blr(20));              /* compile + run other: x0 = 0x55 */
    c.push_back(enc_add_reg64(22, 22, 0)); /* x22 = 0x66 */

    /* Rewrite the target to movz x0, #0x22, then TLBI VMALLE1; DSB; ISB (no IC IVAU). */
    emit_mov64(c, 1, enc_movz(0, 0x22, 0));
    c.push_back(enc_str_uoff32(1, 19, 0));
    c.push_back(kInsnTlbiVmalle1);
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    c.push_back(enc_blr(19));              /* must run the NEW instruction (x0 = 0x22) */
    c.push_back(enc_add_reg64(22, 22, 0)); /* x22 = 0x88 */
    c.push_back(enc_blr(20));              /* untouched page: still cached (x0 = 0x55) */
    c.push_back(enc_add_reg64(0, 22, 0));  /* x0 = 0xdd */
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    CodeCacheStats cs{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err, &cs, 200000);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "test_tlbi_invalidates_stale_translation err: %s\n", err.c_str());
    CHECK(regs.exit_code == 0xdd);
    CHECK(cs.recompiles == 1);                          /* only the rewritten page re-translated */
    CHECK(cs.l1_hits + cs.chained_hops >= 1);           /* the untouched page was not recompiled */
}

/* t236: Reprogramming CNTV_CVAL_EL0 to an already-elapsed deadline inside a JIT timer IRQ
 * handler must re-arm the virtual timer line so subsequent timer IRQs are never permanently lost. */
void test_timer_rearm_past_deadline()
{
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");

    GuestFixture f;
    f.setup_tables();
    const uint64_t count_addr = GuestFixture::kRwPage + 0x100ULL;

    /* IRQ vector at VBAR + 0x280: ack IAR1, EOI, increment counter, rearm CNTV_CVAL = 1
     * (already in the past!) while counter < 3, else mask timer (CNTV_CTL = 2), then ERET. */
    std::vector<uint32_t> irq;
    irq.push_back(enc_mrs(1, 0, 12, 12, 0, 10)); /* mrs x10, icc_iar1_el1 */
    irq.push_back(enc_msr(1, 0, 12, 12, 1, 10)); /* msr icc_eoir1_el1, x10 */
    emit_mov64(irq, 11, count_addr);
    irq.push_back(enc_ldr_uoff64(12, 11, 0));
    irq.push_back(enc_add_imm(12, 12, 1));
    irq.push_back(enc_str_uoff64(12, 11, 0));
    /* If count < 3, write CNTV_CVAL_EL0 = 1 (already past!); else write CNTV_CTL_EL0 = 2. */
    irq.push_back(0xf1000d9fu); /* cmp x12, #3 */
    irq.push_back(0x5400008au); /* b.ge +4 insns (skip past-cval rearm) */
    irq.push_back(enc_movz(13, 1, 0));
    irq.push_back(enc_msr(1, 3, 14, 3, 2, 13)); /* msr cntv_cval_el0, x13 */
    irq.push_back(enc_b(3));
    irq.push_back(enc_movz(13, 2, 0));
    irq.push_back(enc_msr(1, 3, 14, 3, 1, 13)); /* msr cntv_ctl_el0, x13 (IMASK=1) */
    irq.push_back(kInsnEret);
    f.write_code(GuestFixture::kVbarAddr + 0x280ULL, irq);

    /* Main: enable MMU, enable GICv3 PPI 27, set CNTV_CVAL = 1, CNTV_CTL = 1, unmask DAIF.I,
     * spin until counter >= 3, then return counter. */
    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);
    /* Enable GICD_CTLR (0x08000000) = 0x13, GICR_ISENABLER0 (0x080b0100) = 1<<27,
     * GICR_IGROUPR0 (0x080b0080) = 1<<27, ICC_PMR_EL1 = 0xff, ICC_IGRPEN1_EL1 = 1. */
    emit_mov64(c, 2, 0x08000000ULL);
    c.push_back(enc_movz(3, 0x13, 0));
    c.push_back(enc_str_uoff32(3, 2, 0));
    emit_mov64(c, 2, 0x080b0000ULL);
    c.push_back(enc_movz(3, 0x0800, 1)); /* 1u << 27 */
    c.push_back(enc_str_uoff32(3, 2, 0x80));
    c.push_back(enc_str_uoff32(3, 2, 0x100));
    c.push_back(enc_movz(3, 0xff, 0));
    c.push_back(enc_msr(1, 0, 4, 6, 0, 3));   /* msr icc_pmr_el1, x3 */
    c.push_back(enc_movz(3, 1, 0));
    c.push_back(enc_msr(1, 0, 12, 12, 7, 3)); /* msr icc_igrpen1_el1, x3 */
    c.push_back(enc_msr(1, 3, 14, 3, 2, 3));  /* msr cntv_cval_el0, x3 (1 -> past!) */
    c.push_back(enc_msr(1, 3, 14, 3, 1, 3));  /* msr cntv_ctl_el0, x3 (ENABLE=1) */
    c.push_back(0xd50342ffu);                 /* msr daifclr, #2 (unmask IRQ) */

    emit_mov64(c, 19, count_addr);
    emit_mov64(c, 20, 200000);
    const size_t spin = c.size();
    c.push_back(enc_ldr_uoff64(0, 19, 0));
    c.push_back(0xf1000c1fu); /* cmp x0, #3 */
    c.push_back(0x5400006au); /* b.ge done (+3 insns) */
    c.push_back(enc_sub_imm_s(20, 20, 1));
    c.push_back(enc_cbnz64(20, static_cast<int32_t>(spin) - static_cast<int32_t>(c.size())));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    CodeCacheStats cs{};
    std::string err;
    CHECK(f.run(&regs, &stats, &err, &cs, 2000000) == 0);
    CHECK(regs.exit_code == 3);
}

/* t236: Diagnostic R2/R3 checks — XLT_STOP_PC halts before executing target PC with rc 70,
 * and request_halt() stops execution cleanly with rc 70. */
void test_diag_stop_pc_and_halt()
{
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");

    GuestFixture f;
    const uint64_t target_pc = GuestFixture::kCodeAddr + 0x1000ULL;
    f.write_code(target_pc, {enc_movz(0, 0x99, 0), kInsnHltSemi});

    std::vector<uint32_t> c;
    emit_mov64(c, 19, target_pc);
    c.push_back(enc_blr(19));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(target_pc));
    setenv("XLT_STOP_PC", buf, 1);

    CpuRegs regs{};
    Stats stats{};
    std::string err;
    CHECK(f.run(&regs, &stats, &err, nullptr, 10000) == 0);
    CHECK(regs.halted == 1);
    CHECK(regs.pc == target_pc);
    CHECK(regs.exit_code == kDiagHaltExitCode);
    unsetenv("XLT_STOP_PC");
}

/* t45: XLT_STOP_PC inside a straight-line JIT run must split the region at the PC (before
 * this, only block starts were reachable and the stop PC was silently skipped). */
void test_diag_stop_pc_inside_block()
{
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);

    GuestFixture f;
    const uint64_t target_pc = GuestFixture::kCodeAddr + 0x40ULL;
    std::vector<uint32_t> c;
    for (int i = 0; i < 16; i++)
        c.push_back(0xd503201fu); /* 16 nops: the target sits inside the first region */
    c.push_back(enc_movz(0, 0x99, 0)); /* target: must not execute */
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(target_pc));
    setenv("XLT_STOP_PC", buf, 1);

    CpuRegs regs{};
    Stats stats{};
    std::string err;
    CHECK(f.run(&regs, &stats, &err, nullptr, 10000) == 0);
    CHECK(regs.halted == 1);
    CHECK(regs.pc == target_pc);
    CHECK(regs.x[0] == 0); /* the target instruction never ran */
    unsetenv("XLT_STOP_PC");
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_JIT_THRESHOLD");
}

/* P3.4: Direct block chaining via musttail table — verifies multi-block MMU call/return
 * speedup (>40x lookup drop) plus IC IVAU and TLBI invalidation safety while chained. */
void test_direct_block_chaining_and_invalidation()
{
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");
    setenv("XLT_TIER", "1", 1); /* tiering is opt-in since M1.22 */
    unsetenv("XLT_HOT_THRESHOLD");
    unsetenv("XLT_CHAIN_BUDGET");

    auto run_chain_bench = [&](bool enable_chain, uint64_t *wall_ns_out, uint64_t *compile_ns_out,
                               CodeCacheStats *cs_out, Stats *stats_out) {
        if (enable_chain)
            unsetenv("XLT_CHAIN_BUDGET");
        else
            setenv("XLT_CHAIN_BUDGET", "0", 1);

        GuestFixture f;
        f.setup_tables();
        /* Place fnA on kCodeAddr + 0x2000 and fnB on kCodeAddr + 0x3000 so every BL/BLR/RET
         * crosses both region and 4 KiB page boundaries under MMU=1. */
        const uint64_t fnA_pc = GuestFixture::kCodeAddr + 0x2000ULL;
        const uint64_t fnB_pc = GuestFixture::kCodeAddr + 0x3000ULL;
        const uint64_t data_va = GuestFixture::kRwPage + 0x200ULL;

        /* fnB: add x0, x0, #2; ldr x2, [x22]; add x0, x0, x2; ret */
        f.write_code(fnB_pc,
                     {enc_add_imm(0, 0, 2), enc_ldr_uoff64(2, 22, 0), enc_add_reg64(0, 0, 2),
                      kInsnRet});
        /* fnA: mov x21, x30; add x0, x0, #1; blr x20; mov x30, x21; ret */
        f.write_code(fnA_pc,
                     {0xaa1e03f5u, /* mov x21, x30 */
                      enc_add_imm(0, 0, 1), enc_blr(20), 0xaa1503feu, /* mov x30, x21 */
                      kInsnRet});

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 22, data_va);
        c.push_back(enc_movz(2, 1, 0));
        c.push_back(enc_str_uoff64(2, 22, 0));
        emit_mov64(c, 19, fnA_pc);
        emit_mov64(c, 20, fnB_pc);
        c.push_back(enc_movz(0, 0, 0));
        emit_mov64(c, 23, 50000);
        const size_t loop_idx = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_sub_imm_s(23, 23, 1));
        c.push_back(enc_cbnz64(23, static_cast<int32_t>(loop_idx) - static_cast<int32_t>(c.size())));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        std::string err;
        CHECK(f.run(&regs, stats_out, &err, cs_out, 0, wall_ns_out, compile_ns_out) == 0);
        CHECK(regs.exit_code == 50000ULL * 4ULL);
    };

    uint64_t w0 = 0, c0 = 0, w1 = 0, c1 = 0;
    CodeCacheStats cs0{}, cs1{};
    Stats st0{}, st1{};
    run_chain_bench(false, &w0, &c0, &cs0, &st0);
    run_chain_bench(true, &w1, &c1, &cs1, &st1);
    const double e0 = static_cast<double>(w0 > c0 ? w0 - c0 : 1ULL) / 1e6;
    const double e1 = static_cast<double>(w1 > c1 ? w1 - c1 : 1ULL) / 1e6;
    const double m0 = static_cast<double>(st0.instructions_executed) / (e0 * 1e3);
    const double m1 = static_cast<double>(st1.instructions_executed) / (e1 * 1e3);
    std::printf("  chain-bench unchained      exec=%.2fms mips=%.1f lookups=%llu chains=%llu\n",
                e0, m0, static_cast<unsigned long long>(cs0.lookups),
                static_cast<unsigned long long>(cs0.chained_hops));
    std::printf("  chain-bench chained(64)    exec=%.2fms mips=%.1f lookups=%llu chains=%llu\n",
                e1, m1, static_cast<unsigned long long>(cs1.lookups),
                static_cast<unsigned long long>(cs1.chained_hops));
    CHECK(cs0.chained_hops == 0);
    CHECK(cs1.chained_hops >= 190000);
    CHECK(cs1.lookups * 30ULL < cs0.lookups);
    CHECK(cs1.tier_promotions >= 1 || cs1.disk_cache_hits >= 1);
    CHECK(st0.blocks_executed == st1.blocks_executed);
    CHECK(st0.instructions_executed == st1.instructions_executed);

    /* Part 2: Verify hot chained block invalidation across IC IVAU + TLBI VMALLE1. */
    unsetenv("XLT_CHAIN_BUDGET");
    {
        GuestFixture f;
        f.setup_tables();
        const uint64_t smc_pc = GuestFixture::kCodeAddr + 0x2000ULL;
        f.write_code(smc_pc, {enc_movz(0, 0x11, 0), kInsnRet});

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 19, smc_pc);
        /* Warm smc_pc past hot_threshold (64) so it is installed in JitChainState. */
        emit_mov64(c, 20, 128);
        c.push_back(enc_movz(21, 0, 0));
        const size_t l1 = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_add_reg64(21, 21, 0));
        c.push_back(enc_sub_imm_s(20, 20, 1));
        c.push_back(enc_cbnz64(20, static_cast<int32_t>(l1) - static_cast<int32_t>(c.size())));

        /* Patch smc_pc -> movz x0, #0x22; IC IVAU + DSB + ISB + TLBI + ISB. */
        emit_mov64(c, 2, enc_movz(0, 0x22, 0));
        c.push_back(enc_str_uoff32_reg(2, 19, 0));
        c.push_back(0xd50b7520u | 19u); /* ic ivau, x19 */
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        c.push_back(kInsnTlbiVmalle1);
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);

        /* Call smc_pc 128 more times; must observe patched value 0x22 every single time. */
        emit_mov64(c, 20, 128);
        const size_t l2 = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_add_reg64(21, 21, 0));
        c.push_back(enc_sub_imm_s(20, 20, 1));
        c.push_back(enc_cbnz64(20, static_cast<int32_t>(l2) - static_cast<int32_t>(c.size())));

        c.push_back(0xaa1503e0u); /* mov x0, x21 */
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &st, &err, &cs, 0) == 0);
        CHECK(regs.exit_code == 128ULL * 0x11ULL + 128ULL * 0x22ULL);
        CHECK(cs.chained_hops > 0);
        CHECK(cs.chain_flushes > 0);
    }
    /* Part 3: Verify XLT_HB=1 (heartbeat) does NOT disable block chaining, while
     * XLT_PC_SAMPLE=10000 does disable chaining for exact per-block PC sampling. */
    {
        setenv("XLT_HB", "60", 1);
        unsetenv("XLT_PC_SAMPLE");
        uint64_t wh = 0, ch = 0;
        CodeCacheStats csh{};
        Stats sth{};
        run_chain_bench(true, &wh, &ch, &csh, &sth);
        CHECK(csh.chained_hops >= 190000);
        CHECK(csh.lookups * 30ULL < cs0.lookups);
        unsetenv("XLT_HB");
    }
    unsetenv("XLT_CHAIN_BUDGET");
}

/* P3.4: Tier-0 interpreter-first cold filter — simulates an EDK2/XNU boot storm of 500
 * one-shot MMU-ON functions + 1 hot loop, verifying >50x fewer compiles and >10x wall speedup. */
void test_tier0_cold_filter_and_boot_storm()
{
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");
    setenv("XLT_TIER", "1", 1); /* tiering is opt-in since M1.22 */
    unsetenv("XLT_HOT_THRESHOLD");
    unsetenv("XLT_CHAIN_BUDGET");
    setenv("XLT_CACHE", "off", 1);

    auto run_storm = [&](const char *thr_env, uint64_t *wall_ns_out, uint64_t *compile_ns_out,
                         CodeCacheStats *cs_out) {
        if (thr_env != nullptr)
            setenv("XLT_JIT_THRESHOLD", thr_env, 1);
        else
            unsetenv("XLT_JIT_THRESHOLD");

        GuestFixture f;
        f.setup_tables();
        constexpr uint32_t kColdFuncs = 500;
        const uint64_t cold_base = GuestFixture::kBase + 0x100000ULL;
        const uint64_t hot_fn = GuestFixture::kBase + 0x180000ULL;
        const uint64_t scratch_va = GuestFixture::kRwPage + 0x300ULL;

        /* 500 distinct one-shot MMU=1 functions (each 64 B, 8 insns with LDR+STR+ALU+RET). */
        for (uint32_t i = 0; i < kColdFuncs; i++) {
            const uint64_t fn_pc = cold_base + static_cast<uint64_t>(i) * 64ULL;
            f.write_code(fn_pc, {
                                    enc_ldr_uoff64(2, 22, 0),
                                    enc_add_imm(2, 2, static_cast<uint16_t>((i & 0x3fu) + 1u)),
                                    enc_add_reg64(0, 0, 2),
                                    enc_str_uoff64(2, 22, 0),
                                    enc_ldr_uoff64(3, 22, 0),
                                    enc_add_imm(3, 3, 1),
                                    enc_add_reg64(0, 0, 3),
                                    kInsnRet,
                                });
        }

        /* 1 hot function called 2,000 times -> promotes through Tier-0 -> Cold -> Hot+Chained. */
        f.write_code(hot_fn, {
                                 enc_ldr_uoff64(2, 22, 0),
                                 enc_add_imm(2, 2, 3),
                                 enc_str_uoff64(2, 22, 0),
                                 enc_add_reg64(0, 0, 2),
                                 kInsnRet,
                             });

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 22, scratch_va);
        c.push_back(enc_movz(2, 1, 0));
        c.push_back(enc_str_uoff64(2, 22, 0));
        c.push_back(enc_movz(0, 0, 0));

        /* Phase 1: invoke all 500 cold functions once each via BLR. */
        emit_mov64(c, 19, cold_base);
        emit_mov64(c, 20, kColdFuncs);
        const size_t cold_loop = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_add_imm(19, 19, 64));
        c.push_back(enc_sub_imm_s(20, 20, 1));
        c.push_back(
            enc_cbnz64(20, static_cast<int32_t>(cold_loop) - static_cast<int32_t>(c.size())));

        /* Phase 2: invoke hot_fn 2,000 times. */
        emit_mov64(c, 19, hot_fn);
        emit_mov64(c, 20, 2000);
        const size_t hot_loop = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_sub_imm_s(20, 20, 1));
        c.push_back(
            enc_cbnz64(20, static_cast<int32_t>(hot_loop) - static_cast<int32_t>(c.size())));

        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        std::string err;
        CHECK(f.run(&regs, &st, &err, cs_out, 0, wall_ns_out, compile_ns_out) == 0);
        return regs.exit_code;
    };

    uint64_t w_eager = 0, c_eager = 0, w_tier0 = 0, c_tier0 = 0;
    CodeCacheStats cs_eager{}, cs_tier0{};
    const uint64_t r_eager = run_storm("1", &w_eager, &c_eager, &cs_eager);
    const uint64_t r_tier0 = run_storm(nullptr, &w_tier0, &c_tier0, &cs_tier0);
    unsetenv("XLT_JIT_THRESHOLD");

    std::printf("  boot-storm eager(thr=1)    wall=%.1fms compile=%.1fms misses=%llu tier0=%llu\n",
                static_cast<double>(w_eager) / 1e6, static_cast<double>(c_eager) / 1e6,
                static_cast<unsigned long long>(cs_eager.misses),
                static_cast<unsigned long long>(cs_eager.tier0_blocks));
    std::printf("  boot-storm tier0(thr=16)   wall=%.1fms compile=%.1fms misses=%llu tier0=%llu\n",
                static_cast<double>(w_tier0) / 1e6, static_cast<double>(c_tier0) / 1e6,
                static_cast<unsigned long long>(cs_tier0.misses),
                static_cast<unsigned long long>(cs_tier0.tier0_blocks));
    CHECK(r_eager == r_tier0);
    CHECK(cs_eager.misses >= 500);
    CHECK(cs_tier0.misses <= 20);
    CHECK(cs_tier0.tier0_blocks >= 500);
    CHECK(cs_tier0.chained_hops >= 3000);
    CHECK(w_tier0 * 10ULL < w_eager);
    unsetenv("XLT_CACHE");
}

/* P3.5 Patch 1: Intra-BB SoftTLB addend deduplication + coalesced 128-bit vector load/store.
 * Verifies:
 *  (a) Consecutive stack frame accesses (STP pre-index + STP/STR/LDR/LDP) + Q/LDP-Q/STP-Q
 *      produce exact values under MMU=1 and achieve high throughput.
 *  (b) Cross-page same-base accesses (sp at page_end - 8: [sp, #0] on page N, [sp, #8] on page N+1)
 *      invalidate the cached page tag and translate both pages accurately.
 *  (c) Read-then-write to the SAME base on an RO page in the SAME BB does NOT reuse the read-only
 *      cached addend and delivers a precise synchronous permission Data Abort. */
void test_p35_stlb_dedup_and_vec_coalesce()
{
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");
    setenv("XLT_TIER", "1", 1); /* tiering is opt-in since M1.22 */
    unsetenv("XLT_HOT_THRESHOLD");
    unsetenv("XLT_CHAIN_BUDGET");

    /* Helper encodings for STP/LDP (64-bit) and LDR/STR/LDP/STP (128-bit Q). */
    auto enc_stp64_pre = [](uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off) -> uint32_t {
        uint32_t imm7 = static_cast<uint32_t>(byte_off / 8) & 0x7fu;
        return 0xa9800000u | (imm7 << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
    };
    auto enc_stp64_off = [](uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off) -> uint32_t {
        uint32_t imm7 = static_cast<uint32_t>(byte_off / 8) & 0x7fu;
        return 0xa9000000u | (imm7 << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
    };
    auto enc_ldp64_off = [](uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off) -> uint32_t {
        uint32_t imm7 = static_cast<uint32_t>(byte_off / 8) & 0x7fu;
        return 0xa9400000u | (imm7 << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
    };
    auto enc_ldp64_post = [](uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off) -> uint32_t {
        uint32_t imm7 = static_cast<uint32_t>(byte_off / 8) & 0x7fu;
        return 0xa8c00000u | (imm7 << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
    };
    auto enc_ldr_q = [](uint32_t qt, uint32_t rn, uint32_t byte_off) -> uint32_t {
        return 0x3dc00000u | (((byte_off / 16u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (qt & 31u);
    };
    auto enc_str_q = [](uint32_t qt, uint32_t rn, uint32_t byte_off) -> uint32_t {
        return 0x3d800000u | (((byte_off / 16u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (qt & 31u);
    };
    auto enc_ldp_q = [](uint32_t qt, uint32_t qt2, uint32_t rn, int32_t byte_off) -> uint32_t {
        uint32_t imm7 = static_cast<uint32_t>(byte_off / 16) & 0x7fu;
        return 0xad400000u | (imm7 << 15) | ((qt2 & 31u) << 10) | ((rn & 31u) << 5) | (qt & 31u);
    };
    auto enc_stp_q = [](uint32_t qt, uint32_t qt2, uint32_t rn, int32_t byte_off) -> uint32_t {
        uint32_t imm7 = static_cast<uint32_t>(byte_off / 16) & 0x7fu;
        return 0xad000000u | (imm7 << 15) | ((qt2 & 31u) << 10) | ((rn & 31u) << 5) | (qt & 31u);
    };

    /* (a) + (b): Stack frame + Q vector loop + cross-page same-base accesses. */
    {
        GuestFixture f;
        f.setup_tables();
        const uint64_t vec_src = GuestFixture::kRwPage + 0x100ULL;
        const uint64_t vec_dst = GuestFixture::kRwPage + 0x200ULL;
        const uint64_t cross_base = GuestFixture::kStackTop - 0x10ULL; /* 0x4002fff0 -> +0x10 is 0x40030000 */
        f.write_u64(vec_src + 0, 0x1122334455667788ULL);
        f.write_u64(vec_src + 8, 0x99aabbccddeeff00ULL);
        f.write_u64(vec_src + 16, 0x0102030405060708ULL);
        f.write_u64(vec_src + 24, 0xf1f2f3f4f5f6f7f8ULL);

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 19, vec_src);
        emit_mov64(c, 20, vec_dst);
        emit_mov64(c, 21, 0x1234ULL);
        emit_mov64(c, 22, 0x5678ULL);
        emit_mov64(c, 23, 200000ULL);
        c.push_back(enc_movz(0, 0, 0));

        const size_t loop = c.size();
        /* 6 consecutive SP-based accesses in one BB (1 pre-index STP + 5 deduped hits). */
        c.push_back(enc_stp64_pre(29, 30, 31, -64));
        c.push_back(enc_stp64_off(21, 22, 31, 16));
        c.push_back(enc_str_uoff64(0, 31, 32));
        c.push_back(enc_ldr_uoff64(1, 31, 32));
        c.push_back(enc_ldp64_off(2, 3, 31, 16));
        c.push_back(enc_ldp64_post(29, 30, 31, 64));
        /* Coalesced Q load/store + LDP Q,Q / STP Q,Q on same base. */
        c.push_back(enc_ldr_q(0, 19, 0));
        c.push_back(enc_str_q(0, 20, 0));
        c.push_back(enc_ldp_q(1, 2, 19, 0));
        c.push_back(enc_stp_q(1, 2, 20, 32));
        c.push_back(enc_add_imm(0, 1, 1));
        c.push_back(enc_sub_imm_s(23, 23, 1));
        c.push_back(enc_cbnz64(23, static_cast<int32_t>(loop) - static_cast<int32_t>(c.size())));

        /* Cross-page same-base test: [x24, #0] on page 0x4002f000, [x24, #16] on page 0x40030000. */
        emit_mov64(c, 24, cross_base);
        emit_mov64(c, 5, 0xaaaa1111bbbb2222ULL);
        emit_mov64(c, 6, 0xcccc3333dddd4444ULL);
        c.push_back(enc_str_uoff64(5, 24, 0));
        c.push_back(enc_str_uoff64(6, 24, 16));
        c.push_back(enc_ldr_uoff64(7, 24, 0));
        c.push_back(enc_ldr_uoff64(8, 24, 16));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        CodeCacheStats cs{};
        std::string err;
        uint64_t wall_ns = 0, comp_ns = 0;
        CHECK(f.run(&regs, &st, &err, &cs, 0, &wall_ns, &comp_ns) == 0);
        CHECK(regs.exit_code == 200000ULL);
        CHECK(regs.x[7] == 0xaaaa1111bbbb2222ULL);
        CHECK(regs.x[8] == 0xcccc3333dddd4444ULL);
        CHECK(f.read_u64(vec_dst + 0) == 0x1122334455667788ULL);
        CHECK(f.read_u64(vec_dst + 8) == 0x99aabbccddeeff00ULL);
        CHECK(f.read_u64(vec_dst + 32) == 0x1122334455667788ULL);
        CHECK(f.read_u64(vec_dst + 40) == 0x99aabbccddeeff00ULL);
        CHECK(f.read_u64(vec_dst + 48) == 0x0102030405060708ULL);
        CHECK(f.read_u64(vec_dst + 56) == 0xf1f2f3f4f5f6f7f8ULL);
        const uint64_t exec_ns = wall_ns > comp_ns ? (wall_ns - comp_ns) : 1;
        const double mips = (200000.0 * 13.0) / (static_cast<double>(exec_ns) / 1e3);
        std::printf("  stack+vec P3.5-dedup       exec=%.1fms mips=%.1f stlb_misses=%llu\n",
                    static_cast<double>(exec_ns) / 1e6, mips,
                    static_cast<unsigned long long>(cs.softtlb_misses));
    }

    /* (c) Read-then-write to SAME base on RO page in SAME BB must fault on the write! */
    {
        GuestFixture f;
        f.setup_tables();
        f.write_u64(GuestFixture::kRoPage + 0, 0xfeedfacecafebeefULL);
        /* Sync exception vector at VBAR + 0x200: read FAR_EL1 -> x10, ESR_EL1 -> x11, halt x0=0x77. */
        std::vector<uint32_t> sync;
        sync.push_back(enc_mrs(1, 0, 6, 0, 0, 10)); /* mrs x10, far_el1 */
        sync.push_back(enc_mrs(1, 0, 5, 2, 0, 11)); /* mrs x11, esr_el1 */
        sync.push_back(enc_movz(0, 0x77, 0));
        sync.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kVbarAddr + 0x200ULL, sync);

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 19, GuestFixture::kRoPage);
        c.push_back(enc_ldr_uoff64(1, 19, 0)); /* read RO page -> caches is_write=false */
        c.push_back(enc_str_uoff64(1, 19, 8)); /* write RO page same base -> MUST fault! */
        c.push_back(enc_movz(0, 0xbad, 0));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &st, &err, &cs, 100000) == 0);
        CHECK(regs.exit_code == 0x77ULL);
        CHECK(regs.x[1] == 0xfeedfacecafebeefULL);
        CHECK(regs.x[10] == GuestFixture::kRoPage + 8ULL);
        CHECK(((regs.x[11] >> 26) & 0x3fu) == 0x25u); /* Data Abort from same EL */
        CHECK((regs.x[11] & 0x3fu) == 0x0fu);         /* L3 permission fault */
    }
}

/* P3.5 Patch 2: Direct patchable static-target jump slots (BL/B/fallthrough) + zero-RMW hops.
 * Exercises cross-page B/BL static edges under MMU=1 and verifies IC IVAU invalidates
 * patched direct edges cleanly. */
void test_p35_direct_static_chaining()
{
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");
    setenv("XLT_TIER", "1", 1); /* tiering is opt-in since M1.22 */
    unsetenv("XLT_HOT_THRESHOLD");
    unsetenv("XLT_CHAIN_BUDGET");

    auto enc_bl = [](int32_t insn_offset) -> uint32_t {
        return 0x94000000u | (static_cast<uint32_t>(insn_offset) & 0x03ffffffu);
    };

    /* (a) 3-page static B/BL chain benchmark: pgA -> B pgB -> B pgC -> CBNZ pgA. */
    {
        GuestFixture f;
        f.setup_tables();
        const uint64_t pgA = GuestFixture::kCodeAddr + 0x2000ULL;
        const uint64_t pgB = GuestFixture::kCodeAddr + 0x3000ULL;
        const uint64_t pgC = GuestFixture::kCodeAddr + 0x4000ULL;

        /* pgA: add x0, x0, #1; b pgB */
        f.write_code(pgA, {enc_add_imm(0, 0, 1),
                           enc_b(static_cast<int32_t>((pgB - (pgA + 4)) / 4))});
        /* pgB: add x0, x0, #2; b pgC */
        f.write_code(pgB, {enc_add_imm(0, 0, 2),
                           enc_b(static_cast<int32_t>((pgC - (pgB + 4)) / 4))});
        /* pgC: subs x20, x20, #1; cbnz x20, pgA; hlt #0xf000 */
        f.write_code(pgC, {enc_sub_imm_s(20, 20, 1),
                           enc_cbnz64(20, static_cast<int32_t>((pgA - (pgC + 4)) / 4)),
                           kInsnHltSemi});

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        c.push_back(enc_movz(0, 0, 0));
        emit_mov64(c, 20, 100000ULL);
        const uint64_t b_pc = GuestFixture::kCodeAddr + c.size() * 4ULL;
        c.push_back(enc_b(static_cast<int32_t>((pgA - b_pc) / 4)));
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        CodeCacheStats cs{};
        std::string err;
        uint64_t wall_ns = 0, comp_ns = 0;
        CHECK(f.run(&regs, &st, &err, &cs, 0, &wall_ns, &comp_ns) == 0);
        CHECK(regs.exit_code == 300000ULL);
        CHECK(cs.chained_hops >= 290000ULL);
        CHECK(cs.lookups < 6000ULL);
        const uint64_t exec_ns = wall_ns > comp_ns ? (wall_ns - comp_ns) : 1;
        const double mips = (100000.0 * 6.0) / (static_cast<double>(exec_ns) / 1e3);
        std::printf("  direct-B  P3.5-static      exec=%.2fms mips=%.1f lookups=%llu chains=%llu\n",
                    static_cast<double>(exec_ns) / 1e6, mips,
                    static_cast<unsigned long long>(cs.lookups),
                    static_cast<unsigned long long>(cs.chained_hops));
    }

    /* (b) IC IVAU invalidation safety on a directly-patched static BL edge. */
    {
        GuestFixture f;
        f.setup_tables();
        const uint64_t callee = GuestFixture::kCodeAddr + 0x2000ULL;
        const uint64_t caller = GuestFixture::kCodeAddr + 0x3000ULL;
        /* Initial callee: add x0, x0, #1; ret */
        f.write_code(callee, {enc_add_imm(0, 0, 1), kInsnRet});
        /* Caller on separate page: stp x29,x30,[sp,#-16]!; bl callee; ldp x29,x30,[sp],#16; ret */
        f.write_code(caller, {0xa9bf7bfdu,
                              enc_bl(static_cast<int32_t>((callee - (caller + 4)) / 4)),
                              0xa8c17bfdu, kInsnRet});

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        c.push_back(enc_movz(0, 0, 0));
        emit_mov64(c, 19, caller);
        /* Warm up static BL direct edge 40 times (+1 each = 40). */
        emit_mov64(c, 20, 40ULL);
        const size_t l1 = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_sub_imm_s(20, 20, 1));
        c.push_back(enc_cbnz64(20, static_cast<int32_t>(l1) - static_cast<int32_t>(c.size())));
        /* Patch callee first insn to `add x0, x0, #10` + IC IVAU + ISB. */
        emit_mov64(c, 21, callee);
        emit_mov64(c, 22, enc_add_imm(0, 0, 10));
        c.push_back(enc_str_uoff32(22, 21, 0));
        c.push_back(0xd50b7520u | 21u); /* ic ivau, x21 */
        c.push_back(kInsnIsb);
        /* Call 40 more times (+10 each = 400 -> total 440). */
        emit_mov64(c, 20, 40ULL);
        const size_t l2 = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_sub_imm_s(20, 20, 1));
        c.push_back(enc_cbnz64(20, static_cast<int32_t>(l2) - static_cast<int32_t>(c.size())));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &st, &err, &cs, 200000) == 0);
        CHECK(regs.exit_code == 440ULL);
    }
}

/* P3.5 Patch 3: Native 64-bit lazy flags + 6-register musttail passing + inline SP writes.
 * Verifies:
 *  (a) Hot regs (sp, x0..x3) passed across chained pages remain exact even when an
 *      intermediate block does not touch x1..x3 and then returns to C++.
 *  (b) Lazy CMP/SUBS/TST + fault preserves exact SPSR_EL1.NZCV on Data Abort.
 *  (c) Inline SP update (without xlt_sp_write) is visible to MRS SP_EL1. */
void test_p35_lazy_flags_and_reg_passing()
{
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");
    setenv("XLT_TIER", "1", 1); /* tiering is opt-in since M1.22 */
    unsetenv("XLT_HOT_THRESHOLD");
    unsetenv("XLT_CHAIN_BUDGET");

    /* (a) + (c): Chain pgA (writes x0..x3, sp) -> pgB (only modifies x0, does NOT touch x1..x3/sp)
     * -> exits via HLT; also reads MRS SP_EL1 after sub sp, sp, #32. */
    {
        GuestFixture f;
        f.setup_tables();
        const uint64_t pgB = GuestFixture::kCodeAddr + 0x2000ULL;
        /* pgB: add x0, x0, #1; mrs x5, sp_el1; hlt #0xf000 (does NOT write x1..x3 or sp!) */
        f.write_code(pgB, {enc_add_imm(0, 0, 1), enc_mrs(1, 4, 4, 1, 0, 5), kInsnHltSemi});

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        c.push_back(0xd10083ffu); /* sub sp, sp, #32 */
        c.push_back(enc_movz(0, 10, 0));
        c.push_back(enc_movz(1, 22, 0));
        c.push_back(enc_movz(2, 33, 0));
        c.push_back(enc_movz(3, 44, 0));
        const uint64_t b_pc = GuestFixture::kCodeAddr + c.size() * 4ULL;
        c.push_back(enc_b(static_cast<int32_t>((pgB - b_pc) / 4)));
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &st, &err, &cs, 100000) == 0);
        CHECK(regs.exit_code == 11ULL);
        CHECK(regs.x[1] == 22ULL);
        CHECK(regs.x[2] == 33ULL);
        CHECK(regs.x[3] == 44ULL);
        CHECK(regs.sp == GuestFixture::kStackTop - 32ULL);
        CHECK(regs.x[5] == GuestFixture::kStackTop - 32ULL);
    }

    /* (b): Lazy SUBS followed immediately by a faulting LDR on unmapped page must flush exact
     * architectural NZCV (N=1, Z=0, C=0, V=0 -> 0x80000000) into SPSR_EL1 before Data Abort. */
    {
        GuestFixture f;
        f.setup_tables();
        std::vector<uint32_t> sync;
        sync.push_back(enc_mrs(1, 0, 4, 0, 0, 10)); /* mrs x10, spsr_el1 */
        sync.push_back(enc_movz(0, 0x55, 0));
        sync.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kVbarAddr + 0x200ULL, sync);

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        c.push_back(enc_movz(1, 1, 0));
        c.push_back(enc_movz(2, 2, 0));
        emit_mov64(c, 19, GuestFixture::kUnmappedPage);
        c.push_back(0xeb02003fu);               /* cmp x1, x2 (1 - 2 = -1 -> N=1,Z=0,C=0,V=0) */
        c.push_back(enc_ldr_uoff64(3, 19, 0));  /* Data Abort while lazy flags are dirty! */
        c.push_back(enc_movz(0, 0xbad, 0));
        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        CodeCacheStats cs{};
        std::string err;
        CHECK(f.run(&regs, &st, &err, &cs, 100000) == 0);
        CHECK(regs.exit_code == 0x55ULL);
        CHECK((regs.x[10] & 0xf0000000ULL) == 0x80000000ULL);
    }
}

/* t249: Persistent on-disk ELF object cache — verifies:
 *  (a) SHA-256 test vector integrity.
 *  (b) Cold Run 1 populates pack.bin; Warm Run 2 (brand new Engine + fresh RAM address)
 *      loads compiled blocks from disk with disk_hits >= 500, disk_writes == 0, >5x faster
 *      compile time, and exact output.
 *  (c) Hot blocks promoted in Run 1 are loaded directly as tier-2 in Run 2 (promotes == 0).
 *  (d) Code change / SMC invalidates cleanly (new content hash -> automatic miss + new output).
 *  (e) XLT_CACHE=off bypasses cache; code_cache_clear() removes pack.bin cleanly. */
void test_t249_persistent_code_cache()
{
    /* (a) FIPS 180-4 SHA-256 vector: sha256("abc"). */
    CHECK(sha256_bytes("abc", 3).hex() ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    char tmpl[] = "/tmp/xlt-t249-cache-XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (dir == nullptr)
        return;
    const std::string cache_dir(dir);

    const char *saved_verify = std::getenv("XLT_VERIFY_IR");
    const std::string saved_verify_val = saved_verify != nullptr ? saved_verify : "";
    unsetenv("XLT_VERIFY_IR");
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE_STATS");
    setenv("XLT_TIER", "1", 1); /* tiering is opt-in since M1.22 */
    unsetenv("XLT_HOT_THRESHOLD");
    unsetenv("XLT_CHAIN_BUDGET");
    /* Debug-PC hooks disable the disk cache (their split is not part of the cache key), so a
     * leftover env from an earlier subtest would silently turn caching off here. */
    unsetenv("XLT_STOP_PC");
    unsetenv("XLT_WATCH_PC");
    unsetenv("XLT_PA_LOG_PC");
    unsetenv("XLT_P2_AFTER_PC");
    unsetenv("XLT_P2_AFTER_PC_OFF");
    setenv("XLT_CACHE_DIR", cache_dir.c_str(), 1);
    setenv("XLT_CACHE", "on", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1); /* compile all 200 cold funcs + 1 hot loop */

    auto run_workload = [&](uint16_t hot_delta, uint64_t *wall_ns_out, uint64_t *comp_ns_out,
                            CodeCacheStats *cs_out) -> uint64_t {
        GuestFixture f;
        f.setup_tables();
        constexpr uint32_t kFuncs = 200;
        const uint64_t fn_base = GuestFixture::kBase + 0x100000ULL;
        const uint64_t hot_fn = GuestFixture::kBase + 0x180000ULL;
        const uint64_t scratch_va = GuestFixture::kRwPage + 0x300ULL;

        for (uint32_t i = 0; i < kFuncs; i++) {
            const uint64_t fn_pc = fn_base + static_cast<uint64_t>(i) * 64ULL;
            f.write_code(fn_pc, {
                                    enc_ldr_uoff64(2, 22, 0),
                                    enc_add_imm(2, 2, static_cast<uint16_t>((i & 0x1fu) + 1u)),
                                    enc_add_reg64(0, 0, 2),
                                    enc_str_uoff64(2, 22, 0),
                                    kInsnRet,
                                });
        }
        f.write_code(hot_fn, {
                                 enc_ldr_uoff64(2, 22, 0),
                                 enc_add_imm(2, 2, hot_delta),
                                 enc_str_uoff64(2, 22, 0),
                                 enc_add_reg64(0, 0, 2),
                                 kInsnRet,
                             });

        std::vector<uint32_t> c;
        f.emit_enable_mmu(c);
        emit_mov64(c, 22, scratch_va);
        c.push_back(enc_movz(2, 1, 0));
        c.push_back(enc_str_uoff64(2, 22, 0));
        c.push_back(enc_movz(0, 0, 0));

        emit_mov64(c, 19, fn_base);
        emit_mov64(c, 20, kFuncs);
        const size_t l1 = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_add_imm(19, 19, 64));
        c.push_back(enc_sub_imm_s(20, 20, 1));
        c.push_back(enc_cbnz64(20, static_cast<int32_t>(l1) - static_cast<int32_t>(c.size())));

        emit_mov64(c, 19, hot_fn);
        emit_mov64(c, 20, 600ULL);
        const size_t l2 = c.size();
        c.push_back(enc_blr(19));
        c.push_back(enc_sub_imm_s(20, 20, 1));
        c.push_back(enc_cbnz64(20, static_cast<int32_t>(l2) - static_cast<int32_t>(c.size())));

        c.push_back(kInsnHltSemi);
        f.write_code(GuestFixture::kCodeAddr, c);

        CpuRegs regs{};
        Stats st{};
        std::string err;
        CHECK(f.run(&regs, &st, &err, cs_out, 0, wall_ns_out, comp_ns_out) == 0);
        return regs.exit_code;
    };

    /* (b) Cold Run 1 -> populates disk cache. */
    uint64_t w1 = 0, c1 = 0, w2 = 0, c2 = 0;
    CodeCacheStats cs1{}, cs2{};
    const uint64_t r1 = run_workload(3, &w1, &c1, &cs1);
    CHECK(cs1.disk_cache_hits == 0);
    CHECK(cs1.disk_cache_writes >= 200);

    /* (b)+(c) Warm Run 2 -> fresh Engine + fresh RAM address -> loads from pack.bin! */
    const uint64_t r2 = run_workload(3, &w2, &c2, &cs2);
    CHECK(r2 == r1);
    CHECK(cs2.disk_cache_hits >= 200);
    CHECK(cs2.disk_cache_writes == 0);
    CHECK(cs2.tier_promotions == 0); /* hot blocks loaded directly as tier-2! */
    CHECK(c2 * 5ULL < c1);           /* >=5x compile-time reduction on warm start */

    std::printf("  disk-cache cold(200+hot)   wall=%.1fms compile=%.1fms disk_hits=%llu writes=%llu\n",
                static_cast<double>(w1) / 1e6, static_cast<double>(c1) / 1e6,
                static_cast<unsigned long long>(cs1.disk_cache_hits),
                static_cast<unsigned long long>(cs1.disk_cache_writes));
    std::printf("  disk-cache warm(200+hot)   wall=%.1fms compile=%.1fms disk_hits=%llu writes=%llu\n",
                static_cast<double>(w2) / 1e6, static_cast<double>(c2) / 1e6,
                static_cast<unsigned long long>(cs2.disk_cache_hits),
                static_cast<unsigned long long>(cs2.disk_cache_writes));

    /* (d) Modify hot_fn code (hot_delta=7) -> content hash misses cleanly & returns new result! */
    uint64_t w3 = 0, c3 = 0;
    CodeCacheStats cs3{};
    const uint64_t r3 = run_workload(7, &w3, &c3, &cs3);
    CHECK(r3 != r1);
    CHECK(cs3.disk_cache_hits >= 200);   /* unchanged 200 funcs still hit */
    CHECK(cs3.disk_cache_writes >= 1);   /* modified hot_fn missed & recompiled */

    /* (e) XLT_CACHE=off bypasses disk cache completely. */
    setenv("XLT_CACHE", "off", 1);
    uint64_t w4 = 0, c4 = 0;
    CodeCacheStats cs4{};
    const uint64_t r4 = run_workload(3, &w4, &c4, &cs4);
    CHECK(r4 == r1);
    CHECK(cs4.disk_cache_hits == 0);
    CHECK(cs4.disk_cache_writes == 0);

    /* Inspect & clear temp cache dir cleanly. */
    DiskCacheInfo info = code_cache_inspect(cache_dir);
    CHECK(info.exists);
    CHECK(info.entries >= 200);
    CHECK(info.pack_bytes > 0);
    CHECK(code_cache_clear(cache_dir));
    DiskCacheInfo after = code_cache_inspect(cache_dir);
    CHECK(!after.exists);
    ::rmdir(cache_dir.c_str());

    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_CACHE_DIR");
    unsetenv("XLT_CACHE");
    if (saved_verify != nullptr)
        setenv("XLT_VERIFY_IR", saved_verify_val.c_str(), 1);
}

/* F1: a flat (MMU-off) access outside guest RAM and outside the machine's device windows must
 * raise a guest data abort, not a host MMIO access (which used to abort the whole run). */
void test_flat_bad_phys_data_abort()
{
    setenv("XLT_JIT_MMU", "0", 1);
    unsetenv("XLT_P2_FORCE");
    setenv("XLT_TIER", "1", 1); /* tiering is opt-in since M1.22 */
    unsetenv("XLT_CHAIN_BUDGET");

    GuestFixture f;
    g_host_writes = 0;

    const uint64_t bad_va = 0xfffffff9b9e27a80ULL;
    std::vector<uint32_t> c;
    emit_mov64(c, 20, GuestFixture::kVbarAddr);
    c.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
    c.push_back(kInsnIsb);
    /* 1) RAM store stays inline and must not fault. */
    emit_mov64(c, 3, GuestFixture::kRwPage + 0x100ULL);
    emit_mov64(c, 4, 0x1122334455667788ULL);
    c.push_back(enc_str_uoff64(4, 3, 0));
    /* 2) A known device window still reaches the host (PL011 data register). */
    emit_mov64(c, 1, 0x09000000ULL);
    c.push_back(enc_movz(0, 0x41, 0));
    c.push_back(enc_str_uoff32_reg(0, 1, 0));
    /* 3) An untranslated high-half VA must fault with FAR = bad_va, WnR = 1, DFSC = 6. */
    emit_mov64(c, 2, bad_va);
    const uint64_t fault_pc = GuestFixture::kCodeAddr + c.size() * 4;
    c.push_back(enc_str_uoff64(0, 2, 0));
    c.push_back(enc_movz(0, 0x0, 0));
    c.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kCodeAddr, c);

    std::vector<uint32_t> h;
    emit_mov64(h, 24, GuestFixture::kRwPage);
    h.push_back(enc_mrs(1, 0, 5, 2, 0, 27)); /* ESR_EL1 */
    h.push_back(enc_str_uoff64(27, 24, 0));
    h.push_back(enc_mrs(1, 0, 6, 0, 0, 27)); /* FAR_EL1 */
    h.push_back(enc_str_uoff64(27, 24, 8));
    h.push_back(enc_mrs(1, 0, 4, 0, 1, 27)); /* ELR_EL1 */
    h.push_back(enc_str_uoff64(27, 24, 16));
    h.push_back(enc_ldr_uoff64(25, 24, 0xf00));
    h.push_back(0x91000739u); /* add x25, x25, #1 */
    h.push_back(enc_str_uoff64(25, 24, 0xf00));
    h.push_back(enc_movz(0, 0xbad, 0));
    h.push_back(kInsnHltSemi);
    f.write_code(GuestFixture::kVbarAddr + 0x200ULL, h);

    CpuRegs regs{};
    Stats st{};
    CodeCacheStats cs{};
    std::string err;
    CHECK(f.run(&regs, &st, &err, &cs, 100000) == 0);
    CHECK(regs.exit_code == 0xbadULL);
    CHECK(g_host_writes == 1);                                  /* only the PL011 store */
    CHECK(f.read_u64(GuestFixture::kRwPage + 0x100) == 0x1122334455667788ULL);
    const uint64_t esr = f.read_u64(GuestFixture::kRwPage + 0);
    CHECK(((esr >> 26) & 0x3f) == 0x25);                        /* Data Abort, same EL */
    CHECK(((esr >> 6) & 1) == 1);                               /* WnR */
    CHECK((esr & 0x3f) == 0x06);                                /* translation fault, level 2 */
    CHECK(f.read_u64(GuestFixture::kRwPage + 8) == bad_va);     /* FAR_EL1 */
    CHECK(f.read_u64(GuestFixture::kRwPage + 16) == fault_pc);  /* ELR_EL1 */
}

} // namespace

int main()
{
    test_fault_handoff_and_fallbacks();
    test_dc_zva();
    test_backward_loop_irq_budget_and_gic_decouple();
    test_default_on_and_opt_out();
    test_cross_page_splitting();
    test_epoch_and_resource_tracker_reclaim();
    test_ic_iallu_preserves_unchanged_and_catches_midpage_smc();
    test_page_attribute_changes();
    test_code_cache_microbench();
    test_softtlb_invalidation_and_mmu_off();
    test_exclusive_pa_aliasing();
    test_softtlb_mmu_throughput_bench();
    test_ic_ivau_selective_and_smc();
    test_tlbi_invalidates_stale_translation();
    test_timer_rearm_past_deadline();
    test_diag_stop_pc_and_halt();
    test_diag_stop_pc_inside_block();
    test_direct_block_chaining_and_invalidation();
    test_tier0_cold_filter_and_boot_storm();
    test_p35_stlb_dedup_and_vec_coalesce();
    test_p35_direct_static_chaining();
    test_p35_lazy_flags_and_reg_passing();
    test_t249_persistent_code_cache();
    test_flat_bad_phys_data_abort();

    if (g_failures != 0) {
        std::fprintf(stderr, "jit_mmu_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("jit_mmu_test: %d checks passed\n", g_checks);
    return 0;
}
