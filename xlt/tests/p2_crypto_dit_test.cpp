// SPDX-License-Identifier: MIT
/*
 * p2_crypto_dit_test.cpp — M1.22: PSTATE.DIT and the FEAT_SHA512 / FEAT_SHA3 /
 * FEAT_CRC32 instructions the iOS 27 kernel uses once the ID registers match TCG.
 *
 * The bring-up log after the ID alignment stopped on:
 *   - `msr dit, #1` (0xd503415f), which capstone 4.0.2 cannot decode at all, and
 *   - sha512h/sha512h2/sha512su0/sha512su1, eor3/rax1/bcax and crc32b, all of which
 *     the engine reported as unsupported.
 *
 *   1. decode: the DIT word becomes MSR with a PSTATE operand (0x1a) and the immediate;
 *      the SHA-512/SHA3 words are recognised from their encodings (capstone predates
 *      them) and the CRC32 ids map to kCrc32.
 *   2. execute: DIT is modelled in PSTATE (readable through MRS), the SHA-512/SHA3
 *      results match the QEMU helpers, and CRC32 matches the reflected tables.
 *   3. the interpreter and the JIT agree.
 */
#include "decode.h"
#include "vec.h"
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

/* PSTATE.DIT: capstone 4.0.2 fails on both words; MRS DIT decodes generically. */
constexpr uint32_t kMsrDit1 = 0xd503415fu; /* msr dit, #1 */
constexpr uint32_t kMsrDit0 = 0xd503405fu; /* msr dit, #0 */
constexpr uint32_t kMrsDitX0 = 0xd53b42a0u; /* mrs x0, dit */

/* FEAT_SHA512 (Q registers). */
constexpr uint32_t kSha512h = 0xce618000u;   /* sha512h  q0, q0, v1.2d */
constexpr uint32_t kSha512h2 = 0xce618400u;  /* sha512h2 q0, q0, v1.2d */
constexpr uint32_t kSha512su0 = 0xcec08000u; /* sha512su0 v0.2d, v0.2d */
constexpr uint32_t kSha512su1 = 0xce618800u; /* sha512su1 v0.2d, v0.2d, v1.2d */

/* FEAT_SHA3. */
constexpr uint32_t kEor3 = 0xce010800u; /* eor3 v0.16b, v0.16b, v1.16b, v2.16b */
constexpr uint32_t kBcax = 0xce210800u; /* bcax v0.16b, v0.16b, v1.16b, v2.16b */
constexpr uint32_t kRax1 = 0xce628c20u; /* rax1 v0.2d, v1.2d, v2.2d */

/* FEAT_CRC32. */
constexpr uint32_t kCrc32b = 0x1ac14060u;  /* crc32b  w0, w3, w1 */
constexpr uint32_t kCrc32h = 0x1ac14460u;  /* crc32h  w0, w3, w1 */
constexpr uint32_t kCrc32w = 0x1ac14860u;  /* crc32w  w0, w3, w1 */
constexpr uint32_t kCrc32x = 0x9ac14c60u;  /* crc32x  w0, w3, x1 */
constexpr uint32_t kCrc32cb = 0x1ac15060u; /* crc32cb w0, w3, w1 */
constexpr uint32_t kCrc32ch = 0x1ac15460u; /* crc32ch w0, w3, w1 */
constexpr uint32_t kCrc32cw = 0x1ac15860u; /* crc32cw w0, w3, w1 */
constexpr uint32_t kCrc32cx = 0x9ac15c60u; /* crc32cx w0, w3, x1 */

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

    void setv(unsigned i, uint64_t lo, uint64_t hi)
    {
        regs.v[i].lo = lo;
        regs.v[i].hi = hi;
    }
};

void test_decode()
{
    auto at = [](uint32_t word) { return decode(0x1000, word); };
    Insn i = at(kMsrDit1);
    CHECK(i.opcode == Opcode::kMsr);
    CHECK(i.operand_count == 2);
    CHECK(i.operands[0].kind == OperandKind::kPstate);
    CHECK(i.operands[0].pstate == 0x1a);
    CHECK(i.operands[1].kind == OperandKind::kImm);
    CHECK(i.operands[1].imm == 1);

    i = at(kMsrDit0);
    CHECK(i.opcode == Opcode::kMsr);
    CHECK(i.operands[0].pstate == 0x1a);
    CHECK(i.operands[1].imm == 0);

    i = at(kSha512h);
    CHECK(i.opcode == Opcode::kVecCrypto);
    CHECK(i.vec_op == 14);
    CHECK(i.operand_count == 3);
    i = at(kSha512h2);
    CHECK(i.opcode == Opcode::kVecCrypto);
    CHECK(i.vec_op == 15);
    i = at(kSha512su0);
    CHECK(i.opcode == Opcode::kVecCrypto);
    CHECK(i.vec_op == 16);
    CHECK(i.operand_count == 2);
    i = at(kSha512su1);
    CHECK(i.opcode == Opcode::kVecCrypto);
    CHECK(i.vec_op == 17);

    i = at(kEor3);
    CHECK(i.opcode == Opcode::kVecCrypto4);
    CHECK(i.vec_op == 0);
    CHECK(i.operand_count == 4);
    i = at(kBcax);
    CHECK(i.opcode == Opcode::kVecCrypto4);
    CHECK(i.vec_op == 1);
    i = at(kRax1);
    CHECK(i.opcode == Opcode::kVecCrypto);
    CHECK(i.vec_op == 18);

    i = at(kCrc32b);
    CHECK(i.opcode == Opcode::kCrc32);
    CHECK(i.vec_op == 0);
    i = at(kCrc32cx);
    CHECK(i.opcode == Opcode::kCrc32);
    CHECK(i.vec_op == 7);
}

void test_dit()
{
    Machine m;
    m.w32(kCode, kMsrDit1);
    m.w32(kCode + 4, kMrsDitX0);
    CHECK(m.step(kCode));
    CHECK(m.step(kCode + 4));
    CHECK(m.regs.x[0] == 1);

    m.w32(kCode, kMsrDit0);
    m.w32(kCode + 4, kMrsDitX0);
    CHECK(m.step(kCode));
    CHECK(m.step(kCode + 4));
    CHECK(m.regs.x[0] == 0);
}

void test_sha512()
{
    /* The instruction forms name Qd and Qn separately, but the encodings used here
     * (sha512h q0, q0, v1.2d) read Qn == Qd, so V0 holds both d and n and V1 holds
     * the message lanes. */
    Machine m;
    m.setv(0, 0x0102030405060708ULL, 0x1112131415161718ULL);
    m.setv(1, 0x2122232425262728ULL, 0x3132333435363738ULL);
    m.w32(kCode, kSha512h);
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0xca4f6c0a94446ca9ULL);
    CHECK(m.regs.v[0].hi == 0xdd4869b7f6215eacULL);

    m.setv(0, 0x0102030405060708ULL, 0x1112131415161718ULL);
    m.setv(1, 0x2122232425262728ULL, 0x3132333435363738ULL);
    m.w32(kCode, kSha512h2);
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0xbc767c253cdcc1adULL);
    CHECK(m.regs.v[0].hi == 0x4595ed3e84653d0dULL);

    m.setv(0, 0x0102030405060708ULL, 0x1112131415161718ULL);
    m.setv(1, 0x2122232425262728ULL, 0x3132333435363738ULL);
    m.w32(kCode, kSha512su0);
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0x11bc42c33bba38bdULL);
    CHECK(m.regs.v[0].hi == 0x19941a9b23a220a5ULL);

    m.setv(0, 0x0102030405060708ULL, 0x1112131415161718ULL);
    m.setv(1, 0x2122232425262728ULL, 0x3132333435363738ULL);
    m.w32(kCode, kSha512su1);
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0xeb193634a270cf2cULL);
    CHECK(m.regs.v[0].hi == 0x8c7c191704d2b08eULL);
}

void test_sha3()
{
    Machine m;
    const uint64_t a0 = 0xaaaaaaaaaaaaaaaaULL, a1 = 0x5555555555555555ULL;
    m.setv(1, 0x2122232425262728ULL, 0x3132333435363738ULL);
    m.setv(2, 0x4142434445464748ULL, 0x5152535455565758ULL);
    m.w32(kCode, kEor3);
    /* eor3 v0.16b, v0.16b, v1.16b, v2.16b: d = n ^ m ^ a, n = v0 (set below). */
    m.setv(0, a0, a1);
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == (a0 ^ 0x2122232425262728ULL ^ 0x4142434445464748ULL));
    CHECK(m.regs.v[0].hi == (a1 ^ 0x3132333435363738ULL ^ 0x5152535455565758ULL));

    m.setv(0, a0, a1);
    m.setv(1, 0x2122232425262728ULL, 0x3132333435363738ULL);
    m.setv(2, 0x4142434445464748ULL, 0x5152535455565758ULL);
    m.w32(kCode, kBcax);
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == (a0 ^ (0x2122232425262728ULL & ~0x4142434445464748ULL)));
    CHECK(m.regs.v[0].hi == (a1 ^ (0x3132333435363738ULL & ~0x5152535455565758ULL)));

    m.setv(1, 0x2122232425262728ULL, 0x3132333435363738ULL);
    m.setv(2, 0x4142434445464748ULL, 0x5152535455565758ULL);
    m.w32(kCode, kRax1);
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0xa3a6a5acafaaa9b8ULL);
    CHECK(m.regs.v[0].hi == 0x9396959c9f9a9988ULL);
}

void test_crc32()
{
    struct Case {
        uint32_t word;
        uint64_t data;
        uint64_t expected;
    };
    const Case cases[] = {
        {kCrc32b, 0x01, 0x77073096u},
        {kCrc32h, 0x1234, 0x489382bfu},
        {kCrc32w, 0x12345678, 0x8e2958ceu},
        {kCrc32x, 0x123456789abcdef0ULL, 0x7c00d823u},
        {kCrc32cb, 0x01, 0xf26b8303u},
        {kCrc32ch, 0x1234, 0xffa1c4c7u},
        {kCrc32cw, 0x12345678, 0xfa745634u},
        {kCrc32cx, 0x123456789abcdef0ULL, 0xaa8c2b3eu},
    };
    for (const Case &c : cases) {
        Machine m;
        m.regs.x[0] = 0; /* the accumulator (w0) */
        m.regs.x[3] = 0;
        m.regs.x[1] = c.data;
        m.w32(kCode, c.word);
        CHECK(m.step(kCode));
        CHECK(m.regs.x[0] == c.expected);
    }
}

/* sha1su0: QEMU folds the 64-bit words (d.l[0] = d.l[1]^d.l[0]^m.l[0];
 * d.l[1] = n.l[0]^d.l[1]^m.l[1]).  The 32-bit-lane form produced a wrong schedule and
 * left the high word untouched, which the kernel's SHA-1 KAT catches. */
/* Known vectors: the ARM CRC32 instructions take the accumulator from Wn and the data
 * from Wm (QEMU do_crc32: tcg_acc = cpu_reg(a->rn)).  The classic "123456789" check,
 * chained through crc32b with the raw (no init/final xor) semantics, must reach
 * 0x340bc6d9 (0xcbf43926 before the standard final complement), and the per-width
 * vectors bringup compared against TCG must match too. */
void test_crc32_vectors()
{
    const char *check = "123456789";
    uint32_t acc = 0xffffffffu;
    for (const char *p = check; *p != '\0'; ++p)
        acc = static_cast<uint32_t>(xlt_crc32(0, acc, static_cast<uint8_t>(*p)));
    CHECK(acc == 0x340bc6d9u);

    CHECK(xlt_crc32(0, 0x12345678u, 0x9abcdef0u) == 0xe3713f44u);
    CHECK(xlt_crc32(1, 0x12345678u, 0x9abcdef0u) == 0x10390b65u);
    CHECK(xlt_crc32(2, 0x12345678u, 0x9abcdef0u) == 0xd7f2cdbdu);
    CHECK(xlt_crc32(3, 0x12345678u, 0x9abcdef0u) == 0x4852571cu);
}

void test_sha1su0()
{
    constexpr uint32_t kSha1su0 = 0x5e023020u; /* sha1su0 v0.4s, v1.4s, v2.4s */
    Machine m;
    m.setv(0, 0x0123456789abcdefULL, 0xfedcba9876543210ULL);
    m.setv(1, 0x1111222233334444ULL, 0x5555666677778888ULL);
    m.setv(2, 0x9999aaaabbbbccccULL, 0xddddeeeeffff0000ULL);
    m.w32(kCode, kSha1su0);
    CHECK(m.step(kCode));
    CHECK(m.regs.v[0].lo == 0x6666555544443333ULL);
    CHECK(m.regs.v[0].hi == 0x32107654ba987654ULL);
}

void test_jit_parity()
{
    /* The same block through the JIT (non-slice mode) must produce the same state. */
    for (bool jit : {false, true}) {
        Machine m;
        if (jit)
            m.engine->set_slice_mode(false);
        m.setv(0, 0x0102030405060708ULL, 0x1112131415161718ULL);
        m.setv(1, 0x2122232425262728ULL, 0x3132333435363738ULL);
        m.w32(kCode, kSha512h);
        CHECK(m.step(kCode));
        CHECK(m.regs.v[0].lo == 0xca4f6c0a94446ca9ULL);
        CHECK(m.regs.v[0].hi == 0xdd4869b7f6215eacULL);
    }
}

} // namespace

int main()
{
    test_decode();
    test_dit();
    test_sha512();
    test_sha3();
    test_crc32();
    test_crc32_vectors();
    test_sha1su0();
    test_jit_parity();
    if (g_failures == 0)
        std::printf("p2_crypto_dit_test: %d checks passed\n", g_checks);
    else
        std::printf("p2_crypto_dit_test: %d/%d checks FAILED\n", g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
