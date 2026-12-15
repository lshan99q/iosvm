// SPDX-License-Identifier: MIT
/*
 * p2_vec_logic64_test.cpp — M1.29: 64-bit (VAS 8B) Advanced SIMD logic ops must
 * zero the upper 64 bits of the destination.
 *
 * The RSA KAT chain at 0x8c6afe0 runs `eor v6.8b, v6.8b, v1.8b` (0x2e211cc6) on
 * a 128-bit value whose low half is the GHASH-style accumulator.  The decoder
 * labelled the operands by capstone's register width (always 16 for V/Q), so
 * access_width stayed 16 and the .8b form copied the stale high half through
 * instead of zeroing it.  QEMU's gen_gvec_fn3 passes is_q ? 16 : 8 to the
 * gvec helper, whose oprsz<maxsz path zeroes the tail; the 8B logic/BSL family
 * must therefore clear bits 127:64.
 *
 * Covered:
 *   1. decode: AND/ORR/EOR/BIC/ORN and BSL/BIT/BIF, 8B form -> access_width 8,
 *      16B form -> 16; the t58 word 0x2e211cc6 decodes as kVecEor/8.
 *   2. interpreter (P2Engine::step_one): value and zeroed high half, with the
 *      destination pre-filled with non-zero high bits.
 *   3. JIT (LibXlt, forced tier-up): same results through the code generator.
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

/* op name, 8B word, 16B word, base Opcode (logic family) */
struct LogicCase {
    const char *name;
    uint32_t word64;
    uint32_t word128;
    Opcode op;
    unsigned opv; /* 0 and, 1 orr, 2 eor, 3 bic, 4 orn */
};

/* Encodings: op v0.{8b,16b}, v1.{8b,16b}, v2.{8b,16b}. */
const LogicCase kLogic[] = {
    {"and", 0x0e221c20u, 0x4e221c20u, Opcode::kVecAnd, 0},
    {"orr", 0x0ea21c20u, 0x4ea21c20u, Opcode::kVecOrr, 1},
    {"eor", 0x2e211cc6u, 0x6e241c63u, Opcode::kVecEor, 2},
    {"bic", 0x0e621c20u, 0x4e621c20u, Opcode::kVecBic, 3},
    {"orn", 0x0ee21c20u, 0x4ee21c20u, Opcode::kVecOrn, 4},
};

/* BSL/BIT/BIF: op v0.{8b,16b}, v1.{8b,16b}, v2.{8b,16b}. */
struct BslCase {
    const char *name;
    uint32_t word64;
    uint32_t word128;
    unsigned opv; /* 0 bsl, 1 bit, 2 bif */
};
const BslCase kBsl[] = {
    {"bsl", 0x2e621c20u, 0x6e621c20u, 0},
    {"bit", 0x2ea21c20u, 0x6ea21c20u, 1},
    {"bif", 0x2ee21c20u, 0x6ee21c20u, 2},
};

/* 64-bit inputs chosen so every output half differs from every input half. */
constexpr uint64_t kALo = 0x1122334455667788ULL;
constexpr uint64_t kAHi = 0x99aabbccddeeff00ULL;
constexpr uint64_t kBLo = 0x0f1e2d3c4b5a6978ULL;
constexpr uint64_t kBHi = 0xf0e1d2c3b4a59687ULL;
constexpr uint64_t kOldHi = 0xdeadbeefcafef00dULL;

uint64_t logic64(unsigned opv, uint64_t a, uint64_t b)
{
    switch (opv) {
    case 0: return a & b;
    case 1: return a | b;
    case 2: return a ^ b;
    case 3: return a & ~b;
    default: return a | ~b;
    }
}

uint64_t bsl64(unsigned opv, uint64_t old, uint64_t n, uint64_t m)
{
    if (opv == 0)
        return (n & old) | (m & ~old);
    if (opv == 1)
        return (n & m) | (old & ~m);
    return (n & ~m) | (old & m);
}

/* For the eor case the instruction is `eor v6.8b, v6.8b, v1.8b`: destination and
 * first source are the same register.  All other cases use `op v0, v1, v2`. */
void test_decode()
{
    for (const LogicCase &c : kLogic) {
        const Insn lo = decode(kCode, c.word64);
        CHECK(!lo.unsupported);
        CHECK(lo.opcode == c.op);
        CHECK(lo.access_width == 8);
        const Insn hi = decode(kCode, c.word128);
        CHECK(!hi.unsupported);
        CHECK(hi.opcode == c.op);
        CHECK(hi.access_width == 16);
    }
    for (const BslCase &c : kBsl) {
        const Insn lo = decode(kCode, c.word64);
        CHECK(!lo.unsupported);
        CHECK((lo.opcode == Opcode::kVecBsl || lo.opcode == Opcode::kVecBit ||
               lo.opcode == Opcode::kVecBif));
        CHECK(lo.access_width == 8);
        const Insn hi = decode(kCode, c.word128);
        CHECK(!hi.unsupported);
        CHECK(hi.access_width == 16);
    }
    /* The t58 word: eor v6.8b, v6.8b, v1.8b. */
    const Insn w = decode(kCode, 0x2e211cc6u);
    CHECK(!w.unsupported);
    CHECK(w.opcode == Opcode::kVecEor);
    CHECK(w.access_width == 8);
    CHECK(w.operands[0].vec == 6 && w.operands[1].vec == 6 && w.operands[2].vec == 1);
}

void test_interpreter()
{
    for (const LogicCase &c : kLogic) {
        Machine m;
        m.w32(kCode, c.word64);
        if (c.word64 == 0x2e211cc6u) {
            m.regs.v[6].lo = kALo;
            m.regs.v[6].hi = kAHi;
            m.regs.v[1].lo = kBLo;
            m.regs.v[1].hi = kBHi;
            P2Engine engine(&m.ops, &m.regs);
            engine.set_slice_mode(true);
            std::string err;
            CHECK(engine.step_one(&err) == 0);
            CHECK(m.regs.v[6].lo == (kALo ^ kBLo));
            CHECK(m.regs.v[6].hi == 0);
            CHECK(m.regs.v[1].lo == kBLo && m.regs.v[1].hi == kBHi); /* source untouched */
        } else {
            m.regs.v[1].lo = kALo;
            m.regs.v[1].hi = kAHi;
            m.regs.v[2].lo = kBLo;
            m.regs.v[2].hi = kBHi;
            m.regs.v[0].hi = kOldHi;
            P2Engine engine(&m.ops, &m.regs);
            engine.set_slice_mode(true);
            std::string err;
            CHECK(engine.step_one(&err) == 0);
            CHECK(m.regs.v[0].lo == logic64(c.opv, kALo, kBLo));
            CHECK(m.regs.v[0].hi == 0);
        }
        /* 16B form keeps the full 128-bit result. */
        Machine n;
        n.w32(kCode, c.word128);
        if (c.word128 == 0x6e241c63u) {
            n.regs.v[3].lo = kALo;
            n.regs.v[3].hi = kAHi;
            n.regs.v[4].lo = kBLo;
            n.regs.v[4].hi = kBHi;
            P2Engine engine(&n.ops, &n.regs);
            engine.set_slice_mode(true);
            std::string err;
            CHECK(engine.step_one(&err) == 0);
            CHECK(n.regs.v[3].lo == (kALo ^ kBLo));
            CHECK(n.regs.v[3].hi == (kAHi ^ kBHi));
        } else {
            n.regs.v[1].lo = kALo;
            n.regs.v[1].hi = kAHi;
            n.regs.v[2].lo = kBLo;
            n.regs.v[2].hi = kBHi;
            P2Engine engine(&n.ops, &n.regs);
            engine.set_slice_mode(true);
            std::string err;
            CHECK(engine.step_one(&err) == 0);
            CHECK(n.regs.v[0].lo == logic64(c.opv, kALo, kBLo));
            CHECK(n.regs.v[0].hi == logic64(c.opv, kAHi, kBHi));
        }
    }
    for (const BslCase &c : kBsl) {
        Machine m;
        m.w32(kCode, c.word64);
        m.regs.v[0].lo = kALo;
        m.regs.v[0].hi = kOldHi;
        m.regs.v[1].lo = kBLo;
        m.regs.v[1].hi = kBHi;
        m.regs.v[2].lo = kAHi;
        m.regs.v[2].hi = kALo;
        P2Engine engine(&m.ops, &m.regs);
        engine.set_slice_mode(true);
        std::string err;
        CHECK(engine.step_one(&err) == 0);
        CHECK(m.regs.v[0].lo == bsl64(c.opv, kALo, kBLo, kAHi));
        CHECK(m.regs.v[0].hi == 0);

        Machine n;
        n.w32(kCode, c.word128);
        n.regs.v[0].lo = kALo;
        n.regs.v[0].hi = kOldHi;
        n.regs.v[1].lo = kBLo;
        n.regs.v[1].hi = kBHi;
        n.regs.v[2].lo = kAHi;
        n.regs.v[2].hi = kALo;
        P2Engine engine128(&n.ops, &n.regs);
        engine128.set_slice_mode(true);
        CHECK(engine128.step_one(&err) == 0);
        CHECK(n.regs.v[0].lo == bsl64(c.opv, kALo, kBLo, kAHi));
        CHECK(n.regs.v[0].hi == bsl64(c.opv, kOldHi, kBHi, kALo));
    }
}

void test_jit_parity()
{
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");

    for (const LogicCase &c : kLogic) {
        for (unsigned wide = 0; wide < 2; ++wide) {
            const uint32_t word = wide ? c.word128 : c.word64;
            Machine m;
            m.w32(kCode, word);
            m.w32(kCode + 4, kHlt);
            if (word == 0x2e211cc6u) {
                m.regs.v[6].lo = kALo;
                m.regs.v[6].hi = kAHi;
                m.regs.v[1].lo = kBLo;
                m.regs.v[1].hi = kBHi;
            } else if (word == 0x6e241c63u) {
                m.regs.v[3].lo = kALo;
                m.regs.v[3].hi = kAHi;
                m.regs.v[4].lo = kBLo;
                m.regs.v[4].hi = kBHi;
            } else {
                m.regs.v[1].lo = kALo;
                m.regs.v[1].hi = kAHi;
                m.regs.v[2].lo = kBLo;
                m.regs.v[2].hi = kBHi;
                m.regs.v[0].hi = kOldHi;
            }
            LibXlt lib(m.ops);
            std::string err;
            CHECK(lib.init(&err));
            Stats stats{};
            CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
            CHECK(m.regs.halted != 0);
            if (word == 0x2e211cc6u) {
                CHECK(m.regs.v[6].lo == (kALo ^ kBLo));
                CHECK(m.regs.v[6].hi == 0);
            } else if (word == 0x6e241c63u) {
                CHECK(m.regs.v[3].lo == (kALo ^ kBLo));
                CHECK(m.regs.v[3].hi == (kAHi ^ kBHi));
            } else if (!wide) {
                CHECK(m.regs.v[0].lo == logic64(c.opv, kALo, kBLo));
                CHECK(m.regs.v[0].hi == 0);
            } else {
                CHECK(m.regs.v[0].lo == logic64(c.opv, kALo, kBLo));
                CHECK(m.regs.v[0].hi == logic64(c.opv, kAHi, kBHi));
            }
        }
    }
    for (const BslCase &c : kBsl) {
        for (unsigned wide = 0; wide < 2; ++wide) {
            Machine m;
            m.w32(kCode, wide ? c.word128 : c.word64);
            m.w32(kCode + 4, kHlt);
            m.regs.v[0].lo = kALo;
            m.regs.v[0].hi = kOldHi;
            m.regs.v[1].lo = kBLo;
            m.regs.v[1].hi = kBHi;
            m.regs.v[2].lo = kAHi;
            m.regs.v[2].hi = kALo;
            LibXlt lib(m.ops);
            std::string err;
            CHECK(lib.init(&err));
            Stats stats{};
            CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
            CHECK(m.regs.halted != 0);
            CHECK(m.regs.v[0].lo == bsl64(c.opv, kALo, kBLo, kAHi));
            CHECK(m.regs.v[0].hi == (wide ? bsl64(c.opv, kOldHi, kBHi, kALo) : 0));
        }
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
        std::printf("p2_vec_logic64_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_vec_logic64_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
}
