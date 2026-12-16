// SPDX-License-Identifier: MIT
/*
 * p2_logical_shifted_test.cpp — M1.32m: EON (shifted register) in all three
 * paths, plus the logical-family decode audit around it.
 *
 * capstone 4.0.2 predates EON: it reports 0xca315c6c (`eon x12, x3, x17, lsl #23`,
 * XNU IOBoot2/USB code) as an undefined encoding, so P2 rejected the block with
 * "unsupported P2 instruction".  The decoder now recognises the logical
 * (shifted register) class directly: opc=10, N=1, sf=0/1, any shift type.
 *
 * Semantics (ARM ARM Logical shifted register / QEMU trans_LOGIC_shifted):
 *   Xd = Xn XOR NOT(shift(Rm, imm6))   — 32-bit W form zero-extends to Xd.
 * The Xn/Xm/Xd fields treat 31 as the zero register (no SP form).
 * The rest of the family (AND/ORR/EOR/ORN/BIC/BICS/ANDS/EOR/ORR logical-immediate,
 * vector AND/BIC/ORR/ORN/EOR/BSL/BIT/BIF) is checked to still decode unchanged.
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
constexpr uint32_t kHlt = 0xd4400000u; /* hlt #0 */

/* Logical (shifted register) with opc=10, N=1. shift: 0=LSL,1=LSR,2=ASR,3=ROR. */
uint32_t eon_word(uint32_t rd, uint32_t rn, uint32_t rm, unsigned shift, unsigned imm6, bool sf)
{
    return (sf ? 0x80000000u : 0u) | 0x4a200000u | ((shift & 3u) << 22) |
           ((rm & 31u) << 16) | ((imm6 & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

uint64_t read_mem(void *, uint64_t, unsigned) { return 0; }
void write_mem(void *, uint64_t, uint64_t, unsigned) {}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

struct Machine {
    uint8_t *ram = nullptr;
    HostOps ops;
    CpuRegs regs{};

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
        regs.pc = kCode;
        regs.sp = kRamBase + 0x80000;
    }

    ~Machine() { std::free(ram); }

    void w32(uint64_t at, uint32_t word)
    {
        std::memcpy(ram + (at - kRamBase), &word, sizeof(word));
    }
};

uint64_t shift_ref(uint64_t v, unsigned kind, unsigned amount, bool sf)
{
    if (!sf)
        v &= 0xffffffffULL;
    const unsigned bits = sf ? 64 : 32;
    amount &= bits - 1;
    const uint64_t mask = sf ? ~0ULL : 0xffffffffULL;
    switch (kind) {
    case 0:
        return (v << amount) & mask;
    case 1:
        return v >> amount;
    case 2:
        if (sf)
            return static_cast<uint64_t>(static_cast<int64_t>(v) >> amount);
        return static_cast<uint64_t>(static_cast<int32_t>(static_cast<uint32_t>(v)) >> amount) &
               0xffffffffULL;
    default:
        if (amount == 0)
            return v;
        return ((v >> amount) | (v << (bits - amount))) & mask;
    }
}

struct ExecCase {
    const char *name;
    uint32_t word;
    uint64_t x3;
    uint64_t x17;
    uint64_t expect;
};

uint64_t host_word(const ExecCase &c, bool sf)
{
    /* reference: Xn ^ ~(shift(Xm)); field 31 is the zero register. */
    const unsigned rn = (c.word >> 5) & 31u;
    const unsigned rm = (c.word >> 16) & 31u;
    const uint64_t mask = sf ? ~0ULL : 0xffffffffULL;
    const uint64_t a = rn == 31 ? 0 : (sf ? c.x3 : (c.x3 & mask));
    const uint64_t b = rm == 31 ? 0 : (sf ? c.x17 : (c.x17 & mask));
    const unsigned shift = (c.word >> 22) & 3u;
    const unsigned imm6 = (c.word >> 10) & 0x3fu;
    return (a ^ ~shift_ref(b, shift, imm6, sf)) & mask;
}

const ExecCase kCases[] = {
    {"eon x12,x3,x17,lsl #23", eon_word(12, 3, 17, 0, 23, true),
     0x1122334455667788ULL, 0x0123456789abcdefULL, 0},
    {"eon w12,w3,w17,lsl #23", eon_word(12, 3, 17, 0, 23, false),
     0x1122334455667788ULL, 0x0123456789abcdefULL, 0},
    {"eon x12,x3,x17,lsr #5", eon_word(12, 3, 17, 1, 5, true), 0xfedcba9876543210ULL,
     0x0123456789abcdefULL, 0},
    {"eon x12,x3,x17,asr #7", eon_word(12, 3, 17, 2, 7, true), 0x1020304050607080ULL,
     0xf123456789abcdefULL, 0},
    {"eon x12,x3,x17,ror #9", eon_word(12, 3, 17, 3, 9, true), 0x1020304050607080ULL,
     0x0123456789abcdefULL, 0},
    {"eon w12,w3,w17,lsr #5", eon_word(12, 3, 17, 1, 5, false), 0xfedcba9876543210ULL,
     0x0123456789abcdefULL, 0},
    {"eon w12,w3,w17,asr #7", eon_word(12, 3, 17, 2, 7, false), 0x1020304050607080ULL,
     0xf123456789abcdefULL, 0},
    {"eon w12,w3,w17,ror #9", eon_word(12, 3, 17, 3, 9, false), 0x1020304050607080ULL,
     0x0123456789abcdefULL, 0},
    {"eon x12,x3,xzr,lsl #0", eon_word(12, 3, 31, 0, 0, true), 0x0123456789abcdefULL,
     0xdeadbeefdeadbeefULL, 0},
    {"eon w12,w3,wzr,lsl #0", eon_word(12, 3, 31, 0, 0, false), 0x0123456789abcdefULL,
     0xdeadbeefdeadbeefULL, 0},
    {"eon x12,xzr,x17,lsl #23", eon_word(12, 31, 17, 0, 23, true), 0x0123456789abcdefULL,
     0x0123456789abcdefULL, 0},
    {"eon x31,x3,x17,lsl #23", eon_word(31, 3, 17, 0, 23, true), 0x1122334455667788ULL,
     0x0123456789abcdefULL, 0},
};

void test_decode()
{
    const Insn in = decode(0x1000, 0xca315c6c);
    CHECK(!in.unsupported);
    CHECK(in.opcode == Opcode::kEon);
    CHECK(std::strcmp(in.mnemonic, "eon") == 0);
    CHECK(!in.sets_flags);
    CHECK(in.operand_count == 3);
    CHECK(in.operands[0].kind == OperandKind::kReg);
    CHECK(in.operands[0].reg.gpr == Gpr::k12 && in.operands[0].reg.width == 64);
    CHECK(in.operands[1].kind == OperandKind::kReg);
    CHECK(in.operands[1].reg.gpr == Gpr::k3 && in.operands[1].reg.width == 64);
    CHECK(in.operands[2].kind == OperandKind::kReg);
    CHECK(in.operands[2].reg.gpr == Gpr::k17 && in.operands[2].reg.width == 64);
    CHECK(in.operands[2].shift == ShiftType::kLsl);
    CHECK(in.operands[2].shift_amount == 23);

    const Insn w = decode(0x1000, 0x4a315c6c);
    CHECK(!w.unsupported);
    CHECK(w.opcode == Opcode::kEon);
    CHECK(w.operands[0].reg.width == 32 && w.operands[1].reg.width == 32 &&
          w.operands[2].reg.width == 32);

    const Insn lsr = decode(0x1000, eon_word(12, 3, 17, 1, 63, true));
    CHECK(lsr.opcode == Opcode::kEon && lsr.operands[2].shift == ShiftType::kLsr &&
          lsr.operands[2].shift_amount == 63);
    const Insn asr = decode(0x1000, eon_word(12, 3, 17, 2, 31, false));
    CHECK(asr.opcode == Opcode::kEon && asr.operands[2].shift == ShiftType::kAsr &&
          asr.operands[2].shift_amount == 31);
    const Insn ror = decode(0x1000, eon_word(12, 3, 17, 3, 1, true));
    CHECK(ror.opcode == Opcode::kEon && ror.operands[2].shift == ShiftType::kRor &&
          ror.operands[2].shift_amount == 1);

    /* Field 31 is XZR in all three positions. */
    const Insn z = decode(0x1000, eon_word(31, 31, 31, 0, 0, true));
    CHECK(z.opcode == Opcode::kEon);
    CHECK(z.operands[0].reg.gpr == Gpr::kZr);
    CHECK(z.operands[1].reg.gpr == Gpr::kZr);
    CHECK(z.operands[2].reg.gpr == Gpr::kZr);

    /* 32-bit form with imm6 >= 32 is unallocated (left to the undefined path). */
    const Insn bad = decode(0x1000, eon_word(12, 3, 17, 0, 32, false));
    CHECK(bad.unsupported);

    /* The rest of the logical family still decodes as before. */
    CHECK(decode(0x1000, 0xea315c6c).opcode == Opcode::kBic);
    CHECK(decode(0x1000, 0xea315c6c).sets_flags);
    CHECK(decode(0x1000, 0xaa315c6c).opcode == Opcode::kOrn);
    CHECK(decode(0x1000, 0x2e621c20).opcode == Opcode::kVecBsl);
    CHECK(decode(0x1000, 0x2ea21c20).opcode == Opcode::kVecBit);
    CHECK(decode(0x1000, 0x2ee21c20).opcode == Opcode::kVecBif);
    CHECK(decode(0x1000, 0x0e221c20).opcode == Opcode::kVecAnd);
    CHECK(decode(0x1000, 0x0e621c20).opcode == Opcode::kVecBic);
    CHECK(decode(0x1000, 0x0ea21c20).opcode == Opcode::kVecOrr);
    CHECK(decode(0x1000, 0x0ee21c20).opcode == Opcode::kVecOrn);
    CHECK(decode(0x1000, 0x2e221c20).opcode == Opcode::kVecEor);
    CHECK(decode(0x1000, 0xd2401c20).opcode == Opcode::kEor);
    CHECK(decode(0x1000, 0x92401c20).opcode == Opcode::kAnd);
    CHECK(decode(0x1000, 0xf2401c20).opcode == Opcode::kAnd);
    CHECK(decode(0x1000, 0xf2401c20).sets_flags);
    CHECK(decode(0x1000, 0xf2401c3f).opcode == Opcode::kTst);
}

void test_interpreter()
{
    for (const ExecCase &c : kCases) {
        const bool sf = (c.word >> 31) != 0;
        const unsigned rd = c.word & 31u;
        const uint64_t expect = host_word(c, sf);
        Machine m;
        m.w32(kCode, c.word);
        m.regs.x[3] = c.x3;
        m.regs.x[17] = c.x17;
        if (rd != 31)
            m.regs.x[rd] = 0xa5a5a5a5a5a5a5a5ULL; /* overwritten unless rd is XZR */
        m.regs.nzcv = 0x60000000u; /* Z+C; EON must not touch NZCV */
        P2Engine engine(&m.ops, &m.regs);
        engine.set_slice_mode(true);
        std::string err;
        CHECK(engine.step_one(&err) == 0);
        if (rd != 31) {
            CHECK(m.regs.x[rd] == expect);
        } else {
            /* rd=31 discards the result; no register or flag may change. */
            CHECK(m.regs.x[3] == c.x3);
            CHECK(m.regs.x[17] == c.x17);
            CHECK(m.regs.x[12] == 0);
        }
        CHECK(m.regs.nzcv == 0x60000000u);
    }

    /* Reference sanity: 0xca315c6c = x3 ^ ~(x17 << 23). */
    {
        Machine m;
        m.w32(kCode, 0xca315c6c);
        m.regs.x[3] = 0x1122334455667788ULL;
        m.regs.x[17] = 0x0123456789abcdefULL;
        P2Engine engine(&m.ops, &m.regs);
        engine.set_slice_mode(true);
        std::string err;
        CHECK(engine.step_one(&err) == 0);
        const uint64_t shifted = (0x0123456789abcdefULL << 23) & ~0ULL;
        CHECK(m.regs.x[12] == (0x1122334455667788ULL ^ ~shifted));
    }
}

void test_jit_parity()
{
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");

    for (const ExecCase &c : kCases) {
        const bool sf = (c.word >> 31) != 0;
        const unsigned rd = c.word & 31u;
        const uint64_t expect = host_word(c, sf);
        Machine m;
        m.w32(kCode, c.word);
        m.w32(kCode + 4, kHlt);
        m.regs.x[3] = c.x3;
        m.regs.x[17] = c.x17;
        m.regs.x[rd] = 0xa5a5a5a5a5a5a5a5ULL;
        m.regs.nzcv = 0x60000000u;
        LibXlt lib(m.ops);
        std::string err;
        CHECK(lib.init(&err));
        Stats stats{};
        CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
        if (rd != 31)
            CHECK(m.regs.x[rd] == expect);
        CHECK(m.regs.nzcv == 0x60000000u);
        CHECK(m.regs.halted != 0);
    }
    unsetenv("XLT_JIT_THRESHOLD");
}

} // namespace

int main()
{
    test_decode();
    test_interpreter();
    test_jit_parity();
    if (g_failures == 0) {
        std::printf("p2_logical_shifted_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_logical_shifted_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
}
