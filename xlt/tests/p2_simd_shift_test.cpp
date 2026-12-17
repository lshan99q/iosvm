// SPDX-License-Identifier: MIT
/*
 * p2_simd_shift_test.cpp — M1.8: Advanced SIMD scalar (D) shifts by immediate.
 *
 * The iOS 27 bring-up stalled on `shl d6, d5, #0x24` (0x5f6454a6) at PC
 * 0x700aa22c: the decoder already routed the SHL/USHR/SSHR/SLI/SRI family to
 * kVecShiftImm, but the shape check only accepted vector arrangements (capstone
 * reports a 64-bit scalar as a VAS-less D register), so the word came back
 * kUnsupported and the engine stopped with "unsupported P2 instruction".
 *
 * The scalar forms are one 64-bit lane of the same operation, and the
 * architectural rule that the upper 64 bits of the destination are zeroed is
 * exactly the executor's vec_is_64() rule.  The decoder now labels the operands
 * 1D (access_width 8, access_count 1) and the existing kVecShiftImm path in p2.cpp
 * and lift.cpp executes them unchanged.
 *
 *   1. decode: every scalar shift mnemonic maps to kVecShiftImm with the right
 *      vec_op/imm/shape, including the t17 word itself.
 *   2. execute: each operation computes the Arm ARM result and zeroes the upper
 *      64 bits, driven through P2Engine::step_one() at the real t17 PC
 *      (0x700aa22c) to replay the bring-up failure.
 *   3. the vector forms are unaffected (the 1D special case is scalar-only).
 */
#include "decode.h"
#include "libxlt_c.h"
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

/* The bring-up failure lived at guest VA 0x700aa22c; keep the same window so the
 * replay executes the instruction at the PC that actually failed. */
constexpr uint64_t kRamBase = 0x70000000ULL;
constexpr uint64_t kRamSize = 0x100000ULL;
constexpr uint64_t kT17Pc = 0x700aa22cULL;
constexpr uint64_t kCode = kRamBase + 0x1000;

/* Scalar shift encodings (D form).  #0x24 at 0x700aa22c is the t17 instruction. */
constexpr uint32_t kShlD6D5x24 = 0x5f6454a6u; /* shl  d6, d5, #0x24 */
constexpr uint32_t kShlD6D5x1 = 0x5f4154a6u;  /* shl  d6, d5, #1 */
constexpr uint32_t kSshrD6D5x63 = 0x5f4104a6u; /* sshr d6, d5, #0x3f */
constexpr uint32_t kSshrD6D5x2 = 0x5f7e04a6u;  /* sshr d6, d5, #2 */
constexpr uint32_t kUshrD6D5x63 = 0x7f4104a6u; /* ushr d6, d5, #0x3f */
constexpr uint32_t kSliD6D5x4 = 0x7f4454a6u;  /* sli  d6, d5, #4 */
constexpr uint32_t kSriD6D5x4 = 0x7f7c44a6u;  /* sri  d6, d5, #4 */
constexpr uint32_t kSrsraD6D5x2 = 0x5f7e34a6u; /* srsra d6, d5, #2 */
constexpr uint32_t kUrsraD6D5x2 = 0x7f7e24a6u; /* urshr d6, d5, #2 */
constexpr uint32_t kSsraD6D5x2 = 0x5f7e14a6u;  /* ssra d6, d5, #2 */
constexpr uint32_t kUsraD6D5x2 = 0x7f7e14a6u;  /* usra d6, d5, #2 */
constexpr uint32_t kSriD6D5x64 = 0x7f4044a6u;  /* sri  d6, d5, #0x40 */

/* Vector form of the same operation, for the regression check. */
constexpr uint32_t kShlV0V1x24 = 0x4f645420u; /* shl v0.2d, v1.2d, #0x24 */

uint64_t read_mem(void *, uint64_t, unsigned)
{
    return 0;
}

void write_mem(void *, uint64_t, uint64_t, unsigned) {}

void semihost(void *, CpuRegs *regs)
{
    regs->halted = 1;
}

void fatal(void *, const char *, int)
{
    std::abort();
}

struct Machine {
    uint8_t *ram = nullptr;
    HostOps ops;
    CpuRegs regs{};
    P2Engine *engine = nullptr;

    Machine()
    {
        ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
        if (ram == nullptr) {
            std::abort();
        }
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

    void load(uint64_t at, uint32_t word)
    {
        std::memcpy(ram + (at - kRamBase), &word, sizeof(word));
    }

    /* Execute one instruction with d5 as the source and d6 as the destination. */
    void run(uint64_t at, uint32_t word, uint64_t src, uint64_t dst = 0)
    {
        load(at, word);
        regs = CpuRegs{};
        regs.pc = at;
        regs.v[5].lo = src;
        regs.v[5].hi = 0xdeadbeefdeadbeefULL;
        regs.v[6].lo = dst;
        regs.v[6].hi = 0xdeadbeefdeadbeefULL;
        std::string error;
        const int rc = engine->step_one(&error);
        if (rc != 0) {
            std::fprintf(stderr, "step failed: %s\n", error.c_str());
            ++g_failures;
        }
    }
};

const Operand &op(const Insn &insn, unsigned index)
{
    return insn.operands[index];
}

/* ------------------------------------------------------------------ */
/* 1. Decode: the whole scalar family lands on kVecShiftImm. */

void test_decode_scalar_family()
{
    struct Case {
        uint32_t word;
        uint8_t vec_op;
        uint64_t imm;
        const char *name;
    };
    const Case cases[] = {
        {kShlD6D5x24, 0, 0x24, "shl"},
        {kShlD6D5x1, 0, 1, "shl"},
        {kSshrD6D5x63, 2, 0x3f, "sshr"},
        {kUshrD6D5x63, 1, 0x3f, "ushr"},
        {kSliD6D5x4, 10, 4, "sli"},
        {kSriD6D5x4, 11, 4, "sri"},
        {kSrsraD6D5x2, 7, 2, "srsra"},
        {kUrsraD6D5x2, 6, 2, "urshr"},
        {kSsraD6D5x2, 8, 2, "ssra"},
        {kUsraD6D5x2, 9, 2, "usra"},
    };
    for (const Case &c : cases) {
        const Insn insn = decode(kT17Pc, c.word);
        CHECK(!insn.unsupported);
        CHECK(insn.opcode == Opcode::kVecShiftImm);
        CHECK(insn.vec_op == c.vec_op);
        CHECK(insn.operand_count == 3);
        CHECK(op(insn, 0).kind == OperandKind::kVec && op(insn, 0).vec == 6);
        CHECK(op(insn, 1).kind == OperandKind::kVec && op(insn, 1).vec == 5);
        CHECK(op(insn, 2).kind == OperandKind::kImm && op(insn, 2).imm == c.imm);
        /* One 64-bit lane, upper half zeroed by the executor. */
        CHECK(insn.access_width == 8 && insn.access_count == 1);
        CHECK(!insn.vec_upper);
        (void)c.name;
    }

    /* The one encoding the vector path cannot express yet (right shift by the full
     * element width) stays unsupported instead of running with a masked count. */
    const Insn full = decode(kT17Pc, kSriD6D5x64);
    CHECK(full.unsupported);

    /* The vector form is untouched: 2D still carries the VAS and 2 lanes. */
    const Insn vec = decode(kT17Pc, kShlV0V1x24);
    CHECK(!vec.unsupported);
    CHECK(vec.opcode == Opcode::kVecShiftImm && vec.vec_op == 0);
    CHECK(vec.operands[2].imm == 0x24);
    CHECK(vec.access_width == 8 && vec.access_count == 2);
}

/* ------------------------------------------------------------------ */
/* 2. Execute: results match the Arm ARM and the upper lane is zeroed. */

void test_execute_shl()
{
    Machine m;
    /* The exact t17 failure: shl d6, d5, #0x24 at 0x700aa22c. */
    const uint64_t src = 0x0123456789abcdefULL;
    m.run(kT17Pc, kShlD6D5x24, src);
    CHECK(m.regs.pc == kT17Pc + 4);
    CHECK(m.regs.v[6].lo == (src << 0x24));
    CHECK(m.regs.v[6].hi == 0);
    CHECK(!m.regs.halted);

    m.run(kCode, kShlD6D5x1, 0x8000000000000001ULL);
    CHECK(m.regs.v[6].lo == 0x0000000000000002ULL);
    CHECK(m.regs.v[6].hi == 0);
}

void test_execute_shift_right()
{
    Machine m;
    /* Arithmetic: 0x8000.. >> 63 is all ones, 0x4000.. >> 63 is zero. */
    m.run(kCode, kSshrD6D5x63, 0x8000000000000000ULL);
    CHECK(m.regs.v[6].lo == 0xffffffffffffffffULL);
    m.run(kCode, kSshrD6D5x63, 0x4000000000000000ULL);
    CHECK(m.regs.v[6].lo == 0);
    /* Logical: the top bit shifts into the low bit. */
    m.run(kCode, kUshrD6D5x63, 0x8000000000000000ULL);
    CHECK(m.regs.v[6].lo == 1);
    CHECK(m.regs.v[6].hi == 0);
    /* sshr #2 keeps the sign. */
    m.run(kCode, kSshrD6D5x2, 0xfffffffffffffff8ULL);
    CHECK(m.regs.v[6].lo == 0xfffffffffffffffeULL);
}

void test_execute_insert()
{
    Machine m;
    /* sli keeps the low <shift> bits of the destination. */
    m.run(kCode, kSliD6D5x4, 0x123, 0xabc);
    CHECK(m.regs.v[6].lo == ((0xabcULL & 0xf) | ((0x123ULL << 4) & ~0xfULL)));
    CHECK(m.regs.v[6].hi == 0);
    /* sri keeps the top bits of the destination. */
    m.run(kCode, kSriD6D5x4, 0xdeadbeefULL, 0xffffffffffffffffULL);
    CHECK(m.regs.v[6].lo ==
          ((0xffffffffffffffffULL & ~((1ULL << 60) - 1)) | (0xdeadbeefULL >> 4)));
    CHECK(m.regs.v[6].hi == 0);
}

void test_execute_accumulate()
{
    Machine m;
    /* ssra d6, d5, #2: d6 += d5 asr 2. */
    m.run(kCode, kSsraD6D5x2, 8, 5);
    CHECK(m.regs.v[6].lo == 7);
    /* usra d6, d5, #2: d6 += d5 lsr 2 (logical, no sign extension). */
    m.run(kCode, kUsraD6D5x2, 0xfffffffffffffff8ULL, 1);
    CHECK(m.regs.v[6].lo == 1 + (0xfffffffffffffff8ULL >> 2));
    /* srsra rounds: (8 + 2) >> 2 == 2. */
    m.run(kCode, kSrsraD6D5x2, 8, 5);
    CHECK(m.regs.v[6].lo == 7);
    /* urshr rounds logically. */
    m.run(kCode, kUrsraD6D5x2, 7, 0);
    CHECK(m.regs.v[6].lo == ((7 + 2) >> 2));
}

/* ------------------------------------------------------------------ */
/* 3. JIT path: the accelerator's C ABI compiles blocks through lift.cpp, which
 * shares the kVecShiftImm executor with the interpreter.  Drive the t17 word
 * through xlt_engine_run_vcpu() so a JIT-only regression cannot hide. */

namespace jitfix
{

uint8_t *g_ram = nullptr;

uint64_t jread(void *, uint64_t addr, unsigned size)
{
    uint64_t value = 0;
    if (addr < kRamBase || addr + size > kRamBase + kRamSize || size > 8) {
        return 0;
    }
    std::memcpy(&value, g_ram + (addr - kRamBase), size);
    return value;
}

void jwrite(void *, uint64_t addr, uint64_t value, unsigned size)
{
    if (addr < kRamBase || addr + size > kRamBase + kRamSize || size > 8) {
        return;
    }
    std::memcpy(g_ram + (addr - kRamBase), &value, size);
}

void jfatal(void *, const char *message, int)
{
    std::fprintf(stderr, "p2_simd_shift_test: fatal: %s\n", message);
    std::abort();
}

void jhalt(void *, xlt_cpu_regs *regs)
{
    regs->halted = 1;
}

} // namespace jitfix

void test_jit_scalar_shift()
{
    using namespace jitfix;
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr) {
        std::abort();
    }
    std::memcpy(g_ram + (kCode - kRamBase), &kShlD6D5x24, 4);
    const uint32_t hlt = 0xd45e0000u; /* hlt #0xf000: semihosting hook halts */
    std::memcpy(g_ram + (kCode + 4 - kRamBase), &hlt, 4);

    xlt_host_ops ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = jread;
    ops.write_mem = jwrite;
    ops.fatal = jfatal;
    ops.semihost = jhalt;
    ops.install_signal_handlers = 0;

    xlt_engine *engine = xlt_engine_create(&ops);
    CHECK(engine != nullptr);
    char buf[256] = {};
    CHECK(xlt_engine_init(engine, buf, sizeof(buf)) == 0);

    xlt_cpu_regs regs{};
    regs.pc = kCode;
    const uint64_t src = 0x0123456789abcdefULL;
    regs.v[5].lo = src;
    regs.v[5].hi = 0xdeadbeefdeadbeefULL;
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);

    int reason = -1;
    CHECK(xlt_engine_run_vcpu(engine, 0, 1000, &reason, buf, sizeof(buf)) == 0);
    CHECK(reason == 0);
    CHECK(regs.halted != 0);
    CHECK(regs.v[6].lo == (src << 0x24));
    CHECK(regs.v[6].hi == 0);

    xlt_engine_destroy(engine);
    std::free(g_ram);
    g_ram = nullptr;
}

} // namespace

int main()
{
    test_decode_scalar_family();
    test_execute_shl();
    test_execute_shift_right();
    test_execute_insert();
    test_execute_accumulate();
    test_jit_scalar_shift();

    std::fprintf(stderr, "p2_simd_shift_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
