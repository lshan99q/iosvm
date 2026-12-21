// SPDX-License-Identifier: MIT
/*
 * p2_vec_fp16_test — verify decode, P2 interpreter, and LibXlt JIT for AdvSIMD
 * Vector & Scalar-SIMD FEAT_FP16 instructions (4H, 8H, and scalar H), including
 * exact t178ac instruction 0x0e422400 = `fcmeq v0.4h, v0.4h, v2.4h`.
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{

int checks = 0;
int failures = 0;

void check(bool cond, const char *what)
{
    checks++;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

/* Pack 4 half-precision bit patterns into a 64-bit word. */
constexpr uint64_t pack4(uint16_t a, uint16_t b, uint16_t c, uint16_t d)
{
    return static_cast<uint64_t>(a) | (static_cast<uint64_t>(b) << 16) |
           (static_cast<uint64_t>(c) << 32) | (static_cast<uint64_t>(d) << 48);
}

/* Common FP16 constants */
constexpr uint16_t kH0 = 0x0000u;     /* +0.0 */
constexpr uint16_t kH1 = 0x3c00u;     /* +1.0 */
constexpr uint16_t kH1_5 = 0x3e00u;   /* +1.5 */
constexpr uint16_t kH2 = 0x4000u;     /* +2.0 */
constexpr uint16_t kH2_5 = 0x4100u;   /* +2.5 */
constexpr uint16_t kH3 = 0x4200u;     /* +3.0 */
constexpr uint16_t kH4 = 0x4400u;     /* +4.0 */
constexpr uint16_t kH5 = 0x4500u;     /* +5.0 */
constexpr uint16_t kH6 = 0x4600u;     /* +6.0 */
constexpr uint16_t kH7 = 0x4700u;     /* +7.0 */
constexpr uint16_t kH8 = 0x4800u;     /* +8.0 */
constexpr uint16_t kH9 = 0x4880u;     /* +9.0 */
constexpr uint16_t kHM1 = 0xbc00u;    /* -1.0 */
constexpr uint16_t kHM2 = 0xc000u;    /* -2.0 */
constexpr uint16_t kHM2_5 = 0xc100u;  /* -2.5 */
constexpr uint16_t kHM3 = 0xc200u;    /* -3.0 */
constexpr uint16_t kHM4 = 0xc400u;    /* -4.0 */
constexpr uint16_t kH0_5 = 0x3800u;   /* +0.5 */
constexpr uint16_t kHInf = 0x7c00u;   /* +Inf */
constexpr uint16_t kHNInf = 0xfc00u;  /* -Inf */
constexpr uint16_t kHQNaN = 0x7e00u;  /* qNaN */
constexpr uint16_t kAll = 0xffffu;

struct Case {
    const char *name;
    uint32_t word;
    xlt::VecReg v0_init;
    xlt::VecReg v1;
    xlt::VecReg v2;
    uint64_t exp_lo;
    uint64_t exp_hi;
};

void run_case(const Case &tc)
{
    const xlt::Insn insn = xlt::decode(0x1a79ffe50ULL, tc.word);
    if (insn.unsupported) {
        std::fprintf(stderr, "FAIL: decode unsupported for %s (0x%08x)\n", tc.name, tc.word);
        checks++;
        failures++;
        return;
    }
    checks++;

    constexpr uint64_t kRamBase = 0x40000000ULL;
    std::vector<uint8_t> ram(0x10000, 0);
    const uint32_t code[2] = {tc.word, 0x14000000u /* b . */};
    std::memcpy(ram.data(), code, sizeof(code));

    xlt::HostOps host{};
    host.ram = ram.data();
    host.ram_base = kRamBase;
    host.ram_size = ram.size();

    auto init_regs = [&](xlt::CpuRegs &r) {
        r = {};
        r.pc = kRamBase;
        r.v[0] = tc.v0_init;
        r.v[1] = tc.v1;
        r.v[2] = tc.v2;
    };

    /* P2 interpreter path */
    {
        xlt::CpuRegs r{};
        init_regs(r);
        xlt::P2Engine eng(&host, &r);
        eng.make_current();
        eng.sysreg_write(0xc082, 0x300000ULL); /* CPACR_EL1.FPEN = 3 */
        std::string err;
        const int rc = eng.step_one(&err);
        if (rc != 0 || r.v[0].lo != tc.exp_lo || r.v[0].hi != tc.exp_hi) {
            std::fprintf(stderr,
                         "FAIL P2 %s (0x%08x): rc=%d err=%s got={0x%016llx,0x%016llx} "
                         "exp={0x%016llx,0x%016llx}\n",
                         tc.name, tc.word, rc, err.c_str(),
                         static_cast<unsigned long long>(r.v[0].lo),
                         static_cast<unsigned long long>(r.v[0].hi),
                         static_cast<unsigned long long>(tc.exp_lo),
                         static_cast<unsigned long long>(tc.exp_hi));
            failures++;
        }
        checks++;
    }

    /* LibXlt JIT path */
    {
        xlt::CpuRegs r{};
        init_regs(r);
        xlt::LibXlt lx(host);
        std::string err;
        int reason = -1;
        bool ok = lx.init(&err) && lx.add_vcpu(&r) == 0 && lx.run_vcpu(0, 8, &reason, &err) == 0;
        if (!ok || r.v[0].lo != tc.exp_lo || r.v[0].hi != tc.exp_hi) {
            std::fprintf(stderr,
                         "FAIL JIT %s (0x%08x): ok=%d reason=%d err=%s got={0x%016llx,0x%016llx} "
                         "exp={0x%016llx,0x%016llx}\n",
                         tc.name, tc.word, ok ? 1 : 0, reason, err.c_str(),
                         static_cast<unsigned long long>(r.v[0].lo),
                         static_cast<unsigned long long>(r.v[0].hi),
                         static_cast<unsigned long long>(tc.exp_lo),
                         static_cast<unsigned long long>(tc.exp_hi));
            failures++;
        }
        checks++;
    }
}

} // namespace

int main()
{
    constexpr uint64_t kJunk = 0xdeadbeefcafebabeULL;
    const xlt::VecReg kInitJunk = {kJunk, kJunk};

    /* Exact t178ac encoding check: 0x0e422400 = fcmeq v0.4h, v0.4h, v2.4h */
    {
        const xlt::Insn insn = xlt::decode(0x1a79ffe50ULL, 0x0e422400u);
        check(!insn.unsupported && !insn.undefined_encoding &&
                  insn.opcode == xlt::Opcode::kVecFpCmp && insn.vec_op == 0 &&
                  insn.access_width == 2 && insn.access_count == 4 &&
                  insn.operands[0].vec == 0 && insn.operands[1].vec == 0 &&
                  insn.operands[2].vec == 2,
              "decode 0x0e422400 (fcmeq v0.4h, v0.4h, v2.4h)");
    }

    const Case cases[] = {
        /* Exact t178ac instruction: fcmeq v0.4h, v0.4h, v2.4h */
        {"t178ac fcmeq v0.4h,v0.4h,v2.4h", 0x0e422400u,
         {pack4(kH1, kH2, kHNInf, kHQNaN), kJunk}, {}, {pack4(kH1, kH3, kHNInf, kHQNaN), kJunk},
         pack4(kAll, 0, kAll, 0), 0},

        /* Three-same FP16 arithmetic 4H & 8H */
        {"fadd v0.4h", 0x0e421420u, kInitJunk,
         {pack4(kH1, kH2, kHM1, kH0), kJunk}, {pack4(kH2, kH3, kH4, kH1_5), kJunk},
         pack4(kH3, kH5, kH3, kH1_5), 0},
        {"fadd v0.8h", 0x4e421420u, kInitJunk,
         {pack4(kH1, kH2, kH3, kH4), pack4(kH1, kH1, kH2, kH3)},
         {pack4(kH1, kH2, kH3, kH4), pack4(kH2, kH3, kH4, kH5)},
         pack4(kH2, kH4, kH6, kH8), pack4(kH3, kH4, kH6, kH8)},
        {"fsub v0.4h", 0x0ec21420u, kInitJunk,
         {pack4(kH5, kH2, kH1, kH3), kJunk}, {pack4(kH2, kH3, kH1, kHM1), kJunk},
         pack4(kH3, kHM1, kH0, kH4), 0},
        {"fmul v0.4h", 0x2e421c20u, kInitJunk,
         {pack4(kH2, kHM2, kH1_5, kH3), kJunk}, {pack4(kH3, kH2, kH2, kH0), kJunk},
         pack4(kH6, kHM4, kH3, kH0), 0},
        {"fdiv v0.4h", 0x2e423c20u, kInitJunk,
         {pack4(kH6, kHM4, kH3, kH1), kJunk}, {pack4(kH2, kH2, kH2, kH2), kJunk},
         pack4(kH3, kHM2, kH1_5, kH0_5), 0},

        /* FMA / FMULX 3-same & indexed & scalar */
        {"fmla v0.4h", 0x0e420c20u, {pack4(kH1, kH1, kH2, kH0), kJunk},
         {pack4(kH2, kH3, kH2, kH4), kJunk}, {pack4(kH3, kH2, kH2, kH2), kJunk},
         pack4(kH7, kH7, kH6, kH8), 0},
        {"fmls v0.4h", 0x0ec20c20u, {pack4(kH8, kH7, kH5, kH2), kJunk},
         {pack4(kH2, kH3, kH2, kH1), kJunk}, {pack4(kH3, kH2, kH1, kH2), kJunk},
         pack4(kH2, kH1, kH3, kH0), 0},
        {"fmulx h0,h1,h2 (0*inf=+2)", 0x5e421c20u, kInitJunk,
         {pack4(kH0, kH1, kH2, kH3), kJunk}, {pack4(kHInf, kH1, kH2, kH3), kJunk},
         pack4(kH2, 0, 0, 0), 0},
        {"fmla v0.4h,v1.4h,v2.h[5]", 0x0f121820u, {pack4(kH1, kH2, kH0, kHM1), kJunk},
         {pack4(kH2, kH1, kH3, kH2), kJunk}, {pack4(kH0, kH0, kH0, kH0), pack4(kH0, kH3, kH0, kH0)},
         pack4(kH7, kH5, kH9, kH5), 0},
        {"fmul h0,h1,v2.h[1]", 0x5f129020u, kInitJunk,
         {pack4(kH3, kH9, kH9, kH9), kJunk}, {pack4(kH0, kH2, kH0, kH0), kJunk},
         pack4(kH6, 0, 0, 0), 0},

        /* Min/Max/FABD */
        {"fmax v0.4h", 0x0e423420u, kInitJunk,
         {pack4(kH1, kH4, kHM2, kH3), kJunk}, {pack4(kH2, kH3, kHM1, kH3), kJunk},
         pack4(kH2, kH4, kHM1, kH3), 0},
        {"fminnm v0.4h", 0x0ec20420u, kInitJunk,
         {pack4(kH1, kHQNaN, kH5, kHM2), kJunk}, {pack4(kH2, kH3, kHQNaN, kHM1), kJunk},
         pack4(kH1, kH3, kH5, kHM2), 0},
        {"fabd v0.4h", 0x2ec21420u, kInitJunk,
         {pack4(kH1, kH5, kHM2, kH3), kJunk}, {pack4(kH4, kH2, kH1, kH3), kJunk},
         pack4(kH3, kH3, kH3, kH0), 0},
        {"fabd h0,h1,h2", 0x7ec21420u, kInitJunk,
         {pack4(kHM2, kH9, kH9, kH9), kJunk}, {pack4(kH3, kH9, kH9, kH9), kJunk},
         pack4(kH5, 0, 0, 0), 0},

        /* Compares (reg & #0.0, vec & sca) */
        {"fcmge v0.4h", 0x2e422420u, kInitJunk,
         {pack4(kH2, kH2, kH1, kHQNaN), kJunk}, {pack4(kH1, kH2, kH3, kH1), kJunk},
         pack4(kAll, kAll, 0, 0), 0},
        {"fcmgt h0,h1,h2", 0x7ec22420u, kInitJunk,
         {pack4(kH3, 0, 0, 0), kJunk}, {pack4(kH2, 0, 0, 0), kJunk},
         pack4(kAll, 0, 0, 0), 0},
        {"facgt v0.4h", 0x2ec22c20u, kInitJunk,
         {pack4(kHM3, kH2, kHM2, kH1), kJunk}, {pack4(kH2, kHM2, kH3, kH0), kJunk},
         pack4(kAll, 0, 0, kAll), 0},
        {"fcmlt v0.4h,#0.0", 0x0ef8e820u, kInitJunk,
         {pack4(kHM1, kH0, kH1, kHM4), kJunk}, {},
         pack4(kAll, 0, 0, kAll), 0},
        {"fcmle h0,h1,#0.0", 0x7ef8d820u, kInitJunk,
         {pack4(kH0, kH9, kH9, kH9), kJunk}, {},
         pack4(kAll, 0, 0, 0), 0},

        /* Pairwise & across-lanes */
        {"faddp v0.4h", 0x2e421420u, kInitJunk,
         {pack4(kH1, kH2, kH3, kH4), kJunk}, {pack4(kH5, kH1, kH2, kH2), kJunk},
         pack4(kH3, kH7, kH6, kH4), 0},
        {"faddp h0,v1.2h", 0x5e30d820u, kInitJunk,
         {pack4(kH2, kH3, kH9, kH9), kJunk}, {},
         pack4(kH5, 0, 0, 0), 0},
        {"fmaxv h0,v1.4h", 0x0e30f820u, kInitJunk,
         {pack4(kH1, kH7, kHM3, kH4), kJunk}, {},
         pack4(kH7, 0, 0, 0), 0},
        {"fminv h0,v1.8h", 0x4eb0f820u, kInitJunk,
         {pack4(kH1, kH7, kH2, kH4), pack4(kH5, kHM3, kH8, kH0)}, {},
         pack4(kHM3, 0, 0, 0), 0},

        /* Two-reg misc: fabs, fneg, fsqrt, frintz, frinta */
        {"fabs v0.4h", 0x0ef8f820u, kInitJunk,
         {pack4(kHM1, kH2, kHM4, kH0), kJunk}, {},
         pack4(kH1, kH2, kH4, kH0), 0},
        {"fneg v0.4h", 0x2ef8f820u, kInitJunk,
         {pack4(kH1, kHM2, kH3, kHM4), kJunk}, {},
         pack4(kHM1, kH2, kHM3, kH4), 0},
        {"fsqrt v0.4h", 0x2ef9f820u, kInitJunk,
         {pack4(kH4, kH9, kH1, kH0), kJunk}, {},
         pack4(kH2, kH3, kH1, kH0), 0},
        {"frintz v0.4h", 0x0ef99820u, kInitJunk,
         {pack4(kH1_5, kHM2_5, kH2_5, kH0_5), kJunk}, {},
         pack4(kH1, kHM2, kH2, kH0), 0},
        {"frinta v0.4h", 0x2e798820u, kInitJunk,
         {pack4(kH1_5, kHM2_5, kH2_5, kH0_5), kJunk}, {},
         pack4(kH2, kHM3, kH3, kH1), 0},

        /* Int & fixed conversions (4H & scalar H) */
        {"scvtf v0.4h", 0x0e79d820u, kInitJunk,
         {pack4(1, static_cast<uint16_t>(-2), 4, 0), kJunk}, {},
         pack4(kH1, kHM2, kH4, kH0), 0},
        {"fcvtzs v0.4h", 0x0ef9b820u, kInitJunk,
         {pack4(kH1_5, kHM2_5, kH4, kH0), kJunk}, {},
         pack4(1, static_cast<uint16_t>(-2), 4, 0), 0},
        {"fcvtas h0,h1", 0x5e79c820u, kInitJunk,
         {pack4(kH2_5, kH9, kH9, kH9), kJunk}, {},
         pack4(3, 0, 0, 0), 0},
        {"scvtf v0.4h,#4", 0x0f1ce420u, kInitJunk,
         {pack4(16, static_cast<uint16_t>(-32), 24, 8), kJunk}, {},
         pack4(kH1, kHM2, kH1_5, kH0_5), 0},
        {"fcvtzs h0,h1,#4", 0x5f1cfc20u, kInitJunk,
         {pack4(kH1_5, kH9, kH9, kH9), kJunk}, {},
         pack4(24, 0, 0, 0), 0},

        /* Recip step / estimate */
        {"frecps v0.4h (2-a*b)", 0x0e423c20u, kInitJunk,
         {pack4(kH1, kH2, kH0_5, kH0), kJunk}, {pack4(kH1, kH2, kH2, kHInf), kJunk},
         pack4(kH1, kHM2, kH1, kH2), 0},
        {"frsqrts h0,h1,h2 ((3-a*b)/2)", 0x5ec23c20u, kInitJunk,
         {pack4(kH1, 0, 0, 0), kJunk}, {pack4(kH1, 0, 0, 0), kJunk},
         pack4(kH1, 0, 0, 0), 0},
        {"frecpe h0,h1 (1/2=0.5)", 0x5ef9d820u, kInitJunk,
         {pack4(kH2, 0, 0, 0), kJunk}, {},
         pack4(kH0_5, 0, 0, 0), 0},

        /* Modified immediate FMOV v.4h / v.8h */
        {"fmov v0.4h,#1.0", 0x0f03fe00u, kInitJunk, {}, {},
         pack4(kH1, kH1, kH1, kH1), 0},
        {"fmov v0.8h,#-2.5", 0x4f04fc80u, kInitJunk, {}, {},
         pack4(kHM2_5, kHM2_5, kHM2_5, kHM2_5), pack4(kHM2_5, kHM2_5, kHM2_5, kHM2_5)},
    };

    for (const auto &tc : cases)
        run_case(tc);

    std::printf("p2_vec_fp16_test: %d/%d PASS\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
