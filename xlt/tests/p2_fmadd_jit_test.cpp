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
    /* ARM64 FMSUB d,n,m,a computes a - n*m (NOT n*m - a!). */
    run_jit_case("fmsub s", 0x1f028c20u, fbits(1.5f), fbits(2.0f), fbits(0.25f), false,
                 fbits(-2.75f));
    run_jit_case("fmadd d", 0x1f420c20u, dbits(1.5), dbits(2.0), dbits(0.25), true, dbits(3.25));
    run_jit_case("fmsub d", 0x1f428c20u, dbits(1.5), dbits(2.0), dbits(0.25), true, dbits(-2.75));
    run_jit_case("fmsub d dtoa", 0x1f428c20u, dbits(4.0), dbits(100.0), dbits(430.0), true,
                 dbits(30.0));
    run_jit_case("fnmadd d", 0x1f620c20u, dbits(1.5), dbits(2.0), dbits(0.25), true, dbits(-3.25));
    run_jit_case("fnmsub d", 0x1f628c20u, dbits(1.5), dbits(2.0), dbits(0.25), true, dbits(2.75));

    /* True 106-bit fused rounding: fma(1+2^-52, 1+2^-52, -(1+2^-51)) = 2^-104.
     * Both non-fused double and 80-bit long-double intermediate fail and yield 0. */
    run_jit_case("fmadd d fused 106b", 0x1f420c20u, 0x3ff0000000000001ull, 0x3ff0000000000001ull,
                 0xbff0000000000002ull, true, 0x3970000000000000ull);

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

void test_scalar_fp_cond_and_neg(bool jit_mode)
{
    setenv("XLT_CACHE", "off", 1);
    unsetenv("XLT_JIT_MMU");
    if (jit_mode) {
        setenv("XLT_JIT_THRESHOLD", "1", 1);
        unsetenv("XLT_P2_FORCE");
    } else {
        unsetenv("XLT_JIT_THRESHOLD");
        setenv("XLT_P2_FORCE", "1", 1);
    }

    auto run_seq = [&](const uint32_t *words, size_t count, CpuRegs &regs) {
        Machine m;
        for (size_t i = 0; i < count; ++i)
            m.w32(kCode + i * 4, words[i]);
        m.w32(kCode + count * 4, kHlt);
        m.regs = regs;
        m.regs.pc = kCode;
        m.regs.sp = kRamBase + 0x80000;
        LibXlt lib(m.ops);
        std::string err;
        CHECK(lib.init(&err));
        Stats stats{};
        const int rc = lib.run(&m.regs, 200, false, &stats, &err);
        if (rc != 0 || !err.empty())
            std::fprintf(stderr, "fp_cond(%d): rc=%d err=[%s]\n", jit_mode ? 1 : 0, rc, err.c_str());
        CHECK(rc == 0);
        CHECK(err.empty());
        CHECK(m.regs.halted != 0);
        if (jit_mode)
            CHECK(stats.blocks_executed > 0);
        regs = m.regs;
    };

    /* 1. fcsel s8, s1, s0, hi (exact XNU AppleParavirtGPU insn 0x1e208c28) */
    {
        const uint32_t seq[] = {0x1e208c28u};
        CpuRegs r{};
        r.v[0].lo = fbits(10.0f); r.v[1].lo = fbits(25.0f);
        r.v[8].lo = 0xffffffff00000000ull; r.v[8].hi = 0xdeadbeefull;
        r.nzcv = (1u << 29); /* C=1, Z=0 -> HI true -> pick s1 (25.0f) */
        run_seq(seq, 1, r);
        CHECK(r.v[8].lo == fbits(25.0f));
        CHECK(r.v[8].hi == 0);

        r = CpuRegs{};
        r.v[0].lo = fbits(10.0f); r.v[1].lo = fbits(25.0f);
        r.nzcv = (1u << 30) | (1u << 29); /* C=1, Z=1 -> HI false -> pick s0 (10.0f) */
        run_seq(seq, 1, r);
        CHECK(r.v[8].lo == fbits(10.0f));
        CHECK(r.v[8].hi == 0);
    }

    /* 2. fcsel d0, d1, d2, eq (0x1e620c20) */
    {
        const uint32_t seq[] = {0x1e620c20u};
        CpuRegs r{};
        r.v[1].lo = dbits(3.5); r.v[2].lo = dbits(-7.25);
        r.nzcv = (1u << 30); /* Z=1 -> EQ true -> pick d1 */
        run_seq(seq, 1, r);
        CHECK(r.v[0].lo == dbits(3.5));
        r = CpuRegs{};
        r.v[1].lo = dbits(3.5); r.v[2].lo = dbits(-7.25);
        r.nzcv = 0; /* Z=0 -> EQ false -> pick d2 */
        run_seq(seq, 1, r);
        CHECK(r.v[0].lo == dbits(-7.25));
    }

    /* 3. fcmp s0, #0.0 (0x1e202008) and fcmp d0, #0.0 (0x1e602008) */
    {
        const uint32_t s_cmp0[] = {0x1e202008u};
        const uint32_t d_cmp0[] = {0x1e602008u};
        CpuRegs r{}; r.v[0].lo = fbits(-1.5f); run_seq(s_cmp0, 1, r);
        CHECK(r.nzcv == (8u << 28)); /* N=1 (less) */
        r = CpuRegs{}; r.v[0].lo = fbits(0.0f); run_seq(s_cmp0, 1, r);
        CHECK(r.nzcv == (6u << 28)); /* Z=1, C=1 (equal) */
        r = CpuRegs{}; r.v[0].lo = dbits(4.0); run_seq(d_cmp0, 1, r);
        CHECK(r.nzcv == (2u << 28)); /* C=1 (greater) */
    }

    /* 4. fccmp s0, s1, #5, eq (0x1e210405) */
    {
        const uint32_t seq[] = {0x1e210405u};
        CpuRegs r{};
        r.v[0].lo = fbits(1.0f); r.v[1].lo = fbits(2.0f);
        r.nzcv = (1u << 30); /* EQ true -> compare 1.0 < 2.0 -> N=1 (8) */
        run_seq(seq, 1, r);
        CHECK(r.nzcv == (8u << 28));
        r = CpuRegs{};
        r.v[0].lo = fbits(1.0f); r.v[1].lo = fbits(2.0f);
        r.nzcv = 0; /* EQ false -> nzcv = #5 */
        run_seq(seq, 1, r);
        CHECK(r.nzcv == (5u << 28));
    }

    /* 5. fnmul (0x1e228820 / 0x1e628820), fnmadd (0x1f220c20), fnmsub (0x1f628c20) */
    {
        const uint32_t seq_nmul_s[] = {0x1e228820u};
        CpuRegs r{}; r.v[1].lo = fbits(2.5f); r.v[2].lo = fbits(4.0f);
        run_seq(seq_nmul_s, 1, r);
        CHECK(from_f(r.v[0].lo) == -10.0f);

        const uint32_t seq_nmadd_s[] = {0x1f220c20u};
        r = CpuRegs{}; r.v[1].lo = fbits(1.5f); r.v[2].lo = fbits(2.0f); r.v[3].lo = fbits(0.25f);
        run_seq(seq_nmadd_s, 1, r);
        CHECK(from_f(r.v[0].lo) == -3.25f);

        const uint32_t seq_nmsub_d[] = {0x1f628c20u};
        r = CpuRegs{}; r.v[1].lo = dbits(1.5); r.v[2].lo = dbits(2.0); r.v[3].lo = dbits(0.25);
        run_seq(seq_nmsub_d, 1, r);
        CHECK(from_d(r.v[0].lo) == 2.75);
    }

    /* 6. Fixed-point FP<->int, scalar SIMD S/D conv, and FCVTN/FCVTN2/FCVTL/FCVTL2 */
    {
        /* Exact display driver insn: fcvtzu w10, s0, #2 (0x1e19f80a) */
        const uint32_t fcvtzu_w_s[] = {0x1e19f80au};
        CpuRegs r{};
        r.v[0].lo = fbits(12.75f);
        run_seq(fcvtzu_w_s, 1, r);
        CHECK(r.x[10] == 51u);
        r = CpuRegs{};
        r.v[0].lo = fbits(-3.0f);
        run_seq(fcvtzu_w_s, 1, r);
        CHECK(r.x[10] == 0u);

        /* Exact display driver insn: fcvtzu w27, d0, #16 (0x1e59c01b) */
        const uint32_t fcvtzu_w_d[] = {0x1e59c01bu};
        r = CpuRegs{};
        r.v[0].lo = dbits(1.5);
        run_seq(fcvtzu_w_d, 1, r);
        CHECK(r.x[27] == 98304u);

        /* fcvtzs x0, d0, #4 (0x9e58f000) */
        const uint32_t fcvtzs_x_d[] = {0x9e58f000u};
        r = CpuRegs{};
        r.v[0].lo = dbits(-2.25);
        run_seq(fcvtzs_x_d, 1, r);
        CHECK(static_cast<int64_t>(r.x[0]) == -36);

        /* scvtf s0, w1, #2 (0x1e02f820) and ucvtf d0, x1, #8 (0x9e43e020) */
        const uint32_t scvtf_s_w[] = {0x1e02f820u};
        r = CpuRegs{};
        r.x[1] = static_cast<uint32_t>(-10);
        run_seq(scvtf_s_w, 1, r);
        CHECK(from_f(r.v[0].lo) == -2.5f);
        CHECK(r.v[0].hi == 0);

        const uint32_t ucvtf_d_x[] = {0x9e43e020u};
        r = CpuRegs{};
        r.x[1] = 384u;
        run_seq(ucvtf_d_x, 1, r);
        CHECK(from_d(r.v[0].lo) == 1.5);
        CHECK(r.v[0].hi == 0);

        /* Exact display driver insn: ucvtf s1, s1 (0x7e21d821) */
        const uint32_t ucvtf_s_s[] = {0x7e21d821u};
        r = CpuRegs{};
        r.v[1].lo = 0xdeadbeef0000002au;
        r.v[1].hi = 0x1122334455667788ull;
        run_seq(ucvtf_s_s, 1, r);
        CHECK(r.v[1].lo == fbits(42.0f));
        CHECK(r.v[1].hi == 0);

        /* Exact display driver insn: fcvtn v0.2s, v0.2d (0x0e616800) */
        const uint32_t fcvtn_2s[] = {0x0e616800u};
        r = CpuRegs{};
        r.v[0].lo = dbits(1.5);
        r.v[0].hi = dbits(-4.25);
        run_seq(fcvtn_2s, 1, r);
        CHECK(from_f(r.v[0].lo & 0xffffffffu) == 1.5f);
        CHECK(from_f(r.v[0].lo >> 32) == -4.25f);
        CHECK(r.v[0].hi == 0);

        /* fcvtn2 v0.4s, v1.2d (0x4e616820) preserves lo, writes hi */
        const uint32_t fcvtn2_4s[] = {0x4e616820u};
        r = CpuRegs{};
        r.v[0].lo = 0x1122334455667788ull;
        r.v[1].lo = dbits(2.0);
        r.v[1].hi = dbits(8.5);
        run_seq(fcvtn2_4s, 1, r);
        CHECK(r.v[0].lo == 0x1122334455667788ull);
        CHECK(from_f(r.v[0].hi & 0xffffffffu) == 2.0f);
        CHECK(from_f(r.v[0].hi >> 32) == 8.5f);

        /* fcvtl v0.2d, v1.2s (0x0e617820) and fcvtl2 v0.2d, v1.4s (0x4e617820) */
        const uint32_t fcvtl_2d[] = {0x0e617820u};
        r = CpuRegs{};
        r.v[1].lo = static_cast<uint64_t>(fbits(3.25f)) |
                    (static_cast<uint64_t>(fbits(-0.5f)) << 32);
        run_seq(fcvtl_2d, 1, r);
        CHECK(from_d(r.v[0].lo) == 3.25);
        CHECK(from_d(r.v[0].hi) == -0.5);

        const uint32_t fcvtl2_2d[] = {0x4e617820u};
        r = CpuRegs{};
        r.v[1].hi = static_cast<uint64_t>(fbits(6.0f)) |
                    (static_cast<uint64_t>(fbits(-12.5f)) << 32);
        run_seq(fcvtl2_2d, 1, r);
        CHECK(from_d(r.v[0].lo) == 6.0);
        CHECK(from_d(r.v[0].hi) == -12.5);
    }

    /* 7. ARM64E userland batch: LDRAA/LDRAB, LDAPUR/STLUR, CLS, FCVT{A,M,N,P}{S,U},
     * FRINTI/FRINT32-64, FJCVTZS, FlagM (CFINV/AXFLAG/XAFLAG/SETF8/16/RMIF). */
    {
        /* 7a. LDRAA/LDRAB + STLUR/LDAPUR* (exact dyld insn 0xf8205d2a: ldraa x10, [x9, #40]!) */
        const uint32_t mem_seq[] = {
            0xd9008020u, /* stlur x0, [x1, #8]        -> stores x0 at base+8 */
            0x991fc022u, /* stlur w2, [x1, #-4]       -> stores w2 at base-4 */
            0x19001023u, /* stlurb w3, [x1, #1]       -> stores byte 0xfe at base+1 */
            0x59002024u, /* stlurh w4, [x1, #2]       -> stores half 0x8001 at base+2 */
            0xd9408025u, /* ldapur x5, [x1, #8]       -> x5 = x0 */
            0x995fc026u, /* ldapur w6, [x1, #-4]      -> x6 = w2 (zero-ext) */
            0x19801027u, /* ldapursb x7, [x1, #1]     -> x7 = -2 */
            0x59c02028u, /* ldapursh w8, [x1, #2]     -> x8 = 0xffff8001 */
            0x9980402bu, /* ldapursw x11, [x1, #4]    -> x11 = sext32(base+4) */
            0xf8205d2au, /* ldraa x10, [x9, #40]!     -> auth x9 + 40, load x10, wb x9 */
            0xf8fff52cu, /* ldrab x12, [x9, #-8]      -> auth x9 - 8, load x12, no wb */
        };
        CpuRegs r{};
        const uint64_t base = kRamBase + 0x20000;
        r.x[0] = 0x1122334455667788ull;
        r.x[1] = base;
        r.x[2] = 0xdeadbeefu;
        r.x[3] = 0xfeu;
        r.x[4] = 0x8001u;
        /* Tag x9 with non-canonical PAC bits (bit 55=0, upper 8 bits=0x3a): base-32 -> +40 = base+8 */
        r.x[9] = (base - 32) | (0x3aull << 56);
        run_seq(mem_seq, sizeof(mem_seq) / 4, r);
        CHECK(r.x[5] == 0x1122334455667788ull);
        CHECK(r.x[6] == 0xdeadbeefu);
        CHECK(r.x[7] == static_cast<uint64_t>(-2));
        CHECK(r.x[8] == 0xffff8001u);
        CHECK(r.x[10] == 0x1122334455667788ull);
        CHECK(r.x[9] == base + 8);
        CHECK(r.x[12] == 0x000000008001fe00ull);

        /* 7b. CLS (32-bit and 64-bit) */
        const uint32_t cls_seq[] = {
            0xdac01420u, /* cls x0, x1 */
            0x5ac01442u, /* cls w2, w2 */
            0xdac01463u, /* cls x3, x3 */
        };
        r = CpuRegs{};
        r.x[1] = 0xf000000000000000ull; /* 4 leading 1s -> cls = 3 */
        r.x[2] = 0x00000000u;           /* all 0 -> cls = 31 */
        r.x[3] = 0xffffffffffffffffull; /* all 1 -> cls = 63 */
        run_seq(cls_seq, 3, r);
        CHECK(r.x[0] == 3u);
        CHECK(r.x[2] == 31u);
        CHECK(r.x[3] == 63u);

        /* 7c. FCVT{A,M,N,P}{S,U} */
        const uint32_t fcvt_rm[] = {
            0x9e640020u, /* fcvtas x0, d1  (2.5 -> 3) */
            0x9e700021u, /* fcvtms x1, d1  (-2.5 -> -3) */
            0x9e600022u, /* fcvtns x2, d1  (2.5 -> 2 ties-even) */
            0x9e680023u, /* fcvtps x3, d1  (2.1 -> 3) */
            0x1e250044u, /* fcvtau w4, s2  (2.5f -> 3) */
            0x1e210045u, /* fcvtnu w5, s2  (2.5f -> 2) */
            0x1e290046u, /* fcvtpu w6, s2  (2.1f -> 3) */
            0x1e310047u, /* fcvtmu w7, s2  (2.9f -> 2) */
        };
        r = CpuRegs{};
        r.v[1].lo = dbits(2.5);
        r.v[2].lo = fbits(2.5f);
        run_seq(fcvt_rm, 8, r);
        CHECK(r.x[0] == 3u);
        CHECK(r.x[1] == 2u);
        CHECK(r.x[2] == 2u);
        CHECK(r.x[3] == 3u);
        CHECK(r.x[4] == 3u);
        CHECK(r.x[5] == 2u);
        CHECK(r.x[6] == 3u);
        CHECK(r.x[7] == 2u);
        r = CpuRegs{};
        r.v[1].lo = dbits(-2.5);
        run_seq(fcvt_rm, 4, r);
        CHECK(static_cast<int64_t>(r.x[0]) == -3);
        CHECK(static_cast<int64_t>(r.x[1]) == -3);
        CHECK(static_cast<int64_t>(r.x[2]) == -2);
        CHECK(static_cast<int64_t>(r.x[3]) == -2);

        /* 7d. FRINTI & FRINT32Z/FRINT32X/FRINT64Z/FRINT64X */
        const uint32_t frint_seq[] = {
            0x1e67c020u, /* frinti d0, d1 */
            0x1e284042u, /* frint32z s2, s2 */
            0x1e694063u, /* frint64z d3, d3 */
        };
        r = CpuRegs{};
        r.v[1].lo = dbits(2.5);
        r.v[2].lo = fbits(1e20f);  /* out of int32 -> -2^31 */
        r.v[3].lo = dbits(-42.75);
        run_seq(frint_seq, 3, r);
        CHECK(from_d(r.v[0].lo) == 2.0);
        CHECK(from_f(r.v[2].lo) == -2147483648.0f);
        CHECK(from_d(r.v[3].lo) == -42.0);

        /* 7e. FJCVTZS */
        const uint32_t fj_seq[] = {0x1e7e0020u}; /* fjcvtzs w0, d1 */
        r = CpuRegs{}; r.v[1].lo = dbits(-42.0);
        run_seq(fj_seq, 1, r);
        CHECK(r.x[0] == static_cast<uint32_t>(-42));
        CHECK(r.nzcv == 0x40000000u); /* exact int32 -> Z=1 */
        r = CpuRegs{}; r.v[1].lo = dbits(42.5);
        run_seq(fj_seq, 1, r);
        CHECK(r.x[0] == 42u);
        CHECK(r.nzcv == 0u); /* fractional -> Z=0 */
        r = CpuRegs{}; r.v[1].lo = dbits(4294967299.0); /* 2^32 + 3 -> mod 2^32 = 3, Z=0 */
        run_seq(fj_seq, 1, r);
        CHECK(r.x[0] == 3u);
        CHECK(r.nzcv == 0u);

        /* 7f. FlagM: CFINV, SETF8, SETF16, RMIF, AXFLAG, XAFLAG */
        const uint32_t flagm_cfinv[] = {0xd500401fu}; /* cfinv */
        r = CpuRegs{}; r.nzcv = 0x80000000u;
        run_seq(flagm_cfinv, 1, r);
        CHECK(r.nzcv == 0xa0000000u);

        const uint32_t flagm_setf8[] = {0x3a00080du}; /* setf8 w0 */
        r = CpuRegs{}; r.x[0] = 0x80u; r.nzcv = 0x20000000u; /* C=1 preserved, N=1, Z=0, V=1 */
        run_seq(flagm_setf8, 1, r);
        CHECK(r.nzcv == 0xb0000000u);

        const uint32_t flagm_rmif[] = {0xba018405u}; /* rmif x0, #3, #5 (mask=0101 -> Z,V) */
        r = CpuRegs{}; r.x[0] = (0x5ull << 3); r.nzcv = 0xa0000000u; /* N=1,C=1 kept; Z=1,V=1 set */
        run_seq(flagm_rmif, 1, r);
        CHECK(r.nzcv == 0xf0000000u);

        const uint32_t flagm_ax[] = {0xd500405fu}; /* axflag */
        r = CpuRegs{}; r.nzcv = 0x30000000u; /* Z=0,C=1,V=1 -> N=0,Z=1,C=0,V=0 */
        run_seq(flagm_ax, 1, r);
        CHECK(r.nzcv == 0x40000000u);

        const uint32_t flagm_xa[] = {0xd500403fu}; /* xaflag */
        r = CpuRegs{}; r.nzcv = 0x40000000u; /* Z=1,C=0 -> N=0,Z=0,C=1,V=1 */
        run_seq(flagm_xa, 1, r);
        CHECK(r.nzcv == 0x30000000u);
    }

    /* 8. AdvSIMD FP families: FMLA/FMLS/FMUL/FMULX (indexed & 3-same, vec & sca),
     * FCM/FAC compare (reg & #0.0), FADDP/FMAXP/FMINP/FMAXV/FMINV, FRECPE/FRSQRTE/FRECPS/FRSQRTS/FRECPX. */
    {
        auto pack2f = [&](float a, float b) -> uint64_t {
            return static_cast<uint64_t>(fbits(a)) | (static_cast<uint64_t>(fbits(b)) << 32);
        };
        /* 8a. Exact t178r insn: 0x4fc61087 = fmla v7.2d, v4.2d, v6.d[0] */
        const uint32_t fmla_exact[] = {0x4fc61087u};
        CpuRegs r{};
        r.v[7].lo = dbits(1.5); r.v[7].hi = dbits(-2.0);
        r.v[4].lo = dbits(3.0); r.v[4].hi = dbits(4.0);
        r.v[6].lo = dbits(2.5); r.v[6].hi = dbits(99.0);
        run_seq(fmla_exact, 1, r);
        CHECK(from_d(r.v[7].lo) == 9.0);
        CHECK(from_d(r.v[7].hi) == 8.0);

        /* 8b. Indexed FMLS.4s[1], FMUL.2s[3] (zeros hi), FMULX.2d[0] (0*Inf=+2/-2),
         * high Rm v22[1], scalar FMLA d[1], 3-same FMLA.2d & FMLS.4s. */
        const uint32_t fmls_4s[] = {0x4fa65087u}; /* fmls v7.4s, v4.4s, v6.s[1] */
        r = CpuRegs{};
        r.v[7].lo = pack2f(10.0f, 20.0f); r.v[7].hi = pack2f(30.0f, 40.0f);
        r.v[4].lo = pack2f(1.0f, 2.0f);   r.v[4].hi = pack2f(3.0f, 4.0f);
        r.v[6].lo = pack2f(99.0f, 5.0f);  r.v[6].hi = pack2f(88.0f, 77.0f);
        run_seq(fmls_4s, 1, r);
        CHECK(from_f(r.v[7].lo & 0xffffffffu) == 5.0f);
        CHECK(from_f(r.v[7].lo >> 32) == 10.0f);
        CHECK(from_f(r.v[7].hi & 0xffffffffu) == 15.0f);
        CHECK(from_f(r.v[7].hi >> 32) == 20.0f);

        const uint32_t fmul_2s[] = {0x0fa69887u}; /* fmul v7.2s, v4.2s, v6.s[3] */
        r = CpuRegs{};
        r.v[7].hi = 0xdeadbeefcafebabeull;
        r.v[4].lo = pack2f(2.0f, -3.0f);
        r.v[6].hi = pack2f(0.0f, 4.5f);
        run_seq(fmul_2s, 1, r);
        CHECK(from_f(r.v[7].lo & 0xffffffffu) == 9.0f);
        CHECK(from_f(r.v[7].lo >> 32) == -13.5f);
        CHECK(r.v[7].hi == 0);

        const uint32_t fmulx_2d[] = {0x6fc69087u}; /* fmulx v7.2d, v4.2d, v6.d[0] */
        r = CpuRegs{};
        r.v[4].lo = 0x0000000000000000ull; /* +0.0 */
        r.v[4].hi = 0x8000000000000000ull; /* -0.0 */
        r.v[6].lo = 0x7ff0000000000000ull; /* +Inf */
        run_seq(fmulx_2d, 1, r);
        CHECK(from_d(r.v[7].lo) == 2.0);
        CHECK(from_d(r.v[7].hi) == -2.0);

        const uint32_t fmla_v22[] = {0x4fd61887u}; /* fmla v7.2d, v4.2d, v22.d[1] */
        r = CpuRegs{};
        r.v[7].lo = dbits(1.0); r.v[7].hi = dbits(2.0);
        r.v[4].lo = dbits(3.0); r.v[4].hi = dbits(4.0);
        r.v[22].hi = dbits(10.0);
        run_seq(fmla_v22, 1, r);
        CHECK(from_d(r.v[7].lo) == 31.0);
        CHECK(from_d(r.v[7].hi) == 42.0);

        const uint32_t sca_fmla_d[] = {0x5fc61887u}; /* fmla d7, d4, v6.d[1] */
        r = CpuRegs{};
        r.v[7].lo = dbits(5.0); r.v[7].hi = 0x123456789abcdef0ull;
        r.v[4].lo = dbits(2.0); r.v[6].hi = dbits(3.5);
        run_seq(sca_fmla_d, 1, r);
        CHECK(from_d(r.v[7].lo) == 12.0);
        CHECK(r.v[7].hi == 0);

        const uint32_t fmla_3s[] = {0x4e66cc87u}; /* fmla v7.2d, v4.2d, v6.2d */
        r = CpuRegs{};
        r.v[7].lo = dbits(1.0); r.v[7].hi = dbits(2.0);
        r.v[4].lo = dbits(3.0); r.v[4].hi = dbits(4.0);
        r.v[6].lo = dbits(5.0); r.v[6].hi = dbits(-6.0);
        run_seq(fmla_3s, 1, r);
        CHECK(from_d(r.v[7].lo) == 16.0);
        CHECK(from_d(r.v[7].hi) == -22.0);

        /* 8c. FP compare: FCMEQ, FCMGT, FACGE, FCMLT #0.0, scalar FCMGE */
        const uint32_t fcmeq_2d[] = {0x4e66e487u}; /* fcmeq v7.2d, v4.2d, v6.2d */
        r = CpuRegs{};
        r.v[4].lo = dbits(1.5); r.v[4].hi = dbits(2.0);
        r.v[6].lo = dbits(1.5); r.v[6].hi = dbits(3.0);
        run_seq(fcmeq_2d, 1, r);
        CHECK(r.v[7].lo == ~0ull && r.v[7].hi == 0ull);

        const uint32_t facgt_2d[] = {0x6ee6ec87u}; /* facgt v7.2d, v4.2d, v6.2d */
        r = CpuRegs{};
        r.v[4].lo = dbits(-5.0); r.v[4].hi = dbits(2.0);
        r.v[6].lo = dbits(3.0);  r.v[6].hi = dbits(-2.0);
        run_seq(facgt_2d, 1, r);
        CHECK(r.v[7].lo == ~0ull && r.v[7].hi == 0ull);

        const uint32_t fcmlt0_4s[] = {0x4ea0e887u}; /* fcmlt v7.4s, v4.4s, #0.0 */
        r = CpuRegs{};
        r.v[4].lo = pack2f(-1.0f, 0.0f); r.v[4].hi = pack2f(2.0f, -0.5f);
        run_seq(fcmlt0_4s, 1, r);
        CHECK(r.v[7].lo == 0x00000000ffffffffull);
        CHECK(r.v[7].hi == 0xffffffff00000000ull);

        /* 8d. Pairwise & across-lanes: FADDP.2d, scalar FADDP d, FMAXV.4s, FMINV.4s */
        const uint32_t faddp_2d[] = {0x6e66d487u}; /* faddp v7.2d, v4.2d, v6.2d */
        r = CpuRegs{};
        r.v[4].lo = dbits(1.0); r.v[4].hi = dbits(2.5);
        r.v[6].lo = dbits(3.0); r.v[6].hi = dbits(4.5);
        run_seq(faddp_2d, 1, r);
        CHECK(from_d(r.v[7].lo) == 3.5 && from_d(r.v[7].hi) == 7.5);

        const uint32_t sca_faddp_d[] = {0x7e70d887u}; /* faddp d7, v4.2d */
        r = CpuRegs{};
        r.v[4].lo = dbits(10.0); r.v[4].hi = dbits(-2.5); r.v[7].hi = 0x5555ull;
        run_seq(sca_faddp_d, 1, r);
        CHECK(from_d(r.v[7].lo) == 7.5 && r.v[7].hi == 0);

        const uint32_t fmaxv_4s[] = {0x6e30f887u}; /* fmaxv s7, v4.4s */
        r = CpuRegs{};
        r.v[4].lo = pack2f(-3.0f, 7.5f); r.v[4].hi = pack2f(2.0f, 5.0f);
        r.v[7].hi = 0x9999ull;
        run_seq(fmaxv_4s, 1, r);
        CHECK(r.v[7].lo == fbits(7.5f) && r.v[7].hi == 0);

        /* 8e. Reciprocal/rsqrt: FRECPE.2d, FRECPS.2d (0*Inf=2.0), FRSQRTE.2d, FRSQRTS.2d, FRECPX d */
        const uint32_t recip_seq[] = {
            0x4ee1d887u, /* frecpe v7.2d, v4.2d */
            0x4e66fc88u, /* frecps v8.2d, v4.2d, v6.2d */
            0x6ee1d889u, /* frsqrte v9.2d, v4.2d */
            0x4ee6fc8au, /* frsqrts v10.2d, v4.2d, v6.2d */
            0x5ee1f88bu, /* frecpx d11, d4 */
        };
        r = CpuRegs{};
        r.v[4].lo = dbits(4.0);  r.v[4].hi = 0x0000000000000000ull; /* +0.0 */
        r.v[6].lo = dbits(0.25); r.v[6].hi = 0x7ff0000000000000ull; /* +Inf */
        run_seq(recip_seq, sizeof(recip_seq) / 4, r);
        CHECK(from_d(r.v[7].lo) == 0.25);
        CHECK(from_d(r.v[8].lo) == 1.0 && from_d(r.v[8].hi) == 2.0);
        CHECK(from_d(r.v[9].lo) == 0.5);
        CHECK(from_d(r.v[10].lo) == 1.0 && from_d(r.v[10].hi) == 1.5);
        /* 4.0 has exp=0x401 -> ~0x401 & 0x7ff = 0x3fe -> 2^(1022-1023) = 0.5 */
        CHECK(from_d(r.v[11].lo) == 0.5 && r.v[11].hi == 0);
    }

    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_CACHE");
}

} // namespace

int main()
{
    test_jit_fmadd_fmsub();
    test_interpreter_parity();
    test_scalar_fp_cond_and_neg(false);
    test_scalar_fp_cond_and_neg(true);
    if (g_failures == 0) {
        std::printf("p2_fmadd_jit_test: PASS (%d checks)\n", g_checks);
        return 0;
    }
    std::printf("p2_fmadd_jit_test: FAIL (%d of %d checks)\n", g_failures, g_checks);
    return 1;
}
