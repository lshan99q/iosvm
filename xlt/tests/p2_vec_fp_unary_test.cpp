// SPDX-License-Identifier: MIT
/*
 * p2_vec_fp_unary_test.cpp — M1.22: Advanced SIMD 2-register misc (FABS/FNEG/FSQRT/
 * FRINT*) whole-vector forms.
 *
 * The iOS 27 bring-up stopped on `fneg v0.2d, v0.2d` (0x6ee0f800) with
 * "unsupported P2 instruction": capstone reports the whole V register (width 16)
 * and the element size in vas (2D=8, 4S=4), while the decoder's unary-FP guard
 * only accepted 4/8.  The vector forms are per-lane operations on the 128-bit
 * register: FABS/FNEG are sign-bit masks (exact in integer IR) and FSQRT/FRINT
 * run the scalar helper once per lane.
 *
 *   1. decode: the whole-vector words map to kFabs/kFneg/kFsqrt with vec_lanes
 *      set and the element width in vec_width; the scalar forms stay scalar.
 *   2. execute (interpreter): every lane is transformed and the upper lanes are
 *      preserved (not zeroed).
 *   3. JIT parity: the same block through LibXlt produces the same vector.
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

using namespace xlt;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x70000000ULL;
constexpr uint64_t kRamSize = 0x100000ULL;
constexpr uint64_t kCode = kRamBase + 0x1000;

/* SIMD 2-register misc encodings. */
constexpr uint32_t kFnegV0_2D = 0x6ee0f800u; /* fneg  v0.2d, v0.2d */
constexpr uint32_t kFnegV1_4S = 0x6ea0f821u; /* fneg  v1.4s, v1.4s */
constexpr uint32_t kFabsV2_2D = 0x4ee0f862u; /* fabs  v2.2d, v3.2d */
constexpr uint32_t kFsqrtV4_2D = 0x6ee1f8a4u; /* fsqrt v4.2d, v5.2d */
constexpr uint32_t kFnegD0D1 = 0x1e614020u;  /* fneg  d0, d1 (scalar) */
constexpr uint32_t kFmovD0D0 = 0x1e604000u;  /* fmov  d0, d0 (scalar copy) */
constexpr uint32_t kFmovS0S0 = 0x1e204000u;  /* fmov  s0, s0 (scalar copy) */
constexpr uint32_t kHlt = 0xd4400000u;       /* hlt #0 */

/* 2-register misc integer / conversion forms. */
constexpr uint32_t kMvnV0_16B = 0x6e205820u;   /* mvn    v0.16b, v1.16b */
constexpr uint32_t kClzV2_4S = 0x6ea04862u;    /* clz    v2.4s,  v3.4s  */
constexpr uint32_t kScvtfV0_4S = 0x4e21d820u;  /* scvtf  v0.4s,  v1.4s  */
constexpr uint32_t kUcvtfV2_2D = 0x6e61d862u;  /* ucvtf  v2.2d,  v3.2d  */
constexpr uint32_t kFcvtzsV4_4S = 0x4ea1b8a4u; /* fcvtzs v4.4s,  v5.4s  */
constexpr uint32_t kFcvtzuV6_2D = 0x6ee1b8e6u; /* fcvtzu v6.2d,  v7.2d  */

/* Three-same FP arithmetic. */
constexpr uint32_t kFaddV0_4S = 0x4e22d420u; /* fadd v0.4s, v1.4s, v2.4s */
constexpr uint32_t kFsubV1_2D = 0x4ee3d441u; /* fsub v1.2d, v2.2d, v3.2d */
constexpr uint32_t kFmulV0_4S = 0x6e22dc20u; /* fmul v0.4s, v1.4s, v2.4s */
constexpr uint32_t kFmulV4_2D = 0x6e66dca4u; /* fmul v4.2d, v5.2d, v6.2d */
constexpr uint32_t kFdivV0_2D = 0x6e62fc20u; /* fdiv v0.2d, v1.2d, v2.2d */
constexpr uint32_t kFaddV8_4S = 0x4e2ad528u; /* fadd v8.4s, v9.4s, v10.4s */

uint64_t read_mem(void *, uint64_t, unsigned) { return 0; }
void write_mem(void *, uint64_t, uint64_t, unsigned) {}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

struct Machine {
    uint8_t *ram = nullptr;
    HostOps ops;
    CpuRegs regs{};
    P2Engine *engine = nullptr;

    Machine()
    {
        ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
        if (ram == nullptr)
            std::abort();
        ops = HostOps{};
        ops.ram = ram;
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = read_mem;
        ops.write_mem = write_mem;
        ops.semihost = semihost;
        ops.fatal = fatal;
        engine = new P2Engine(&ops, &regs);
        engine->set_slice_mode(true);
    }

    ~Machine()
    {
        delete engine;
        std::free(ram);
    }

    void w32(uint64_t at, uint32_t word)
    {
        const uint64_t off = at - kRamBase;
        std::memcpy(ram + off, &word, sizeof(word));
    }

    bool step(uint64_t at)
    {
        regs.pc = at;
        std::string error;
        const int rc = engine->step_one(&error);
        if (rc != 0) {
            std::fprintf(stderr, "step failed: %s\n", error.c_str());
            ++g_failures;
            return false;
        }
        return true;
    }
};

void test_decode()
{
    auto at = [](uint32_t word) { return decode(0x1000, word); };
    Insn i = at(kFnegV0_2D);
    CHECK(i.opcode == Opcode::kFneg);
    CHECK(i.vec_lanes);
    CHECK(i.operands[0].vec_width == 8);
    CHECK(i.operands[1].vec_width == 8);
    CHECK(i.access_width == 8);

    i = at(kFnegV1_4S);
    CHECK(i.opcode == Opcode::kFneg);
    CHECK(i.vec_lanes);
    CHECK(i.operands[0].vec_width == 4);

    i = at(kFabsV2_2D);
    CHECK(i.opcode == Opcode::kFabs);
    CHECK(i.vec_lanes);

    i = at(kFsqrtV4_2D);
    CHECK(i.opcode == Opcode::kFsqrt);
    CHECK(i.vec_lanes);
    CHECK(i.operands[0].vec_width == 8);

    i = at(kFnegD0D1);
    CHECK(i.opcode == Opcode::kFneg);
    CHECK(!i.vec_lanes);
    CHECK(i.operands[0].vec_width == 8);

    i = at(kFmovD0D0);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kFmov);
    CHECK(i.operands[0].vec_width == 8);
    i = at(kFmovS0S0);
    CHECK(!i.unsupported);
    CHECK(i.operands[0].vec_width == 4);

    i = at(kMvnV0_16B);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kMvn);
    CHECK(i.vec_lanes);
    CHECK(i.access_width == 1);
    i = at(kClzV2_4S);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kClz);
    CHECK(i.vec_lanes);
    CHECK(i.access_width == 4);
    i = at(kScvtfV0_4S);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kScvtf);
    CHECK(i.vec_lanes);
    CHECK(i.access_width == 4);
    i = at(kUcvtfV2_2D);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kUcvtf);
    CHECK(i.vec_lanes);
    CHECK(i.access_width == 8);
    i = at(kFcvtzsV4_4S);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kFcvtzs);
    CHECK(i.vec_lanes);
    i = at(kFcvtzuV6_2D);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kFcvtzu);
    CHECK(i.vec_lanes);

    i = at(kFaddV0_4S);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kFadd);
    CHECK(i.vec_lanes);
    CHECK(i.access_width == 4);
    i = at(kFsubV1_2D);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kFsub);
    CHECK(i.vec_lanes);
    CHECK(i.access_width == 8);
    i = at(kFmulV0_4S);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kFmul);
    CHECK(i.vec_lanes);
    i = at(kFdivV0_2D);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kFdiv);
    CHECK(i.vec_lanes);
}

void test_interpreter()
{
    Machine m;

    /* fneg v0.2d, v0.2d: both lanes flip the sign bit. */
    m.w32(kCode, kFnegV0_2D);
    m.regs.v[0].lo = 0x4000000000000000ULL; /* 2.0 */
    m.regs.v[0].hi = 0xc004000000000000ULL; /* -2.5 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0xc000000000000000ULL);
    CHECK(m.regs.v[0].hi == 0x4004000000000000ULL);

    /* fneg v1.4s, v1.4s: four 32-bit lanes. */
    m.w32(kCode, kFnegV1_4S);
    m.regs.v[1].lo = 0xbf8000003f800000ULL;
    m.regs.v[1].hi = 0x3f800000bf800000ULL;
    CHECK(m.step(kCode));
    CHECK(m.regs.v[1].lo == 0x3f800000bf800000ULL);
    CHECK(m.regs.v[1].hi == 0xbf8000003f800000ULL);

    /* fabs v2.2d, v3.2d: clears both sign bits, upper lanes kept. */
    m.w32(kCode, kFabsV2_2D);
    m.regs.v[3].lo = 0xbff0000000000000ULL; /* -1.0 */
    m.regs.v[3].hi = 0x8000000000000000ULL; /* -0.0 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[2].lo == 0x3ff0000000000000ULL);
    CHECK(m.regs.v[2].hi == 0x0000000000000000ULL);

    /* fmov d0, d1: copies the low double and zeroes the upper half. */
    m.w32(kCode, kFmovD0D0);
    m.regs.v[0].lo = 0x3ff0000000000000ULL;
    m.regs.v[0].hi = 0xdeadbeefdeadbeefULL;
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0x3ff0000000000000ULL);
    CHECK(m.regs.v[0].hi == 0ULL);

    /* mvn v0.16b, v1.16b: whole-register bitwise complement. */
    m.w32(kCode, kMvnV0_16B);
    m.regs.v[1].lo = 0x00ff00ff00ff00ffULL;
    m.regs.v[1].hi = 0ULL;
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0xff00ff00ff00ff00ULL);
    CHECK(m.regs.v[0].hi == ~0ULL);

    /* clz v2.4s, v3.4s: per 32-bit lane leading-zero count. */
    m.w32(kCode, kClzV2_4S);
    m.regs.v[3].lo = 0x0000000200000001ULL; /* L0=1, L1=2 */
    m.regs.v[3].hi = 0x0000000800000000ULL; /* L2=0, L3=8 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[2].lo == 0x0000001e0000001fULL); /* L0=1->31, L1=2->30 */
    CHECK(m.regs.v[2].hi == 0x0000001c00000020ULL); /* L2=0->32, L3=8->28 */

    /* scvtf v0.4s, v1.4s: signed 32-bit lanes -> f32. */
    m.w32(kCode, kScvtfV0_4S);
    m.regs.v[1].lo = 0x0000000200000001ULL; /* 2,1 */
    m.regs.v[1].hi = 0xfffffffeffffffffULL; /* -2,-1 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0x400000003f800000ULL);
    CHECK(m.regs.v[0].hi == 0xc0000000bf800000ULL);

    /* ucvtf v2.2d, v3.2d: unsigned 64-bit lanes -> f64. */
    m.w32(kCode, kUcvtfV2_2D);
    m.regs.v[3].lo = 5;
    m.regs.v[3].hi = 10;
    CHECK(m.step(kCode));
    CHECK(m.regs.v[2].lo == 0x4014000000000000ULL); /* 5.0 */
    CHECK(m.regs.v[2].hi == 0x4024000000000000ULL); /* 10.0 */

    /* fcvtzs v4.4s, v5.4s: f32 lanes -> signed int32 (truncate toward zero). */
    m.w32(kCode, kFcvtzsV4_4S);
    m.regs.v[5].lo = 0xbf8000003fc00000ULL; /* -1.0, 1.5 */
    m.regs.v[5].hi = 0xc08000003f000000ULL; /* -4.0, 0.5 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[4].lo == 0xffffffff00000001ULL);
    CHECK(m.regs.v[4].hi == 0xfffffffc00000000ULL);

    /* fcvtzu v6.2d, v7.2d: f64 lanes -> unsigned int64. */
    m.w32(kCode, kFcvtzuV6_2D);
    m.regs.v[7].lo = 0x4004000000000000ULL; /* 2.5 */
    m.regs.v[7].hi = 0x401f800000000000ULL; /* 7.875 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[6].lo == 2);
    CHECK(m.regs.v[6].hi == 7);

    /* fadd v0.4s, v1.4s, v2.4s: per-lane f32 add. */
    m.w32(kCode, kFaddV0_4S);
    m.regs.v[1].lo = 0x3f80000040400000ULL; /* 1.0, 3.0 */
    m.regs.v[1].hi = 0xbf8000003f800000ULL; /* 1.0, -1.0 */
    m.regs.v[2].lo = 0x3f8000003f800000ULL; /* 1.0, 1.0 */
    m.regs.v[2].hi = 0x3f8000003f800000ULL; /* 1.0, 1.0 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0x4000000040800000ULL); /* 4.0, 2.0 */
    CHECK(m.regs.v[0].hi == 0x0000000040000000ULL); /* 2.0, 0.0 */

    /* fsub v1.2d, v2.2d, v3.2d: 5.0-2.0, 1.0-4.0. */
    m.w32(kCode, kFsubV1_2D);
    m.regs.v[2].lo = 0x4014000000000000ULL; /* 5.0 */
    m.regs.v[2].hi = 0x3ff0000000000000ULL; /* 1.0 */
    m.regs.v[3].lo = 0x4000000000000000ULL; /* 2.0 */
    m.regs.v[3].hi = 0x4010000000000000ULL; /* 4.0 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[1].lo == 0x4008000000000000ULL); /* 3.0 */
    CHECK(m.regs.v[1].hi == 0xc008000000000000ULL); /* -3.0 */

    /* fmul v0.4s, v1.4s, v2.4s: 2.0*3.0, -1.5*2.0, 1.0*0.5, 4.0*0.25. */
    m.w32(kCode, kFmulV0_4S);
    m.regs.v[1].lo = 0x400000003fc00000ULL; /* 1.5, 2.0 */
    m.regs.v[1].hi = 0xc04000003f800000ULL; /* 1.0, -3.0 */
    m.regs.v[2].lo = 0x3f00000040000000ULL; /* 2.0, 0.5 */
    m.regs.v[2].hi = 0x3f0000003f000000ULL; /* 0.5, 0.5 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0x3f80000040400000ULL); /* 3.0, 1.0 */
    CHECK(m.regs.v[0].hi == 0xbfc000003f000000ULL); /* 0.5, -1.5 */

    /* fmul v4.2d, v5.2d, v6.2d: 2.0*4.0, 0.5*8.0. */
    m.w32(kCode, kFmulV4_2D);
    m.regs.v[5].lo = 0x4000000000000000ULL; /* 2.0 */
    m.regs.v[5].hi = 0x3fe0000000000000ULL; /* 0.5 */
    m.regs.v[6].lo = 0x4010000000000000ULL; /* 4.0 */
    m.regs.v[6].hi = 0x4020000000000000ULL; /* 8.0 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[4].lo == 0x4020000000000000ULL); /* 8.0 */
    CHECK(m.regs.v[4].hi == 0x4010000000000000ULL); /* 4.0 */

    /* fdiv v0.2d, v1.2d, v2.2d: 9.0/3.0, 1.0/4.0. */
    m.w32(kCode, kFdivV0_2D);
    m.regs.v[1].lo = 0x4022000000000000ULL; /* 9.0 */
    m.regs.v[1].hi = 0x3ff0000000000000ULL; /* 1.0 */
    m.regs.v[2].lo = 0x4008000000000000ULL; /* 3.0 */
    m.regs.v[2].hi = 0x4010000000000000ULL; /* 4.0 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0x4008000000000000ULL); /* 3.0 */
    CHECK(m.regs.v[0].hi == 0x3fd0000000000000ULL); /* 0.25 */

    /* fsqrt v4.2d, v5.2d: 4.0 -> 2.0, 9.0 -> 3.0. */
    m.w32(kCode, kFsqrtV4_2D);
    m.regs.v[5].lo = 0x4010000000000000ULL; /* 4.0 */
    m.regs.v[5].hi = 0x4022000000000000ULL; /* 9.0 */
    CHECK(m.step(kCode));
    CHECK(m.regs.v[4].lo == 0x4000000000000000ULL); /* 2.0 */
    CHECK(m.regs.v[4].hi == 0x4008000000000000ULL); /* 3.0 */
}

void test_jit_parity()
{
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");

    Machine m;
    m.w32(kCode, kFnegV0_2D);
    m.w32(kCode + 4, kHlt);
    m.regs.v[0].lo = 0x4000000000000000ULL;
    m.regs.v[0].hi = 0xc004000000000000ULL;
    m.regs.pc = kCode;
    m.regs.sp = kRamBase + 0x80000;

    LibXlt lib(m.ops);
    std::string err;
    CHECK(lib.init(&err));
    Stats stats{};
    CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
    CHECK(m.regs.v[0].lo == 0xc000000000000000ULL);
    CHECK(m.regs.v[0].hi == 0x4004000000000000ULL);
    CHECK(m.regs.halted != 0);

    /* Whole-vector int/conversion ops through the JIT: mvn, clz, scvtf,
     * fcvtzs in one block. */
    Machine m2;
    m2.w32(kCode, kMvnV0_16B);
    m2.w32(kCode + 4, kClzV2_4S);
    m2.w32(kCode + 8, kScvtfV0_4S);
    m2.w32(kCode + 12, kFcvtzsV4_4S);
    m2.w32(kCode + 16, kFaddV8_4S);
    m2.w32(kCode + 20, kHlt);
    m2.regs.v[1].lo = 0x0000000200000001ULL; /* mvn source */
    m2.regs.v[1].hi = 0ULL;
    m2.regs.v[3].lo = 0x0000000200000001ULL; /* clz source */
    m2.regs.v[3].hi = 0x0000000800000000ULL;
    m2.regs.v[5].lo = 0xbf8000003fc00000ULL; /* fcvtzs source */
    m2.regs.v[5].hi = 0xc08000003f000000ULL;
    m2.regs.v[9].lo = 0x3f80000040400000ULL; /* fadd source */
    m2.regs.v[9].hi = 0xbf8000003f800000ULL;
    m2.regs.v[10].lo = 0x3f8000003f800000ULL;
    m2.regs.v[10].hi = 0x3f8000003f800000ULL;
    m2.regs.pc = kCode;
    m2.regs.sp = kRamBase + 0x80000;

    LibXlt lib2(m2.ops);
    std::string err2;
    CHECK(lib2.init(&err2));
    Stats stats2{};
    CHECK(lib2.run(&m2.regs, 100, false, &stats2, &err2) == 0);
    CHECK(m2.regs.v[0].lo == 0x400000003f800000ULL); /* scvtf v0.4s, v1.4s = 1.0, 2.0 */
    CHECK(m2.regs.v[2].lo == 0x0000001e0000001fULL);
    CHECK(m2.regs.v[4].lo == 0xffffffff00000001ULL);
    CHECK(m2.regs.v[8].lo == 0x4000000040800000ULL); /* fadd v8.4s, v9.4s, v10.4s */
    CHECK(m2.regs.v[8].hi == 0x0000000040000000ULL);
    CHECK(m2.regs.halted != 0);
    unsetenv("XLT_JIT_THRESHOLD");
}

} // namespace

int main()
{
    test_decode();
    test_interpreter();
    test_jit_parity();
    if (g_failures == 0) {
        std::printf("p2_vec_fp_unary_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_vec_fp_unary_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
}
