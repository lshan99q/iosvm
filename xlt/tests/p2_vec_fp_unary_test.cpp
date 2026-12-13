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
