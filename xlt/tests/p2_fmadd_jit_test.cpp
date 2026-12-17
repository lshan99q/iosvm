// SPDX-License-Identifier: MIT
/*
 * p2_fmadd_jit_test.cpp — scalar FMADD/FMSUB through the JIT (LibXlt).
 *
 * M1.32cj: the lift called `xlt_fp_fma` for FMADD/FMSUB, but jit.cpp never
 * registered that symbol, so the first JIT-compiled fused multiply-add failed
 * at materialization with
 *   lookup <sym>: Failed to materialize symbols: { (main, { <sym> }) }
 * (the nested "Symbols not found: [ xlt_fp_fma ]" is dropped by LLVM's
 *  FailedToMaterialize wrapper).  p2_fmadd_test only exercised the P2
 * interpreter, so nothing caught it.
 *
 * Each case runs through LibXlt::run with the JIT forced on: the block must
 * materialize (rc == 0) and the fused result must match the interpreter's
 * (fused) arithmetic.  XLT_CACHE=off keeps the test hermetic.
 */
#include "libxlt.h"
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

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 0x100000ULL;
constexpr uint64_t kCode = kRamBase + 0x10000;

constexpr uint32_t kHlt = 0xd4400000u;

uint64_t read_mem(void *, uint64_t, unsigned) { return 0; }
void write_mem(void *, uint64_t, uint64_t, unsigned) {}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *msg, int) { std::fprintf(stderr, "fatal: %s\n", msg); }

uint32_t fbits(float f)
{
    uint32_t b;
    std::memcpy(&b, &f, 4);
    return b;
}

float from_f(uint64_t lo)
{
    uint32_t b = static_cast<uint32_t>(lo);
    float f;
    std::memcpy(&f, &b, 4);
    return f;
}

uint64_t dbits(double d)
{
    uint64_t b;
    std::memcpy(&b, &d, 8);
    return b;
}

double from_d(uint64_t lo)
{
    double d;
    std::memcpy(&d, &lo, 8);
    return d;
}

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

/* One fused case: encoding at kCode, then hlt. */
void run_jit_case(const char *name, uint32_t insn, uint64_t a, uint64_t b, uint64_t c, bool is_double,
                  uint64_t expected)
{
    Machine m;
    m.w32(kCode, insn);
    m.w32(kCode + 4, kHlt);
    m.regs.v[1].lo = a;
    m.regs.v[2].lo = b;
    m.regs.v[3].lo = c;
    LibXlt lib(m.ops);
    std::string err;
    CHECK(lib.init(&err));
    Stats stats{};
    const int rc = lib.run(&m.regs, 100, false, &stats, &err);
    if (rc != 0 || !err.empty())
        std::fprintf(stderr, "%s: rc=%d err=[%s]\n", name, rc, err.c_str());
    CHECK(rc == 0);
    CHECK(err.empty());
    CHECK(m.regs.halted != 0);
    CHECK(stats.blocks_executed > 0);
    CHECK(is_double ? from_d(m.regs.v[0].lo) == from_d(expected)
                    : from_f(m.regs.v[0].lo) == from_f(expected));
    CHECK(m.regs.v[0].hi == 0);
}

void test_jit_fmadd_fmsub()
{
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    setenv("XLT_CACHE", "off", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");

    run_jit_case("fmadd s", 0x1f020c20u, fbits(1.5f), fbits(2.0f), fbits(0.25f), false,
                 fbits(3.25f));
    run_jit_case("fmsub s", 0x1f028c20u, fbits(1.5f), fbits(2.0f), fbits(0.25f), false,
                 fbits(2.75f));
    run_jit_case("fmadd d", 0x1f420c20u, dbits(1.5), dbits(2.0), dbits(0.25), true, dbits(3.25));
    run_jit_case("fmsub d", 0x1f428c20u, dbits(1.5), dbits(2.0), dbits(0.25), true, dbits(2.75));

    /* Fused rounding: fma(1+2^-52, 1, -1) = 2^-52.  A non-fused mul+add gives 0. */
    run_jit_case("fmadd d fused", 0x1f420c20u, 0x3ff0000000000001ull, dbits(1.0), dbits(-1.0),
                 true, 0x3cb0000000000000ull);

    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_CACHE");
}

/* The interpreter path must keep producing the same results (no JIT). */
void test_interpreter_parity()
{
    setenv("XLT_CACHE", "off", 1);
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_JIT_MMU");

    Machine m;
    m.w32(kCode, 0x1f020c20u);
    m.w32(kCode + 4, kHlt);
    m.regs.v[1].lo = fbits(1.5f);
    m.regs.v[2].lo = fbits(2.0f);
    m.regs.v[3].lo = fbits(0.25f);
    LibXlt lib(m.ops);
    std::string err;
    CHECK(lib.init(&err));
    Stats stats{};
    CHECK(lib.run(&m.regs, 100, false, &stats, &err) == 0);
    CHECK(from_f(m.regs.v[0].lo) == 3.25f);
    unsetenv("XLT_CACHE");
}

} // namespace

int main()
{
    test_jit_fmadd_fmsub();
    test_interpreter_parity();
    if (g_failures == 0) {
        std::printf("p2_fmadd_jit_test: PASS (%d checks)\n", g_checks);
        return 0;
    }
    std::printf("p2_fmadd_jit_test: FAIL (%d of %d checks)\n", g_failures, g_checks);
    return 1;
}
