// SPDX-License-Identifier: MIT
/*
 * p2_fp16_test — FEAT_FP16 scalar & FCVT/FCVTL/FCVTN half-precision regression test
 * (fixes backboardd t178aa SIGILL at 0x18c6634f0: 0x1eee1009 `fmov h9, #1.0`).
 *
 * Exercises decode(), P2 interpreter, and LLVM JIT on assembler-verified encodings for:
 *   - FMOV Hd, #imm8 (including exact 0x1eee1009 `fmov h9, #1.0`, -2.0, 0.5)
 *   - FMOV Hd, Hn / FMOV Hd, Wn / FMOV Wd/Xd, Hn
 *   - FADD/FSUB/FMUL/FDIV/FMIN/FMAX/FABS/FNEG/FSQRT/FMADD on H registers
 *   - FCMP Hn, Hm / #0.0 and FCSEL Hd, Hn, Hm, cond
 *   - SCVTF/UCVTF/FCVTZS/FCVTZU/FCVTNS (integer and fixed-point) on H registers
 *   - FCVT H<->S/D and vector FCVTL/FCVTL2 (4H/8H -> 4S) & FCVTN/FCVTN2 (4S -> 4H/8H)
 */
#include "decode.h"
#include "jit.h"
#include "p2.h"
#include "xlt.h"

#include <cmath>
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

void check(bool cond, const char *what)
{
    ++g_checks;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 64ULL << 10;
constexpr uint32_t kRet = 0xd65f03c0u;

struct ProgResult {
    CpuRegs p2_regs{};
    CpuRegs jit_regs{};
};

ProgResult run_both(const std::vector<uint32_t> &insns, const CpuRegs &init_regs)
{
    std::vector<uint8_t> ram(kRamSize, 0);
    for (size_t i = 0; i < insns.size(); ++i)
        std::memcpy(ram.data() + i * 4, &insns[i], 4);
    std::memcpy(ram.data() + insns.size() * 4, &kRet, 4);

    ProgResult out;
    out.p2_regs = init_regs;
    out.p2_regs.pc = kRamBase;
    out.p2_regs.x[30] = kRamBase + (insns.size() + 1) * 4;
    HostOps host{};
    host.ram = ram.data();
    host.ram_base = kRamBase;
    host.ram_size = kRamSize;
    P2Engine p2(&host, &out.p2_regs);
    uint64_t executed = 0;
    std::string err;
    for (size_t i = 0; i < insns.size(); ++i) {
        const int rc = p2.step_block(1, &executed, &err);
        if (rc != 0) {
            std::fprintf(stderr, "P2 step %zu failed: %s\n", i, err.c_str());
            ++g_failures;
            break;
        }
    }

    Jit jit;
    std::string jerr;
    if (!jit.init(&jerr)) {
        std::fprintf(stderr, "Jit::init failed: %s\n", jerr.c_str());
        ++g_failures;
        return out;
    }
    uint64_t jinsns = 0;
    BlockFn fn = jit.get(kRamBase, ram.data(), kRamBase, kRamSize, &jinsns, &jerr);
    if (fn == nullptr) {
        std::fprintf(stderr, "Jit::get failed: %s\n", jerr.c_str());
        ++g_failures;
        return out;
    }
    out.jit_regs = init_regs;
    out.jit_regs.pc = kRamBase;
    out.jit_regs.x[30] = kRamBase + (insns.size() + 1) * 4;
    P2Engine p2_jit(&host, &out.jit_regs);
    fn(&out.jit_regs, out.jit_regs.sp, out.jit_regs.x[0], out.jit_regs.x[1], out.jit_regs.x[2],
       out.jit_regs.x[3]);
    return out;
}

uint32_t f32_bits(float v)
{
    uint32_t b;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

uint64_t f64_bits(double v)
{
    uint64_t b;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

} // namespace

int main()
{
    /* 1. Verify exact t178aa culprit decode: 0x1eee1009 (`fmov h9, #1.0`). */
    {
        const Insn insn = decode(0x18c6634f0ULL, 0x1eee1009u);
        check(!insn.unsupported && !insn.undefined_encoding, "decode 0x1eee1009 supported");
        check(insn.opcode == Opcode::kFmov, "0x1eee1009 opcode is kFmov");
        check(insn.operands[0].vec == 9 && insn.operands[0].vec_width == 2,
              "0x1eee1009 dst is h9 (width 2)");
        check(insn.operands[1].imm == f64_bits(1.0), "0x1eee1009 imm is 1.0");
    }

    /* 2. Scalar FP16 moves, arithmetic, compare/select, FMA, int & fixed conversions. */
    {
        const std::vector<uint32_t> code = {
            0x1eee1009u, // fmov h9, #1.0       -> 0x3c00
            0x1ef01001u, // fmov h1, #-2.0      -> 0xc000
            0x1eec1002u, // fmov h2, #0.5       -> 0x3800
            0x1ee04123u, // fmov h3, h9         -> 0x3c00
            0x1ee70004u, // fmov h4, w0         -> low 16 bits of w0 (0x4500 = 5.0)
            0x1ee60081u, // fmov w1, h4         -> 0x00004500
            0x9ee60082u, // fmov x2, h4         -> 0x0000000000004500
            0x1ee22925u, // fadd h5, h9, h2     -> 1.5  (0x3e00)
            0x1ee13926u, // fsub h6, h9, h1     -> 3.0  (0x4200)
            0x1ee20827u, // fmul h7, h1, h2     -> -1.0 (0xbc00)
            0x1ee11928u, // fdiv h8, h9, h1     -> -0.5 (0xb800)
            0x1ee0c02au, // fabs h10, h1        -> 2.0  (0x4000)
            0x1ee1412bu, // fneg h11, h9        -> -1.0 (0xbc00)
            0x1ee1c14cu, // fsqrt h12, h10      -> sqrt(2.0) (~1.414 -> 0x3da8)
            0x1ee9582du, // fmin h13, h1, h9    -> -2.0 (0xc000)
            0x1ee9482eu, // fmax h14, h1, h9    -> 1.0  (0x3c00)
            0x1fc2242fu, // fmadd h15, h1, h2, h9 -> (-2.0)*(0.5)+1.0 = 0.0 (0x0000)
            0x1ee22120u, // fcmp h9, h2         -> 1.0 > 0.5 (GT)
            0x1ee1cd30u, // fcsel h16, h9, h1, gt -> h9 (0x3c00)
            0x1ee02028u, // fcmp h1, #0.0       -> -2.0 < 0.0 (LT)
            0x1ee20071u, // scvtf h17, w3       -> -12 -> -12.0 (0xca00)
            0x9ee30092u, // ucvtf h18, x4       -> 42  -> 42.0  (0x5140)
            0x1ef80225u, // fcvtzs w5, h17      -> -12 (0xfffffff4)
            0x9ef90246u, // fcvtzu x6, h18      -> 42
            0x1ee00047u, // fcvtns w7, h2       -> round_even(0.5) = 0
            0x1ec2f873u, // scvtf h19, w3, #2   -> -12 / 4 = -3.0 (0xc200)
            0x1ed8fa68u, // fcvtzs w8, h19, #2  -> -3.0 * 4 = -12 (0xfffffff4)
        };
        CpuRegs init{};
        init.x[0] = 0xdead4500ULL;
        init.x[3] = static_cast<uint64_t>(static_cast<uint32_t>(-12));
        init.x[4] = 42ULL;
        /* Poison upper bits of v9 to confirm fmov h9 zeros bits [127:16]. */
        init.v[9].lo = 0xffffffffffffffffULL;
        init.v[9].hi = 0xffffffffffffffffULL;

        const ProgResult r = run_both(code, init);
        auto check_h = [&](unsigned reg, uint16_t want, const char *name) {
            check(r.p2_regs.v[reg].lo == want && r.p2_regs.v[reg].hi == 0,
                  (std::string("P2 ") + name).c_str());
            check(r.jit_regs.v[reg].lo == want && r.jit_regs.v[reg].hi == 0,
                  (std::string("JIT ") + name).c_str());
        };
        check_h(9, 0x3c00u, "fmov h9, #1.0");
        check_h(1, 0xc000u, "fmov h1, #-2.0");
        check_h(2, 0x3800u, "fmov h2, #0.5");
        check_h(3, 0x3c00u, "fmov h3, h9");
        check_h(4, 0x4500u, "fmov h4, w0");
        check(r.p2_regs.x[1] == 0x4500u && r.jit_regs.x[1] == 0x4500u, "fmov w1, h4");
        check(r.p2_regs.x[2] == 0x4500u && r.jit_regs.x[2] == 0x4500u, "fmov x2, h4");
        check_h(5, 0x3e00u, "fadd h5 (1.5)");
        check_h(6, 0x4200u, "fsub h6 (3.0)");
        check_h(7, 0xbc00u, "fmul h7 (-1.0)");
        check_h(8, 0xb800u, "fdiv h8 (-0.5)");
        check_h(10, 0x4000u, "fabs h10 (2.0)");
        check_h(11, 0xbc00u, "fneg h11 (-1.0)");
        check_h(12, 0x3da8u, "fsqrt h12 (sqrt 2)");
        check_h(13, 0xc000u, "fmin h13 (-2.0)");
        check_h(14, 0x3c00u, "fmax h14 (1.0)");
        check_h(15, 0x0000u, "fmadd h15 (0.0)");
        check_h(16, 0x3c00u, "fcsel h16 (gt -> 1.0)");
        check((r.p2_regs.nzcv >> 28) == 0x8u && (r.jit_regs.nzcv >> 28) == 0x8u,
              "fcmp h1, #0.0 sets N=1");
        check_h(17, 0xca00u, "scvtf h17 (-12.0)");
        check_h(18, 0x5140u, "ucvtf h18 (42.0)");
        check(r.p2_regs.x[5] == 0xfffffff4u && r.jit_regs.x[5] == 0xfffffff4u, "fcvtzs w5, h17");
        check(r.p2_regs.x[6] == 42u && r.jit_regs.x[6] == 42u, "fcvtzu x6, h18");
        check(r.p2_regs.x[7] == 0u && r.jit_regs.x[7] == 0u, "fcvtns w7, h2 (0.5 -> 0)");
        check_h(19, 0xc200u, "scvtf h19, w3, #2 (-3.0)");
        check(r.p2_regs.x[8] == 0xfffffff4u && r.jit_regs.x[8] == 0xfffffff4u, "fcvtzs w8, h19, #2");
    }

    /* 3. Scalar FCVT H<->D/S and vector FCVTL/FCVTL2 & FCVTN/FCVTN2 (4H/8H <-> 4S). */
    {
        const std::vector<uint32_t> code = {
            0x1e63c000u, // fcvt h0, d0          (3.5 -> 0x4300)
            0x1ee2c004u, // fcvt d4, h0          (0x4300 -> 3.5)
            0x1ee24002u, // fcvt s2, h0          (0x4300 -> 3.5f)
            0x1e23c054u, // fcvt h20, s2         (3.5f -> 0x4300)
            0x0e217820u, // fcvtl v0.4s, v1.4h   (low 4 halfs -> 4 floats)
            0x4e217822u, // fcvtl2 v2.4s, v1.8h  (high 4 halfs -> 4 floats)
            0x0e216803u, // fcvtn v3.4h, v0.4s   (4 floats -> low 4 halfs)
            0x4e216843u, // fcvtn2 v3.8h, v2.4s  (4 floats -> high 4 halfs)
        };
        CpuRegs init{};
        init.v[0].lo = f64_bits(3.5);
        /* v1.8h = {1.0, -2.0, 0.5, 0.0, 3.5, -0.25, 65504.0, 2^-24 (min subnormal 0x0001)} */
        init.v[1].lo = 0x3c00ULL | (0xc000ULL << 16) | (0x3800ULL << 32) | (0x0000ULL << 48);
        init.v[1].hi = 0x4300ULL | (0xb400ULL << 16) | (0x7bffULL << 32) | (0x0001ULL << 48);

        const ProgResult r = run_both(code, init);
        check(r.p2_regs.v[4].lo == f64_bits(3.5) && r.jit_regs.v[4].lo == f64_bits(3.5),
              "fcvt d4, h0 == 3.5");
        check(r.p2_regs.v[20].lo == 0x4300u && r.jit_regs.v[20].hi == 0 &&
                  r.jit_regs.v[20].lo == 0x4300u && r.jit_regs.v[20].hi == 0,
              "fcvt h20, s2 == 0x4300");
        const uint64_t want_v0_lo = static_cast<uint64_t>(f32_bits(1.0f)) |
                                    (static_cast<uint64_t>(f32_bits(-2.0f)) << 32);
        const uint64_t want_v0_hi = static_cast<uint64_t>(f32_bits(0.5f)) |
                                    (static_cast<uint64_t>(f32_bits(0.0f)) << 32);
        check(r.p2_regs.v[0].lo == want_v0_lo && r.p2_regs.v[0].hi == want_v0_hi,
              "P2 fcvtl v0.4s, v1.4h");
        check(r.jit_regs.v[0].lo == want_v0_lo && r.jit_regs.v[0].hi == want_v0_hi,
              "JIT fcvtl v0.4s, v1.4h");
        const uint64_t want_v2_lo = static_cast<uint64_t>(f32_bits(3.5f)) |
                                    (static_cast<uint64_t>(f32_bits(-0.25f)) << 32);
        const uint64_t want_v2_hi = static_cast<uint64_t>(f32_bits(65504.0f)) |
                                    (static_cast<uint64_t>(f32_bits(std::ldexp(1.0f, -24))) << 32);
        check(r.p2_regs.v[2].lo == want_v2_lo && r.p2_regs.v[2].hi == want_v2_hi,
              "P2 fcvtl2 v2.4s, v1.8h (incl subnormal)");
        check(r.jit_regs.v[2].lo == want_v2_lo && r.jit_regs.v[2].hi == want_v2_hi,
              "JIT fcvtl2 v2.4s, v1.8h (incl subnormal)");
        /* Round-trip fcvtn + fcvtn2 recovers original 8 halfs in v3! */
        check(r.p2_regs.v[3].lo == init.v[1].lo && r.p2_regs.v[3].hi == init.v[1].hi,
              "P2 fcvtn+fcvtn2 v3.8h round-trip");
        check(r.jit_regs.v[3].lo == init.v[1].lo && r.jit_regs.v[3].hi == init.v[1].hi,
              "JIT fcvtn+fcvtn2 v3.8h round-trip");
    }

    if (g_failures != 0) {
        std::fprintf(stdout, "p2_fp16_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_fp16_test: %d/%d checks passed\n", g_checks, g_checks);
    return 0;
}
