// SPDX-License-Identifier: MIT
/*
 * p2_vecld_mmu_test.cpp — WP1 differential & fault-atomicity tests for direct_jit kVecLd
 * and scalar FP SCVTF/UCVTF under MMU-on (XLT_JIT_MMU=1 XLT_DIRECT_JIT=1).
 *
 * Matrix covered (each sub-test compares P2 interpreter vs direct_jit under MMU-on):
 *  1) Single LDR/LDUR B/H/S/D/Q (1/2/4/8/16 bytes) + upper 64-bit zeroing for <16 bytes.
 *  2) Pair LDP/LDNP S/D/Q (4/8/16 byte pairs), including unaligned addresses.
 *  3) Pre-index, post-index, register-offset ([Xn, Xm, LSL #4], [Xn, Wm, UXTW]), Rn=SP.
 *  4) Cross-4K-page loads (2nd page mapped & cold in SoftTLB), and 2nd-page unmapped
 *     Data Abort fault atomicity (exact ELR_EL1/FAR_EL1/ESR_EL1, NO writeback on fault).
 *  5) EL0 execution (mode=3, TTBR0) and TTBR1 high-half access (bit 55 = 1).
 *  6) 32-bit negative SCVTF/UCVTF (Wn -> Dd/Sd/Hd, plus fixed-point fbits) regression.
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

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void test_semihost(void *, CpuRegs *regs)
{
    regs->halted = 1;
    regs->exit_code = regs->x[0];
}
[[noreturn]] void test_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "UNEXPECTED FATAL (%d): %s\n", code, msg);
    std::exit(code != 0 ? code : 70);
}

constexpr uint32_t kInsnEret = 0xd69f03e0u;
constexpr uint32_t kInsnIsb = 0xd5033fdfu;
constexpr uint32_t kInsnDsbSy = 0xd5033f9fu;
constexpr uint32_t kInsnHltSemi = 0xd45e0000u;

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
uint32_t enc_str_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_ldr_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_svc(uint16_t imm16)
{
    return 0xd4000001u | (static_cast<uint32_t>(imm16) << 5);
}

void emit_mov64(std::vector<uint32_t> &c, uint32_t rd, uint64_t val)
{
    c.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu)
        c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu)
        c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu)
        c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}

struct MmuFixture {
    static constexpr uint64_t kBase = 0x40000000ULL;
    static constexpr uint64_t kSize = 4ULL << 20; /* 4 MiB */
    static constexpr uint64_t kCodeAddr = kBase + 0x1000ULL;
    static constexpr uint64_t kEl0CodeAddr = kBase + 0x2000ULL;
    static constexpr uint64_t kVbarAddr = kBase + 0x8000ULL;
    static constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
    static constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
    static constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
    static constexpr uint64_t kLogPage = kBase + 0x20000ULL;
    static constexpr uint64_t kDataPage0 = kBase + 0x21000ULL;
    static constexpr uint64_t kDataPage1 = kBase + 0x22000ULL;
    static constexpr uint64_t kUnmappedPage = kBase + 0x23000ULL;
    static constexpr uint64_t kStackTop = kBase + 0x30000ULL;
    /* TTBR1 high-half alias of kBase (39-bit VA: 0xffffff8040000000) */
    static constexpr uint64_t kHiBase = 0xffffff8000000000ULL | kBase;

    uint8_t *ram_buf = nullptr;
    HostOps ops{};

    MmuFixture()
    {
        if (::posix_memalign(reinterpret_cast<void **>(&ram_buf), 4096, kSize) != 0 || !ram_buf) {
            std::abort();
        }
        std::memset(ram_buf, 0, kSize);
        ops.ram = ram_buf;
        ops.ram_base = kBase;
        ops.ram_size = kSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.semihost = test_semihost;
        ops.fatal = test_fatal;
        setup_tables();
        fill_data_pattern();
    }
    ~MmuFixture() { std::free(ram_buf); }
    MmuFixture(const MmuFixture &) = delete;
    MmuFixture &operator=(const MmuFixture &) = delete;

    uint8_t *ram_data() { return ram_buf; }
    const uint8_t *ram_data() const { return ram_buf; }

    void write_u64(uint64_t addr, uint64_t v)
    {
        std::memcpy(ram_buf + (addr - kBase), &v, 8);
    }
    uint64_t read_u64(uint64_t addr) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram_buf + (addr - kBase), 8);
        return v;
    }
    void write_code(uint64_t addr, const std::vector<uint32_t> &insns)
    {
        for (size_t i = 0; i < insns.size(); ++i) {
            uint32_t w = insns[i];
            std::memcpy(ram_buf + (addr - kBase) + i * 4, &w, 4);
        }
    }

    void fill_data_pattern()
    {
        for (uint64_t off = 0; off < 0x2000ULL; ++off) {
            const uint8_t b = static_cast<uint8_t>(((off * 37ULL + 0x5aULL) ^ (off >> 5)) & 0xffu);
            ram_buf[static_cast<size_t>((kDataPage0 - kBase) + off)] = b;
        }
        /* Stack data for SP-based loads */
        for (uint64_t off = 0; off < 0x200ULL; ++off) {
            ram_buf[static_cast<size_t>((kStackTop - 0x200ULL - kBase) + off)] =
                static_cast<uint8_t>((0xa1u + off * 13u) & 0xffu);
        }
    }

    void setup_tables()
    {
        /* 39-bit VA (T0SZ=25, T1SZ=25, TG0=4K, TG1=4K). */
        write_u64(kL1Addr + 1 * 8, kL2Addr | 3ULL);
        write_u64(kL2Addr + 0 * 8, kL3Addr | 3ULL);
        for (uint64_t i = 0; i < 512; ++i) {
            uint64_t pa = kBase + i * 0x1000ULL;
            /* AF=1, ISH, page; grant EL0 (AP[1]=1) only on EL0 code & data pages
             * (ARMv8 makes EL0-writable pages implicitly PXN for EL1 execution). */
            uint64_t desc = pa | (1ULL << 10) | (3ULL << 8) | 3ULL;
            if (pa == kEl0CodeAddr || pa == kDataPage0 || pa == kDataPage1)
                desc |= (1ULL << 6);
            if (pa == kUnmappedPage)
                desc = 0;
            write_u64(kL3Addr + i * 8, desc);
        }
    }

    void emit_enable_mmu(std::vector<uint32_t> &c)
    {
        emit_mov64(c, 20, kVbarAddr);
        c.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
        emit_mov64(c, 20, 0x00000000000000ffULL);
        c.push_back(enc_msr(1, 0, 10, 2, 0, 20)); /* MAIR_EL1 */
        /* T0SZ=25 (bits 5:0), T1SZ=25 (bits 21:16), TG1=4K (2 << 30) */
        emit_mov64(c, 20, 25ULL | (25ULL << 16) | (2ULL << 30));
        c.push_back(enc_msr(1, 0, 2, 0, 2, 20));  /* TCR_EL1 */
        emit_mov64(c, 20, kL1Addr);
        c.push_back(enc_msr(1, 0, 2, 0, 0, 20));  /* TTBR0_EL1 */
        c.push_back(enc_msr(1, 0, 2, 0, 1, 20));  /* TTBR1_EL1 */
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        c.push_back(enc_mrs(1, 0, 1, 0, 0, 20));
        emit_mov64(c, 21, 1ULL);
        c.push_back(0xaa150294u);
        c.push_back(enc_msr(1, 0, 1, 0, 0, 20));  /* SCTLR_EL1.M = 1 */
        c.push_back(kInsnIsb);
    }

    void install_sync_handlers()
    {
        /* EL1h sync handler (+0x200): record ESR/FAR/ELR/X10, advance ELR+=4, ERET */
        std::vector<uint32_t> h;
        emit_mov64(h, 24, kLogPage);
        h.push_back(enc_ldr_uoff64(25, 24, 0xf00));
        h.push_back(0xd37ae73au); /* lsl x26, x25, #6 */
        h.push_back(0x8b1a031au); /* add x26, x24, x26 */
        h.push_back(enc_mrs(1, 0, 5, 2, 0, 27)); /* ESR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 0));
        h.push_back(enc_mrs(1, 0, 6, 0, 0, 27)); /* FAR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 8));
        h.push_back(enc_mrs(1, 0, 4, 0, 1, 27)); /* ELR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 16));
        h.push_back(enc_str_uoff64(10, 26, 24)); /* x10 (base reg at fault time) */
        h.push_back(enc_add_imm(28, 27, 4));
        h.push_back(enc_msr(1, 0, 4, 0, 1, 28));
        h.push_back(enc_add_imm(25, 25, 1));
        h.push_back(enc_str_uoff64(25, 24, 0xf00));
        h.push_back(kInsnEret);
        write_code(kVbarAddr + 0x200ULL, h);

        /* Lower-EL AArch64 sync handler (+0x400): on SVC #0x1, halt via semihost */
        std::vector<uint32_t> h0;
        h0.push_back(kInsnHltSemi);
        write_code(kVbarAddr + 0x400ULL, h0);
    }

    CpuRegs run(bool use_direct)
    {
        unsetenv("XLT_P2_FORCE");
        setenv("XLT_CACHE", "off", 1);
        setenv("XLT_JIT_MMU", use_direct ? "1" : "0", 1);
        setenv("XLT_DIRECT_JIT", use_direct ? "1" : "0", 1);
        if (!use_direct)
            setenv("XLT_P2_FORCE", "1", 1);

        CpuRegs regs{};
        regs.pc = kCodeAddr;
        regs.sp = kStackTop - 0x100ULL;
        for (int i = 0; i < 32; ++i) {
            regs.v[i].lo = 0xdeadbeef00000000ULL | static_cast<uint64_t>(i);
            regs.v[i].hi = 0xcafebabe00000000ULL | static_cast<uint64_t>(i);
        }

        LibXlt engine(ops);
        std::string err;
        CHECK(engine.init(&err));
        Stats st{};
        const int rc = engine.run(&regs, 200000, false, &st, &err);
        if (rc != 0)
            std::fprintf(stderr, "run(direct=%d) failed: %s\n", use_direct ? 1 : 0, err.c_str());
        CHECK(rc == 0);
        unsetenv("XLT_P2_FORCE");
        return regs;
    }
};

void compare_regs(const char *tag, const CpuRegs &ref, const CpuRegs &got)
{
    for (int i = 0; i < 31; ++i) {
        if (ref.x[i] != got.x[i]) {
            std::fprintf(stderr, "%s: x%d mismatch ref=%016llx got=%016llx\n", tag, i,
                         (unsigned long long)ref.x[i], (unsigned long long)got.x[i]);
            g_failures++;
        }
        g_checks++;
    }
    if (ref.sp != got.sp) {
        std::fprintf(stderr, "%s: sp mismatch ref=%016llx got=%016llx\n", tag,
                     (unsigned long long)ref.sp, (unsigned long long)got.sp);
        g_failures++;
    }
    g_checks++;
    for (int i = 0; i < 32; ++i) {
        if (ref.v[i].lo != got.v[i].lo || ref.v[i].hi != got.v[i].hi) {
            std::fprintf(stderr, "%s: v%d mismatch ref=%016llx:%016llx got=%016llx:%016llx\n", tag,
                         i, (unsigned long long)ref.v[i].hi, (unsigned long long)ref.v[i].lo,
                         (unsigned long long)got.v[i].hi, (unsigned long long)got.v[i].lo);
            g_failures++;
        }
        g_checks++;
    }
}

void test_vecld_matrix()
{
    MmuFixture f_p2, f_jit;
    std::vector<uint32_t> c;
    f_p2.emit_enable_mmu(c);

    /* X1 = kDataPage0, X2 = 3 (small index), X3 = 0x0000000100000002 (test UXTW ignores top 32) */
    emit_mov64(c, 1, MmuFixture::kDataPage0);
    emit_mov64(c, 2, 3ULL);
    emit_mov64(c, 3, 0x0000000100000002ULL);
    /* 1) Single LDR uoff: B/H/S/D/Q into V0..V4 (verifies upper 64-bit zeroing for B/H/S/D!) */
    c.push_back(0x3d401c20u); /* ldr b0, [x1, #7] */
    c.push_back(0x7d401021u); /* ldr h1, [x1, #8] */
    c.push_back(0xbd400c22u); /* ldr s2, [x1, #12] */
    c.push_back(0xfd401023u); /* ldr d3, [x1, #32] */
    c.push_back(0x3dc01024u); /* ldr q4, [x1, #64] */
    /* 2) Unaligned LDUR + unaligned LDP/LDNP S/D/Q into V5..V12 */
    emit_mov64(c, 4, MmuFixture::kDataPage0 + 0x103ULL); /* unaligned! */
    c.push_back(0x3cc05085u); /* ldur q5, [x4, #5] */
    c.push_back(0x2d401c86u); /* ldp s6, s7, [x4] */
    c.push_back(0x6d412488u); /* ldp d8, d9, [x4, #16] */
    c.push_back(0xad412c8au); /* ldp q10, q11, [x4, #32] */
    c.push_back(0xac40348cu); /* ldnp q12, q13, [x4] */
    /* 3) Pre-index, post-index, register-offset, and Rn=SP */
    emit_mov64(c, 5, MmuFixture::kDataPage0 + 0x200ULL);
    c.push_back(0x3dc20caeu); /* ldr q14, [x5, #32]! (pre-index) */
    emit_mov64(c, 6, MmuFixture::kDataPage0 + 0x240ULL);
    c.push_back(0x3dc104cfu); /* ldr q15, [x6], #16 (post-index) */
    emit_mov64(c, 7, MmuFixture::kDataPage0 + 0x280ULL);
    c.push_back(0xacc144f0u); /* ldp q16, q17, [x7], #32 (pair post-index) */
    c.push_back(0x3ce27832u); /* ldr q18, [x1, x2, lsl #4] (reg-offset LSL #4) */
    c.push_back(0x3ce35833u); /* ldr q19, [x1, w3, uxtw #4] (reg-offset UXTW #4) */
    c.push_back(0xad4057f4u); /* ldp q20, q21, [sp] (Rn=SP) */
    c.push_back(0xacc15ff6u); /* ldp q22, q23, [sp], #32 (Rn=SP post-index!) */
    /* 4) Cross-4K-page (kDataPage0+0xff8 -> crosses into kDataPage1, cold in SoftTLB!) */
    emit_mov64(c, 8, MmuFixture::kDataPage0 + 0xff8ULL);
    c.push_back(0x3dc00118u); /* ldr q24, [x8] (crosses 4K boundary) */
    emit_mov64(c, 9, MmuFixture::kDataPage0 + 0xff0ULL);
    c.push_back(0xad406939u); /* ldp q25, q26, [x9] (first Q page0, second Q page1) */
    /* 5) TTBR1 high-half access (bit 55 = 1) */
    emit_mov64(c, 11, MmuFixture::kHiBase + 0x21040ULL);
    c.push_back(0x3dc0017bu); /* ldr q27, [x11] */
    c.push_back(0xad41757cu); /* ldp q28, q29, [x11, #32] */

    emit_mov64(c, 0, 0);
    c.push_back(kInsnHltSemi);

    f_p2.write_code(MmuFixture::kCodeAddr, c);
    f_jit.write_code(MmuFixture::kCodeAddr, c);

    CpuRegs r_p2 = f_p2.run(false);
    CpuRegs r_jit = f_jit.run(true);
    compare_regs("vecld_matrix", r_p2, r_jit);
}

void test_vecld_crosspage_fault_atomicity()
{
    MmuFixture f_p2, f_jit;
    f_p2.install_sync_handlers();
    f_jit.install_sync_handlers();

    std::vector<uint32_t> c;
    f_p2.emit_enable_mmu(c);

    /* X10 = kDataPage1 + 0xff8: first 8 bytes mapped, next 8 bytes in kUnmappedPage -> fault!
     * Use post-index LDR Q0, [X10], #16: on fault, X10 MUST NOT be updated! */
    emit_mov64(c, 10, MmuFixture::kDataPage1 + 0xff8ULL);
    const uint64_t fault_pc1 = MmuFixture::kCodeAddr + c.size() * 4ULL;
    c.push_back(0x3dc10540u); /* ldr q0, [x10], #16 */
    /* Second fault: LDP Q2, Q3, [X10], #32 starting at kDataPage1 + 0xff0 (Q2 mapped, Q3 unmapped!) */
    emit_mov64(c, 10, MmuFixture::kDataPage1 + 0xff0ULL);
    const uint64_t fault_pc2 = MmuFixture::kCodeAddr + c.size() * 4ULL;
    c.push_back(0xacc10d42u); /* ldp q2, q3, [x10], #32 */

    emit_mov64(c, 0, 0);
    c.push_back(kInsnHltSemi);

    f_p2.write_code(MmuFixture::kCodeAddr, c);
    f_jit.write_code(MmuFixture::kCodeAddr, c);

    CpuRegs r_p2 = f_p2.run(false);
    CpuRegs r_jit = f_jit.run(true);

    CHECK(f_jit.read_u64(MmuFixture::kLogPage + 0xf00) == 2);
    CHECK(f_p2.read_u64(MmuFixture::kLogPage + 0xf00) == 2);
    for (uint64_t slot = 0; slot < 2; ++slot) {
        const uint64_t base = MmuFixture::kLogPage + slot * 64ULL;
        const uint64_t p_esr = f_p2.read_u64(base + 0), j_esr = f_jit.read_u64(base + 0);
        const uint64_t p_far = f_p2.read_u64(base + 8), j_far = f_jit.read_u64(base + 8);
        const uint64_t p_elr = f_p2.read_u64(base + 16), j_elr = f_jit.read_u64(base + 16);
        const uint64_t p_x10 = f_p2.read_u64(base + 24), j_x10 = f_jit.read_u64(base + 24);
        CHECK(p_esr == j_esr);
        CHECK(p_far == j_far);
        CHECK(p_elr == j_elr);
        CHECK(p_elr == (slot == 0 ? fault_pc1 : fault_pc2));
        /* Base register X10 MUST NOT have been written back when fault fired */
        CHECK(j_x10 == (slot == 0 ? (MmuFixture::kDataPage1 + 0xff8ULL)
                                  : (MmuFixture::kDataPage1 + 0xff0ULL)));
        CHECK(p_x10 == j_x10);
    }
    /* Q0 must be untouched by the faulting single LDR Q0 */
    CHECK(r_jit.v[0].lo == r_p2.v[0].lo && r_jit.v[0].hi == r_p2.v[0].hi);
}

void test_vecld_el0()
{
    MmuFixture f_p2, f_jit;
    f_p2.install_sync_handlers();
    f_jit.install_sync_handlers();

    /* EL1 prologue enables MMU and ERETs to EL0 at kEl0CodeAddr */
    std::vector<uint32_t> c;
    f_p2.emit_enable_mmu(c);
    emit_mov64(c, 20, MmuFixture::kEl0CodeAddr);
    c.push_back(enc_msr(1, 0, 4, 0, 1, 20)); /* ELR_EL1 */
    emit_mov64(c, 20, 0ULL);                 /* SPSR_EL1 = EL0t */
    c.push_back(enc_msr(1, 0, 4, 0, 0, 20));
    emit_mov64(c, 20, MmuFixture::kStackTop - 0x100ULL);
    c.push_back(enc_msr(1, 0, 4, 1, 0, 20)); /* SP_EL0 */
    c.push_back(kInsnEret);
    f_p2.write_code(MmuFixture::kCodeAddr, c);
    f_jit.write_code(MmuFixture::kCodeAddr, c);

    /* EL0 payload: LDNP/LDP/LDR + SVC exit */
    std::vector<uint32_t> u;
    emit_mov64(u, 1, MmuFixture::kDataPage0 + 0x401ULL);
    u.push_back(0xac400420u); /* ldnp q0, q1, [x1] */
    u.push_back(0x3dc00022u); /* ldr q2, [x1] */
    u.push_back(0xfd400423u); /* ldr d3, [x1, #8] */
    u.push_back(0xbd400024u); /* ldr s4, [x1] */
    u.push_back(enc_svc(1));
    f_p2.write_code(MmuFixture::kEl0CodeAddr, u);
    f_jit.write_code(MmuFixture::kEl0CodeAddr, u);

    CpuRegs r_p2 = f_p2.run(false);
    CpuRegs r_jit = f_jit.run(true);
    compare_regs("vecld_el0", r_p2, r_jit);
}

void test_scvtf_ucvtf_32bit_negative()
{
    MmuFixture f_p2, f_jit;
    std::vector<uint32_t> c;
    f_p2.emit_enable_mmu(c);

    /* Load negative 32-bit values into W1..W4 and convert with SCVTF / UCVTF */
    emit_mov64(c, 1, 0x00000000ffffffffULL); /* W1 = -1 */
    emit_mov64(c, 2, 0x0000000080000000ULL); /* W2 = INT32_MIN */
    emit_mov64(c, 3, 0x00000000ffffffd6ULL); /* W3 = -42 */
    emit_mov64(c, 4, 0xffffffffffffffd6ULL); /* X4 = -42 */
    c.push_back(0x1e620020u); /* scvtf d0, w1 (-1.0) */
    c.push_back(0x1e220021u); /* scvtf s1, w1 (-1.0f) */
    c.push_back(0x1e620042u); /* scvtf d2, w2 (-2147483648.0) */
    c.push_back(0x1e630023u); /* ucvtf d3, w1 (4294967295.0) */
    c.push_back(0x1e620064u); /* scvtf d4, w3 (-42.0) */
    c.push_back(0x9e620085u); /* scvtf d5, x4 (-42.0) */
    c.push_back(0x1e42f066u); /* scvtf d6, w3, #4 (fixed-point -42 / 16 = -2.625) */
    c.push_back(0x1e02f067u); /* scvtf s7, w3, #4 (float -2.625f) */

    emit_mov64(c, 0, 0);
    c.push_back(kInsnHltSemi);

    f_p2.write_code(MmuFixture::kCodeAddr, c);
    f_jit.write_code(MmuFixture::kCodeAddr, c);

    CpuRegs r_p2 = f_p2.run(false);
    CpuRegs r_jit = f_jit.run(true);
    compare_regs("scvtf_32bit_neg", r_p2, r_jit);
    /* Explicitly verify D0 == -1.0 (0xbff0000000000000) */
    CHECK(r_jit.v[0].lo == 0xbff0000000000000ULL && r_jit.v[0].hi == 0);
}

} // namespace

int main()
{
    test_vecld_matrix();
    test_vecld_crosspage_fault_atomicity();
    test_vecld_el0();
    test_scvtf_ucvtf_32bit_negative();
    std::printf("p2_vecld_mmu_test: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
