// SPDX-License-Identifier: MIT
/*
 * p2_vec_by_elem_test.cpp — vector-by-element multiply/accumulate forms
 * (`umull vD.2d, vN.2s, vM.s[i]`, `mls vD.2s, vN.2s, vM.s[i]`, ...).
 *
 * Capstone reports the scalar operand with vas=0 and vector_index=i.  The
 * helpers used to ignore that index and multiply lane-wise instead, so the
 * iBoot vectorised Adler-32 (0x3e200) reduced the A lane with 65521 instead
 * of the magic 0x80078071, producing a wrong NVRAM record header adler that
 * the kernel later rejected (`header adler ... != calculated_adler ...`).
 *
 * Covered: decode shape (vec_index carried), interpreter/JIT parity and the
 * 4-instruction modulo reduction the Adler code uses.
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
constexpr uint32_t kHlt = 0xd4400000u;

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

constexpr uint32_t kUmullS1 = 0x2fa7a0a2u; /* umull v2.2d, v5.2s, v7.s[1] */
constexpr uint32_t kMlsS0 = 0x2f874045u;   /* mls   v5.2s, v2.2s, v7.s[0] */
constexpr uint32_t kMulS0 = 0x0f878045u;   /* mul   v5.2s, v2.2s, v7.s[0] */
constexpr uint32_t kMlaS1 = 0x2fa70045u;   /* mla   v5.2s, v2.2s, v7.s[1] */
constexpr uint32_t kUmlalS1 = 0x2fa720a2u; /* umlal v2.2d, v5.2s, v7.s[1] */
constexpr uint32_t kUmull2S2 = 0x6f87a8a2u; /* umull2 v2.2d, v5.4s, v7.s[2] */

void test_decode()
{
    const Insn a = decode(0x1000, kUmullS1);
    CHECK(!a.unsupported);
    CHECK(a.opcode == Opcode::kVecMulWide);
    CHECK(a.vec_op == 1);
    CHECK(a.operand_count == 3);
    CHECK(a.operands[2].kind == OperandKind::kVec);
    CHECK(a.operands[2].vas == 0);
    CHECK(a.operands[2].vec_index == 1);

    const Insn b = decode(0x1000, kMlsS0);
    CHECK(!b.unsupported);
    CHECK(b.opcode == Opcode::kVecMul);
    CHECK(b.vec_op == 2);
    CHECK(b.operands[2].vec_index == 0);

    const Insn c = decode(0x1000, kUmull2S2);
    CHECK(!c.unsupported);
    CHECK(c.opcode == Opcode::kVecMulWide);
    CHECK(c.operands[2].vec_index == 2);
}

void test_single()
{
    struct Case {
        const char *name;
        uint32_t word;
        uint64_t v2lo, v2hi, v5lo, v5hi, v7lo, v7hi;
        int dst;
        uint64_t want_lo, want_hi;
    };
    const uint64_t magic = 0x0000000080078071ULL;
    const uint64_t p65521 = 0x000000000000fff1ULL;
    const Case cases[] = {
        {"umull v2.2d, v5.2s, v7.s[1]", kUmullS1, 0, 0,
         0x00002f0e000020e0ULL, 0, magic << 32 | p65521, 0, 2,
         0x00001070f69e82e0ULL, 0x0000178860fdc52eULL},
        {"mls v5.2s, v2.2s, v7.s[0]", kMlsS0, 0x0000000500000002ULL, 0,
         0x0003000000020000ULL, 0, magic << 32 | p65521, 0, 5,
         0xfffe004b0000001eULL, 0},
        {"mul v5.2s, v2.2s, v7.s[0]", kMulS0, 0x0000000500000002ULL, 0,
         0, 0, magic << 32 | p65521, 0, 5,
         0x0004ffb50001ffe2ULL, 0},
        {"mla v5.2s, v2.2s, v7.s[1]", kMlaS1, 0x0000000500000002ULL, 0,
         0x0000020000000100ULL, 0, magic << 32 | p65521, 0, 5,
         0x80258435000f01e2ULL, 0},
        {"umlal v2.2d, v5.2s, v7.s[1]", kUmlalS1, 0x0000000000001000ULL, 0x0000000000002000ULL,
         0x00002f0e000020e0ULL, 0, magic << 32 | p65521, 0, 2,
         0x00001070f69e92e0ULL, 0x0000178860fde52eULL},
    };
    for (const Case &c : cases) {
        for (int jit = 0; jit < 2; ++jit) {
            Machine m;
            m.w32(kCode, c.word);
            m.w32(kCode + 4, kHlt);
            m.regs.v[2].lo = c.v2lo;
            m.regs.v[2].hi = c.v2hi;
            m.regs.v[5].lo = c.v5lo;
            m.regs.v[5].hi = c.v5hi;
            m.regs.v[7].lo = c.v7lo;
            m.regs.v[7].hi = c.v7hi;
            std::string err;
            if (jit == 0) {
                P2Engine engine(&m.ops, &m.regs);
                engine.set_slice_mode(true);
                CHECK(engine.step_one(&err) == 0);
            } else {
                setenv("XLT_JIT_THRESHOLD", "1", 1);
                unsetenv("XLT_JIT_MMU");
                unsetenv("XLT_P2_FORCE");
                LibXlt lib(m.ops);
                CHECK(lib.init(&err));
                Stats stats{};
                CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
                unsetenv("XLT_JIT_THRESHOLD");
            }
            if (c.dst == 2) {
                CHECK(m.regs.v[2].lo == c.want_lo);
                CHECK(m.regs.v[2].hi == c.want_hi);
            } else {
                CHECK(m.regs.v[5].lo == c.want_lo);
                CHECK(m.regs.v[5].hi == c.want_hi);
            }
        }
    }

    /* umull2 v2.2d, v5.4s, v7.s[2]: source lanes 2,3 and element 2. */
    for (int jit = 0; jit < 2; ++jit) {
        Machine m;
        m.w32(kCode, kUmull2S2);
        m.w32(kCode + 4, kHlt);
        m.regs.v[2].lo = 0;
        m.regs.v[2].hi = 0;
        m.regs.v[5].lo = 0x0000000200000001ULL;
        m.regs.v[5].hi = 0x0000004000000030ULL;
        m.regs.v[7].lo = 0;
        m.regs.v[7].hi = 0;
        m.regs.v[7].hi = 0x0000000000000077ULL;
        std::string err;
        if (jit == 0) {
            P2Engine engine(&m.ops, &m.regs);
            engine.set_slice_mode(true);
            CHECK(engine.step_one(&err) == 0);
        } else {
            setenv("XLT_JIT_THRESHOLD", "1", 1);
            unsetenv("XLT_JIT_MMU");
            unsetenv("XLT_P2_FORCE");
            LibXlt lib(m.ops);
            CHECK(lib.init(&err));
            Stats stats{};
            CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
            unsetenv("XLT_JIT_THRESHOLD");
        }
        CHECK(m.regs.v[2].lo == 0x1650ULL);
        CHECK(m.regs.v[2].hi == 0x1dc0ULL);
    }
}

/* umull / ushr #47 / mov v2.s[1],v2.s[2] / mls: the Adler modulo-65521 step. */
void test_adler_modulo_step()
{
    const uint32_t prog[] = {kUmullS1, 0x6f510442u, 0x6e0c4442u, kMlsS0, kHlt};
    for (int jit = 0; jit < 2; ++jit) {
        Machine m;
        for (unsigned i = 0; i < 5; ++i)
            m.w32(kCode + 4 * i, prog[i]);
        m.regs.v[5].lo = 0x9abcdef012345678ULL;
        m.regs.v[5].hi = 0;
        m.regs.v[7].lo = 0x800780710000fff1ULL;
        m.regs.v[7].hi = 0;
        std::string err;
        if (jit == 0) {
            P2Engine engine(&m.ops, &m.regs);
            engine.set_slice_mode(true);
            for (int i = 0; i < 8 && m.regs.pc != kCode + 16; ++i)
                CHECK(engine.step_one(&err) == 0);
        } else {
            setenv("XLT_JIT_THRESHOLD", "1", 1);
            unsetenv("XLT_JIT_MMU");
            unsetenv("XLT_P2_FORCE");
            LibXlt lib(m.ops);
            CHECK(lib.init(&err));
            Stats stats{};
            CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
            unsetenv("XLT_JIT_THRESHOLD");
        }
        CHECK((m.regs.v[5].lo & 0xffffffffULL) == 0x6793ULL);
        CHECK((m.regs.v[5].lo >> 32) == 0xf07bULL);
        if (jit != 0)
            CHECK(m.regs.halted != 0);
    }
}

} // namespace

int main()
{
    test_decode();
    test_single();
    test_adler_modulo_step();
    if (g_failures == 0) {
        std::printf("p2_vec_by_elem_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_vec_by_elem_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
}
