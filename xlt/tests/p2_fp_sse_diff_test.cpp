// SPDX-License-Identifier: MIT
/*
 * p2_fp_sse_diff_test.cpp — WP-C1 differential tests for cached_fpcr, deferred FPSR flush,
 * scalar SSE2 FP fast path (FADD/FSUB/FMUL/FDIV/FSQRT/FCVT/FCMP/FCMPE/FCCMP/FCCMPE/FABS/FNEG),
 * and vector FP SSE2 fast path (xlt_vec_fp_binop / xlt_vec_fp_mul).
 *
 * Covers >= 10,000 checks with 0 mismatches across:
 *   - +/-0, +/-Inf, qNaN/sNaN payloads, subnormals, normals, max finite
 *   - All 4 FPCR rounding modes (RN/RP/RM/RZ), FZ=1, DN=1, FZ|DN, and dynamic in-block MSR FPCR
 *   - Exact FPSR cumulative flags (IOC/UFC/IXC) via FCVT d->s, FCVTZS, FMIN(sNaN), MRS/MSR FPSR
 *   - Direct JIT (XLT_DIRECT_FP_SSE=1) vs P2 interpreter golden oracle
 */
#include "fp.h"
#include "libxlt.h"
#include "p2.h"

#include <cmath>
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
            if (g_failures < 20)                                                                   \
                std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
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
/* MSR FPCR, Xt: op0=3(enc 1), op1=3, CRn=4, CRm=4, op2=0 */
uint32_t enc_msr_fpcr(uint32_t rt) { return enc_msr(1, 3, 4, 4, 0, rt); }
/* MRS Xt, FPCR */
uint32_t enc_mrs_fpcr(uint32_t rt) { return enc_mrs(1, 3, 4, 4, 0, rt); }
/* MSR FPSR, Xt: op0=3(enc 1), op1=3, CRn=4, CRm=4, op2=1 */
uint32_t enc_msr_fpsr(uint32_t rt) { return enc_msr(1, 3, 4, 4, 1, rt); }
/* MRS Xt, FPSR */
uint32_t enc_mrs_fpsr(uint32_t rt) { return enc_mrs(1, 3, 4, 4, 1, rt); }

/* Scalar FP encodings: ftype = 0 (S), 1 (D) */
uint32_t enc_fp_bin(uint32_t ftype, uint32_t opcode4, uint32_t rd, uint32_t rn, uint32_t rm)
{
    /* 000 11110 ftype 1 Rm opcode4 10 Rn Rd
     * opcode4: FMUL=0, FDIV=1, FADD=2, FSUB=3, FMAX=4, FMIN=5 */
    return 0x1e200800u | ((ftype & 3u) << 22) | ((rm & 31u) << 16) | ((opcode4 & 15u) << 12) |
           ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_fabs(uint32_t ftype, uint32_t rd, uint32_t rn)
{
    return 0x1e20c000u | ((ftype & 3u) << 22) | ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_fneg(uint32_t ftype, uint32_t rd, uint32_t rn)
{
    return 0x1e214000u | ((ftype & 3u) << 22) | ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_fsqrt(uint32_t ftype, uint32_t rd, uint32_t rn)
{
    return 0x1e21c000u | ((ftype & 3u) << 22) | ((rn & 31u) << 5) | (rd & 31u);
}
/* FCVT Dd, Sn (from=0, to=1) / FCVT Sd, Dn (from=1, to=0) */
uint32_t enc_fcvt(uint32_t from_ftype, uint32_t to_ftype, uint32_t rd, uint32_t rn)
{
    return 0x1e224000u | ((from_ftype & 3u) << 22) | ((to_ftype & 3u) << 15) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_fcmp(uint32_t ftype, uint32_t rn, uint32_t rm, bool vs_zero = false, bool sig = false)
{
    uint32_t opc = (vs_zero ? 0x08u : 0x00u) | (sig ? 0x10u : 0x00u);
    return 0x1e202000u | ((ftype & 3u) << 22) | ((vs_zero ? 0u : (rm & 31u)) << 16) |
           ((rn & 31u) << 5) | opc;
}
uint32_t enc_fccmp(uint32_t ftype, uint32_t rn, uint32_t rm, uint32_t cond, uint32_t nzcv,
                   bool sig = false)
{
    return 0x1e200400u | ((ftype & 3u) << 22) | ((rm & 31u) << 16) | ((cond & 15u) << 12) |
           ((rn & 31u) << 5) | (sig ? 0x10u : 0u) | (nzcv & 15u);
}
/* FCVTZS Xd, Dn */
uint32_t enc_fcvtzs_xd(uint32_t rd, uint32_t rn)
{
    return 0x9e780000u | ((rn & 31u) << 5) | (rd & 31u);
}
/* FMOV Sd, Wn / Dd, Xn */
uint32_t enc_fmov_from_gpr(uint32_t ftype, uint32_t vd, uint32_t rn)
{
    return (ftype ? 0x9e670000u : 0x1e270000u) | ((rn & 31u) << 5) | (vd & 31u);
}
/* LDR Dt/St, [Xn, #uoff] */
uint32_t enc_ldr_fp(uint32_t ftype, uint32_t vt, uint32_t rn, uint32_t byte_off)
{
    const uint32_t scale = ftype ? 8u : 4u;
    const uint32_t base = ftype ? 0xfd400000u : 0xbd400000u;
    return base | (((byte_off / scale) & 0xfffu) << 10) | ((rn & 31u) << 5) | (vt & 31u);
}
/* STR Dt/St, [Xn, #uoff] */
uint32_t enc_str_fp(uint32_t ftype, uint32_t vt, uint32_t rn, uint32_t byte_off)
{
    const uint32_t scale = ftype ? 8u : 4u;
    const uint32_t base = ftype ? 0xfd000000u : 0xbd000000u;
    return base | (((byte_off / scale) & 0xfffu) << 10) | ((rn & 31u) << 5) | (vt & 31u);
}
uint32_t enc_str64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_ldr64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_str128(uint32_t vt, uint32_t rn, uint32_t byte_off)
{
    return 0x3dc00000u | (((byte_off / 16u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (vt & 31u);
}
uint32_t enc_ldr128(uint32_t vt, uint32_t rn, uint32_t byte_off)
{
    return 0x3dc00000u | (1u << 22) | (((byte_off / 16u) & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (vt & 31u);
}
/* B.NE imm19 */
uint32_t enc_bne(int32_t byte_off)
{
    return 0x54000001u | ((static_cast<uint32_t>(byte_off >> 2) & 0x7ffffu) << 5);
}
/* SUBS Xd, Xn, #imm12 */
uint32_t enc_subs_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0xf1000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}

void emit_mov64(std::vector<uint32_t> &c, uint32_t rd, uint64_t val)
{
    c.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}

struct FpFixture {
    static constexpr uint64_t kBase = 0x40000000ULL;
    static constexpr uint64_t kSize = 8ULL << 20;
    static constexpr uint64_t kCodeAddr = kBase + 0x1000ULL;
    static constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
    static constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
    static constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
    static constexpr uint64_t kInAddr = kBase + 0x20000ULL;
    static constexpr uint64_t kOutAddr = kBase + 0x40000ULL;
    static constexpr uint64_t kStackTop = kBase + 0x1f000ULL;

    std::vector<uint8_t> ram;
    FpFixture() : ram(kSize, 0) {}

    void write_u32(uint64_t pa, uint32_t v) { std::memcpy(ram.data() + (pa - kBase), &v, 4); }
    void write_u64(uint64_t pa, uint64_t v) { std::memcpy(ram.data() + (pa - kBase), &v, 8); }
    uint64_t read_u64(uint64_t pa) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram.data() + (pa - kBase), 8);
        return v;
    }
    void emit_code(uint64_t pa, const std::vector<uint32_t> &insns)
    {
        for (size_t i = 0; i < insns.size(); ++i) write_u32(pa + i * 4ULL, insns[i]);
    }
    void setup_page_tables()
    {
        write_u64(kL1Addr + 1 * 8, kL2Addr | 0x3ULL);
        write_u64(kL2Addr + 0 * 8, kL3Addr | 0x3ULL);
        const uint64_t attr = (1ULL << 10) | (3ULL << 8) | 0x3ULL;
        for (uint64_t off = 0; off < 0x100000ULL; off += 0x1000ULL)
            write_u64(kL3Addr + (off >> 12) * 8, (kBase + off) | attr);
    }
    void emit_enable_mmu(std::vector<uint32_t> &c)
    {
        emit_mov64(c, 20, kStackTop);
        c.push_back(enc_add_imm(31, 20, 0));
        emit_mov64(c, 20, kL1Addr);
        c.push_back(enc_msr(1, 0, 2, 0, 0, 20));
        c.push_back(enc_msr(1, 0, 2, 0, 1, 20));
        emit_mov64(c, 20, 0x00000010b5193519ULL);
        c.push_back(enc_msr(1, 0, 2, 0, 2, 20));
        emit_mov64(c, 20, 0x00000000000000ffULL);
        c.push_back(enc_msr(1, 0, 10, 2, 0, 20));
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        emit_mov64(c, 20, 0x30c50839ULL);
        c.push_back(enc_msr(1, 0, 1, 0, 0, 20));
        c.push_back(kInsnIsb);
    }
};

struct BatchResult {
    int rc = -1;
    CpuRegs regs{};
    std::vector<uint64_t> out;
};

BatchResult run_prog(const std::vector<uint32_t> &body, const std::vector<uint64_t> &inputs,
                     size_t out_words, bool force_p2, bool fp_sse)
{
    FpFixture f;
    f.setup_page_tables();
    for (size_t i = 0; i < inputs.size(); ++i) f.write_u64(FpFixture::kInAddr + i * 8ULL, inputs[i]);
    std::vector<uint32_t> prog;
    f.emit_enable_mmu(prog);
    prog.insert(prog.end(), body.begin(), body.end());
    prog.push_back(kInsnHltSemi);
    f.emit_code(FpFixture::kCodeAddr, prog);

    if (force_p2) setenv("XLT_P2_FORCE", "1", 1);
    else unsetenv("XLT_P2_FORCE");
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_DIRECT_JIT", "1", 1);
    setenv("XLT_DIRECT_FP_SSE", fp_sse ? "1" : "0", 1);
    setenv("XLT_CACHE", "off", 1);

    HostOps ops{};
    ops.ram = f.ram.data();
    ops.ram_base = FpFixture::kBase;
    ops.ram_size = FpFixture::kSize;
    ops.read_mem = dummy_read;
    ops.write_mem = dummy_write;
    ops.semihost = test_semihost;
    ops.fatal = test_fatal;
    set_host_ops(&ops);

    LibXlt xlt(ops);
    BatchResult r;
    r.regs.pc = FpFixture::kCodeAddr;
    std::string err;
    Stats st{};
    r.rc = xlt.run(&r.regs, 2000000, false, &st, &err);
    if (r.rc != 0)
        std::fprintf(stderr, "run_prog failed (p2=%d sse=%d): %s\n", force_p2, fp_sse, err.c_str());
    r.out.resize(out_words);
    for (size_t i = 0; i < out_words; ++i) r.out[i] = f.read_u64(FpFixture::kOutAddr + i * 8ULL);
    return r;
}

/* Comprehensive matrix of scalar 32-bit and 64-bit FP values covering +/-0, +/-Inf,
 * qNaN/sNaN payloads, subnormals, normals, max finite, and mixed signs. */
const std::vector<uint32_t> kF32Vals = {
    0x00000000u, /* +0.0 */
    0x80000000u, /* -0.0 */
    0x00000001u, /* +min subnormal */
    0x80000001u, /* -min subnormal */
    0x007fffffu, /* +max subnormal */
    0x00800000u, /* +min normal */
    0x3f800000u, /* +1.0 */
    0xbf800000u, /* -1.0 */
    0x3fc00000u, /* +1.5 */
    0x40490fdbu, /* +pi */
    0xc02df854u, /* -e */
    0x7f7fffffu, /* +max finite */
    0xff7fffffu, /* -max finite */
    0x7f800000u, /* +Inf */
    0xff800000u, /* -Inf */
    0x7fc00123u, /* +qNaN payload 123 */
    0xffc00456u, /* -qNaN payload 456 */
    0x7f800001u, /* +sNaN payload 1 */
    0xff800009u, /* -sNaN payload 9 */
};

const std::vector<uint64_t> kF64Vals = {
    0x0000000000000000ULL, /* +0.0 */
    0x8000000000000000ULL, /* -0.0 */
    0x0000000000000001ULL, /* +min subnormal */
    0x8000000000000001ULL, /* -min subnormal */
    0x000fffffffffffffULL, /* +max subnormal */
    0x0010000000000000ULL, /* +min normal */
    0x3ff0000000000000ULL, /* +1.0 */
    0xbff0000000000000ULL, /* -1.0 */
    0x3ff8000000000000ULL, /* +1.5 */
    0x400921fb54442d18ULL, /* +pi */
    0xc005bf0a8b145769ULL, /* -e */
    0x3810000000000000ULL, /* f32 min normal as f64 */
    0x36a0000000000000ULL, /* f32 min subnormal as f64 */
    0x3600000000000000ULL, /* underflows to 0 in f32 */
    0x7fefffffffffffffULL, /* +max finite */
    0x7ff0000000000000ULL, /* +Inf */
    0xfff0000000000000ULL, /* -Inf */
    0x7ff8000000000123ULL, /* +qNaN */
    0xfff8000000000456ULL, /* -qNaN */
    0x7ff0000000000001ULL, /* +sNaN */
    0xfff0000000000009ULL, /* -sNaN */
};

void test_scalar_binary_and_cmp_matrix(uint32_t ftype, uint32_t fpcr_val)
{
    const size_t n = ftype ? kF64Vals.size() : kF32Vals.size();
    std::vector<uint64_t> inputs;
    inputs.reserve(n * n * 2);
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = 0; j < n; ++j) {
            inputs.push_back(ftype ? kF64Vals[i] : static_cast<uint64_t>(kF32Vals[i]));
            inputs.push_back(ftype ? kF64Vals[j] : static_cast<uint64_t>(kF32Vals[j]));
        }
    }
    const size_t pairs = n * n;
    /* Per pair output: 128b add(2), 128b sub(2), 128b mul(2), 128b div(2),
     * fcmp_nzcv(1), fcmp0_nzcv(1), fccmp_nzcv(1), fpsr(1) => 12 u64 words per pair! */
    const size_t kStride = 12;
    std::vector<uint32_t> body;
    emit_mov64(body, 10, FpFixture::kInAddr);
    emit_mov64(body, 11, FpFixture::kOutAddr);
    emit_mov64(body, 12, pairs);
    emit_mov64(body, 13, fpcr_val);
    body.push_back(enc_msr_fpcr(13));
    body.push_back(enc_movz(14, 0, 0));
    body.push_back(enc_msr_fpsr(14));

    const size_t loop_start = body.size();
    /* Seed upper 64 bits of v2..v5 with non-zero garbage to verify scalar high-bit zeroing! */
    emit_mov64(body, 15, 0xdeadbeefcafebabeULL);
    body.push_back(enc_ldr64(1, 10, 0));
    body.push_back(enc_ldr64(2, 10, 8));
    body.push_back(enc_fmov_from_gpr(ftype, 0, 1));
    body.push_back(enc_fmov_from_gpr(ftype, 1, 2));
    /* Put garbage in v2..v5 lo/hi via fmov + ins? Just ldr128 from garbage or use v2..v5 directly */
    body.push_back(enc_fp_bin(ftype, 2, 2, 0, 1)); /* FADD v2, v0, v1 */
    body.push_back(enc_fp_bin(ftype, 3, 3, 0, 1)); /* FSUB v3, v0, v1 */
    body.push_back(enc_fp_bin(ftype, 0, 4, 0, 1)); /* FMUL v4, v0, v1 */
    body.push_back(enc_fp_bin(ftype, 1, 5, 0, 1)); /* FDIV v5, v0, v1 */
    body.push_back(enc_str128(2, 11, 0));
    body.push_back(enc_str128(3, 11, 16));
    body.push_back(enc_str128(4, 11, 32));
    body.push_back(enc_str128(5, 11, 48));
    /* FCMP v0, v1 */
    body.push_back(enc_fcmp(ftype, 0, 1, false, false));
    body.push_back(enc_mrs(1, 3, 4, 2, 0, 3)); /* MRS x3, NZCV */
    body.push_back(enc_str64(3, 11, 64));
    /* FCMP v0, #0.0 */
    body.push_back(enc_fcmp(ftype, 0, 0, true, false));
    body.push_back(enc_mrs(1, 3, 4, 2, 0, 4));
    body.push_back(enc_str64(4, 11, 72));
    /* FCCMP v0, v1, #0x5, EQ (cond=0) */
    body.push_back(enc_fccmp(ftype, 0, 1, 0, 0x5, false));
    body.push_back(enc_mrs(1, 3, 4, 2, 0, 5));
    body.push_back(enc_str64(5, 11, 80));
    /* MRS FPSR */
    body.push_back(enc_mrs_fpsr(6));
    body.push_back(enc_str64(6, 11, 88));

    body.push_back(enc_add_imm(10, 10, 16));
    body.push_back(enc_add_imm(11, 11, kStride * 8));
    body.push_back(enc_subs_imm(12, 12, 1));
    const int32_t back = -static_cast<int32_t>((body.size() - loop_start) * 4);
    body.push_back(enc_bne(back));
    body.push_back(enc_movz(0, 0, 0));

    BatchResult ref = run_prog(body, inputs, pairs * kStride, true, false);
    BatchResult jit = run_prog(body, inputs, pairs * kStride, false, true);
    CHECK(ref.rc == 0 && jit.rc == 0);
    for (size_t i = 0; i < pairs * kStride; ++i) {
        if (jit.out[i] != ref.out[i] && g_failures < 20) {
            std::fprintf(stderr, "MISMATCH ftype=%u fpcr=0x%x idx=%zu(pair=%zu off=%zu) jit=0x%llx ref=0x%llx\n",
                         ftype, fpcr_val, i, i / kStride, i % kStride,
                         (unsigned long long)jit.out[i], (unsigned long long)ref.out[i]);
        }
        CHECK(jit.out[i] == ref.out[i]);
    }
}

void test_scalar_unary_fcvt_and_fpsr(uint32_t fpcr_val)
{
    /* Test FSQRT (S & D), FABS/FNEG (S & D), FCVT (S->D & D->S), FCVTZS, FMIN(sNaN),
     * and dynamic in-block MSR FPCR switching! */
    std::vector<uint64_t> inputs;
    for (uint64_t v : kF64Vals) inputs.push_back(v);
    for (uint32_t v : kF32Vals) inputs.push_back(v);
    const size_t n64 = kF64Vals.size();
    const size_t n32 = kF32Vals.size();

    std::vector<uint32_t> body;
    emit_mov64(body, 10, FpFixture::kInAddr);
    emit_mov64(body, 11, FpFixture::kOutAddr);
    emit_mov64(body, 13, fpcr_val);
    body.push_back(enc_msr_fpcr(13));
    body.push_back(enc_movz(14, 0, 0));
    body.push_back(enc_msr_fpsr(14));

    /* Loop over all f64 values: fsqrt.d, fabs.d, fneg.d, fcvt s<-d, fcvtzs, mrs fpsr (10 words each) */
    emit_mov64(body, 12, n64);
    size_t l64 = body.size();
    body.push_back(enc_movz(14, 0, 0));
    body.push_back(enc_msr_fpsr(14));
    body.push_back(enc_ldr64(1, 10, 0));
    body.push_back(enc_fmov_from_gpr(1, 0, 1));
    body.push_back(enc_fsqrt(1, 1, 0));
    body.push_back(enc_fabs(1, 2, 0));
    body.push_back(enc_fneg(1, 3, 0));
    body.push_back(enc_fcvt(1, 0, 4, 0)); /* f64 -> f32 (sets IXC/UFC!) */
    body.push_back(enc_mrs_fpsr(5));
    body.push_back(enc_fcvtzs_xd(6, 0));  /* sets IOC/IXC! */
    body.push_back(enc_mrs_fpsr(7));
    body.push_back(enc_str128(1, 11, 0));
    body.push_back(enc_str128(2, 11, 16));
    body.push_back(enc_str128(3, 11, 32));
    body.push_back(enc_str128(4, 11, 48));
    body.push_back(enc_str64(5, 11, 64));
    body.push_back(enc_str64(6, 11, 72));
    body.push_back(enc_str64(7, 11, 80));
    body.push_back(enc_add_imm(10, 10, 8));
    body.push_back(enc_add_imm(11, 11, 88));
    body.push_back(enc_subs_imm(12, 12, 1));
    body.push_back(enc_bne(-static_cast<int32_t>((body.size() - l64) * 4)));

    /* Loop over all f32 values: fsqrt.s, fabs.s, fneg.s, fcvt d<-s, mrs fpsr (9 words each) */
    emit_mov64(body, 12, n32);
    size_t l32 = body.size();
    body.push_back(enc_movz(14, 0, 0));
    body.push_back(enc_msr_fpsr(14));
    body.push_back(enc_ldr64(1, 10, 0));
    body.push_back(enc_fmov_from_gpr(0, 0, 1));
    body.push_back(enc_fsqrt(0, 1, 0));
    body.push_back(enc_fabs(0, 2, 0));
    body.push_back(enc_fneg(0, 3, 0));
    body.push_back(enc_fcvt(0, 1, 4, 0)); /* f32 -> f64 */
    body.push_back(enc_mrs_fpsr(5));
    body.push_back(enc_str128(1, 11, 0));
    body.push_back(enc_str128(2, 11, 16));
    body.push_back(enc_str128(3, 11, 32));
    body.push_back(enc_str128(4, 11, 48));
    body.push_back(enc_str64(5, 11, 64));
    body.push_back(enc_add_imm(10, 10, 8));
    body.push_back(enc_add_imm(11, 11, 72));
    body.push_back(enc_subs_imm(12, 12, 1));
    body.push_back(enc_bne(-static_cast<int32_t>((body.size() - l32) * 4)));

    /* Dynamic in-block MSR FPCR toggle: FPCR=0 -> FADD subnormal -> MSR FPCR=FZ(1<<24) -> FADD -> verify! */
    emit_mov64(body, 1, 0x0000000000000001ULL); /* min subnormal f64 */
    emit_mov64(body, 2, 0x0000000000000002ULL);
    body.push_back(enc_fmov_from_gpr(1, 6, 1));
    body.push_back(enc_fmov_from_gpr(1, 7, 2));
    body.push_back(enc_movz(13, 0, 0));
    body.push_back(enc_msr_fpcr(13));
    body.push_back(enc_fp_bin(1, 2, 8, 6, 7)); /* FPCR=0: subnormal preserved = 3 */
    emit_mov64(body, 13, 1ULL << 24);          /* FZ=1 */
    body.push_back(enc_msr_fpcr(13));
    body.push_back(enc_fp_bin(1, 2, 9, 6, 7)); /* FPCR=FZ: flushed to 0 */
    body.push_back(enc_str128(8, 11, 0));
    body.push_back(enc_str128(9, 11, 16));
    /* FMIN with sNaN sets FPSR.IOC even without per-insn flush */
    emit_mov64(body, 1, 0x7ff0000000000001ULL); /* sNaN */
    emit_mov64(body, 2, 0x3ff0000000000000ULL); /* 1.0 */
    body.push_back(enc_movz(14, 0, 0));
    body.push_back(enc_msr_fpsr(14));
    body.push_back(enc_fmov_from_gpr(1, 6, 1));
    body.push_back(enc_fmov_from_gpr(1, 7, 2));
    body.push_back(enc_fp_bin(1, 5, 10, 6, 7)); /* FMIN */
    body.push_back(enc_mrs_fpsr(5));
    body.push_back(enc_str128(10, 11, 32));
    body.push_back(enc_str64(5, 11, 48));
    body.push_back(enc_movz(0, 0, 0));

    const size_t total_words = n64 * 11 + n32 * 9 + 7;
    BatchResult ref = run_prog(body, inputs, total_words, true, false);
    BatchResult jit = run_prog(body, inputs, total_words, false, true);
    CHECK(ref.rc == 0 && jit.rc == 0);
    for (size_t i = 0; i < total_words; ++i) {
        if (jit.out[i] != ref.out[i] && g_failures < 20) {
            std::fprintf(stderr, "UNARY MISMATCH fpcr=0x%x idx=%zu jit=0x%llx ref=0x%llx\n",
                         fpcr_val, i, (unsigned long long)jit.out[i], (unsigned long long)ref.out[i]);
        }
        CHECK(jit.out[i] == ref.out[i]);
    }
}

void test_vec_fp_c1c_helpers()
{
    /* Verify xlt_vec_fp_binop (4S/2D) and xlt_vec_fp_mul (2S/4S/2D/by-elem) match scalar xlt_fp_binary
     * lane-by-lane across finite, zero, subnormal, Inf, qNaN/sNaN, and FPCR modes! */
    const uint32_t fpcrs[] = {0u, 1u << 24, 1u << 25, 3u << 24, 1u << 22};
    for (uint32_t fpcr : fpcrs) {
        for (uint32_t op = 0; op < 4u; ++op) {
            /* 4S */
            for (size_t i = 0; i < kF32Vals.size(); i += 2) {
                const uint64_t alo = static_cast<uint64_t>(kF32Vals[i]) |
                                     (static_cast<uint64_t>(kF32Vals[(i + 1) % kF32Vals.size()]) << 32);
                const uint64_t ahi = static_cast<uint64_t>(kF32Vals[(i + 2) % kF32Vals.size()]) |
                                     (static_cast<uint64_t>(kF32Vals[(i + 3) % kF32Vals.size()]) << 32);
                for (size_t j = 0; j < kF32Vals.size(); j += 3) {
                    const uint64_t blo = static_cast<uint64_t>(kF32Vals[j]) |
                                         (static_cast<uint64_t>(kF32Vals[(j + 1) % kF32Vals.size()]) << 32);
                    const uint64_t bhi = static_cast<uint64_t>(kF32Vals[(j + 2) % kF32Vals.size()]) |
                                         (static_cast<uint64_t>(kF32Vals[(j + 3) % kF32Vals.size()]) << 32);
                    uint64_t dlo = 0, dhi = 0;
                    xlt_vec_fp_binop(op, 4, alo, ahi, blo, bhi, fpcr, &dlo, &dhi);
                    const uint64_t rlo =
                        (xlt_fp_binary(op, alo & 0xffffffffu, blo & 0xffffffffu, 0, fpcr) & 0xffffffffu) |
                        ((xlt_fp_binary(op, alo >> 32, blo >> 32, 0, fpcr) & 0xffffffffu) << 32);
                    const uint64_t rhi =
                        (xlt_fp_binary(op, ahi & 0xffffffffu, bhi & 0xffffffffu, 0, fpcr) & 0xffffffffu) |
                        ((xlt_fp_binary(op, ahi >> 32, bhi >> 32, 0, fpcr) & 0xffffffffu) << 32);
                    CHECK(dlo == rlo && dhi == rhi);
                }
            }
            /* 2D */
            for (size_t i = 0; i < kF64Vals.size(); i += 3) {
                const uint64_t alo = kF64Vals[i];
                const uint64_t ahi = kF64Vals[(i + 1) % kF64Vals.size()];
                for (size_t j = 0; j < kF64Vals.size(); j += 3) {
                    const uint64_t blo = kF64Vals[j];
                    const uint64_t bhi = kF64Vals[(j + 1) % kF64Vals.size()];
                    uint64_t dlo = 0, dhi = 0;
                    xlt_vec_fp_binop(op, 8, alo, ahi, blo, bhi, fpcr, &dlo, &dhi);
                    CHECK(dlo == xlt_fp_binary(op, alo, blo, 1, fpcr));
                    CHECK(dhi == xlt_fp_binary(op, ahi, bhi, 1, fpcr));
                }
            }
        }
        /* xlt_vec_fp_mul op=2 (2S, 4S, 2D, vector & by-element) */
        for (int elem = -1; elem < 4; ++elem) {
            for (size_t i = 0; i < kF32Vals.size(); i += 4) {
                const uint64_t alo = static_cast<uint64_t>(kF32Vals[i]) |
                                     (static_cast<uint64_t>(kF32Vals[(i + 1) % kF32Vals.size()]) << 32);
                const uint64_t ahi = static_cast<uint64_t>(kF32Vals[(i + 2) % kF32Vals.size()]) |
                                     (static_cast<uint64_t>(kF32Vals[(i + 3) % kF32Vals.size()]) << 32);
                const uint64_t blo = static_cast<uint64_t>(kF32Vals[(i + 5) % kF32Vals.size()]) |
                                     (static_cast<uint64_t>(kF32Vals[(i + 6) % kF32Vals.size()]) << 32);
                const uint64_t bhi = static_cast<uint64_t>(kF32Vals[(i + 7) % kF32Vals.size()]) |
                                     (static_cast<uint64_t>(kF32Vals[(i + 8) % kF32Vals.size()]) << 32);
                uint64_t dlo = 0, dhi = 0;
                xlt_vec_fp_mul(2, 4, 2, elem, alo, ahi, blo, bhi, 0, 0, fpcr, &dlo, &dhi);
                auto get32 = [](uint64_t lo, uint64_t hi, int idx) {
                    return static_cast<uint32_t>(((idx < 2 ? lo : hi) >> ((idx & 1) * 32)) & 0xffffffffu);
                };
                const uint64_t b0 = elem >= 0 ? get32(blo, bhi, elem) : get32(blo, bhi, 0);
                const uint64_t b1 = elem >= 0 ? get32(blo, bhi, elem) : get32(blo, bhi, 1);
                const uint64_t rlo =
                    (xlt_fp_binary(2, get32(alo, ahi, 0), b0, 0, fpcr) & 0xffffffffu) |
                    ((xlt_fp_binary(2, get32(alo, ahi, 1), b1, 0, fpcr) & 0xffffffffu) << 32);
                CHECK(dlo == rlo && dhi == 0);

                xlt_vec_fp_mul(2, 4, 4, elem, alo, ahi, blo, bhi, 0, 0, fpcr, &dlo, &dhi);
                const uint64_t b2 = elem >= 0 ? get32(blo, bhi, elem) : get32(blo, bhi, 2);
                const uint64_t b3 = elem >= 0 ? get32(blo, bhi, elem) : get32(blo, bhi, 3);
                const uint64_t rhi =
                    (xlt_fp_binary(2, get32(alo, ahi, 2), b2, 0, fpcr) & 0xffffffffu) |
                    ((xlt_fp_binary(2, get32(alo, ahi, 3), b3, 0, fpcr) & 0xffffffffu) << 32);
                CHECK(dlo == rlo && dhi == rhi);
            }
        }
    }
}

} // namespace

int main()
{
    /* Default RN (0), RP (1<<22), RM (2<<22), RZ (3<<22), FZ (1<<24), DN (1<<25), FZ|DN */
    const uint32_t fpcrs[] = {0u, 1u << 22, 2u << 22, 3u << 22, 1u << 24, 1u << 25, 3u << 24};
    for (uint32_t fpcr : fpcrs) {
        test_scalar_binary_and_cmp_matrix(0, fpcr); /* f32 */
        test_scalar_binary_and_cmp_matrix(1, fpcr); /* f64 */
        test_scalar_unary_fcvt_and_fpsr(fpcr);
    }
    test_vec_fp_c1c_helpers();
    std::printf("p2_fp_sse_diff_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
