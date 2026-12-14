// SPDX-License-Identifier: MIT
/*
 * p2_dup_scalar_test.cpp — DUP (element) with a scalar destination, all four
 * element sizes: mov {b,h,s,d}D, Vn.T[i] (encoding 0x5e000400 | imm5 << 16 |
 * Rn << 5 | Rd).
 *
 * Capstone reports these as a plain `mov` between registers.  1a05d4b fixed the
 * B/H forms to decode as kDup (zero-extending the lane), and the S/D forms used
 * to fall through an earlier rule that emitted kIns (a lane insert that kept
 * the stale high lanes of the destination).  QEMU trans_DUP_element_s ->
 * write_fp_dreg zero-extends the lane into the whole register for every size,
 * so all four must decode as kDup and clear everything above the lane.
 *
 * Covered: decode shape (kDup, vec_op=1, access_width, element index) and
 * execution on both the interpreter and the JIT (LibXlt) with the destination
 * pre-filled with 0xff.. so a stale lane would show up.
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

/* mov {b,h,s,d}D, Vn.T[i] encodings: 0x5e000400 | imm5<<16 | Rn<<5 | Rd. */
uint32_t dup_elem_scalar(uint32_t rd, uint32_t rn, unsigned bytes, unsigned index)
{
    unsigned size = 0;
    while ((1u << size) < bytes)
        ++size;
    const unsigned imm5 = (index << (size + 1)) | (1u << size);
    return 0x5e000400u | (imm5 << 16) | (rn << 5) | rd;
}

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

struct Case {
    const char *name;
    unsigned size;
    unsigned index;
    uint64_t src_lo;
    uint64_t src_hi;
    uint64_t expect;
};

/* Source vector v3: lane 0..3 (8-bit) = 0x88,0x77,0x66,0x55; 16-bit lanes =
 * 0x7788,0x5566; 32-bit lanes = 0x55667788,0x11223344; 64-bit lanes =
 * 0x1122334455667788, 0x0123456789abcdef.  Destination v1 is 0xff.. so any
 * lane the instruction fails to clear is visible. */
const uint64_t kSrcLo = 0x1122334455667788ULL;
const uint64_t kSrcHi = 0x0123456789abcdefULL;

const Case kCases[] = {
    {"mov b1, v3.b[0]", 1, 0, kSrcLo, kSrcHi, 0x88ULL},
    {"mov b1, v3.b[1]", 1, 1, kSrcLo, kSrcHi, 0x77ULL},
    {"mov h1, v3.h[1]", 2, 1, kSrcLo, kSrcHi, 0x5566ULL},
    {"mov s1, v3.s[1]", 4, 1, kSrcLo, kSrcHi, 0x11223344ULL},
    {"mov d1, v3.d[1]", 8, 1, kSrcLo, kSrcHi, 0x0123456789abcdefULL},
};

void test_decode()
{
    for (const Case &c : kCases) {
        const Insn in = decode(0x1000, dup_elem_scalar(1, 3, c.size, c.index));
        CHECK(!in.unsupported);
        CHECK(in.opcode == Opcode::kDup);
        CHECK(in.vec_op == 1);
        CHECK(in.access_width == c.size);
        CHECK(in.access_count == 1);
        CHECK(in.operand_count == 2);
        CHECK(in.operands[0].kind == OperandKind::kVec);
        CHECK(in.operands[0].vec == 1);
        CHECK(in.operands[1].kind == OperandKind::kVec);
        CHECK(in.operands[1].vec == 3);
        CHECK(in.operands[1].vec_index == static_cast<int>(c.index));
    }
}

void test_interpreter()
{
    for (const Case &c : kCases) {
        Machine m;
        m.w32(kCode, dup_elem_scalar(1, 3, c.size, c.index));
        m.regs.v[1].lo = ~0ULL;
        m.regs.v[1].hi = ~0ULL;
        m.regs.v[3].lo = c.src_lo;
        m.regs.v[3].hi = c.src_hi;
        P2Engine engine(&m.ops, &m.regs);
        engine.set_slice_mode(true);
        std::string err;
        CHECK(engine.step_one(&err) == 0);
        CHECK(m.regs.v[1].lo == c.expect);
        CHECK(m.regs.v[1].hi == 0);
    }
}

void test_jit_parity()
{
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");

    for (const Case &c : kCases) {
        Machine m;
        m.w32(kCode, dup_elem_scalar(1, 3, c.size, c.index));
        m.w32(kCode + 4, kHlt);
        m.regs.v[1].lo = ~0ULL;
        m.regs.v[1].hi = ~0ULL;
        m.regs.v[3].lo = c.src_lo;
        m.regs.v[3].hi = c.src_hi;
        LibXlt lib(m.ops);
        std::string err;
        CHECK(lib.init(&err));
        Stats stats{};
        CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
        CHECK(m.regs.v[1].lo == c.expect);
        CHECK(m.regs.v[1].hi == 0);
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
        std::printf("p2_dup_scalar_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_dup_scalar_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
}
