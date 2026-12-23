// SPDX-License-Identifier: MIT
/*
 * p2_audit_forms_test.cpp — M1.29 (t58): offline cases for the instruction forms
 * exercised by the -6067 crypto/bignum call chain (0x8c623e0 → 0x8c209ec →
 * 0x8c4de78 / 0x8c66fb0 / 0x8c5e3ec ...).
 *
 * Every case is executed twice: once through the P2 interpreter and once through
 * the JIT (LibXlt, forced tier-up), and compared against the architectural
 * result computed by hand / from QEMU's TCG semantics:
 *   ext/uzp1/zip1/trn1, ushl/sshl, shl/ushr/sshr, movi (2d/8h), dup, ins,
 *   umov, neg/add/sub vector, extended-register add/sub, conditional aliases
 *   (cset/csetm/cinc/ngc/csinc/ccmp), eor immediate, extr, stp/ldp q pairs,
 *   st1/ld1 multi-structure (4s, post-index), aese/aesmc/aesd/aesimc.
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>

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
constexpr uint64_t kData = kRamBase + 0x4000;
constexpr uint64_t kStack = kRamBase + 0x80000;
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
        regs.sp = kStack;
    }
    ~Machine() { std::free(ram); }

    void w32(uint64_t at, uint32_t word) { std::memcpy(ram + (at - kRamBase), &word, 4); }
    void w64(uint64_t at, uint64_t v) { std::memcpy(ram + (at - kRamBase), &v, 8); }
    void wbytes(uint64_t at, const uint8_t *b, size_t n)
    {
        std::memcpy(ram + (at - kRamBase), b, n);
    }
    uint64_t r64(uint64_t at) const
    {
        uint64_t v;
        std::memcpy(&v, ram + (at - kRamBase), 8);
        return v;
    }
    void vset(int r, uint64_t lo, uint64_t hi)
    {
        regs.v[r].lo = lo;
        regs.v[r].hi = hi;
    }
};

struct Case {
    const char *name;
    uint32_t word;
    std::function<void(Machine &)> setup;
    std::function<void(Machine &, bool)> verify; /* second arg: interpreter (true) or JIT */
};

void run_case(const Case &c)
{
    Machine interp;
    interp.w32(kCode, c.word);
    c.setup(interp);
    P2Engine engine(&interp.ops, &interp.regs);
    engine.set_slice_mode(true);
    std::string err;
    const int rc = engine.step_one(&err);
    if (rc != 0) {
        std::fprintf(stderr, "FAIL %s: interpreter rc=%d err=%s\n", c.name, rc, err.c_str());
        ++g_failures;
    }
    ++g_checks;
    c.verify(interp, true);

    Machine jit;
    jit.w32(kCode, c.word);
    jit.w32(kCode + 4, kHlt);
    c.setup(jit);
    LibXlt lib(jit.ops);
    CHECK(lib.init(&err));
    Stats stats{};
    const int jrc = lib.run(&jit.regs, 100, false, &stats, &err);
    if (jrc != 0 || !jit.regs.halted) {
        std::fprintf(stderr, "FAIL %s: JIT rc=%d halted=%d err=%s\n", c.name, jrc,
                     (int)jit.regs.halted, err.c_str());
        ++g_failures;
    }
    ++g_checks;
    c.verify(jit, false);
}

/* ---- value helpers ---- */
struct V128 {
    uint64_t lo, hi;
};

uint8_t lane8(V128 v, unsigned i)
{
    uint8_t b[16];
    std::memcpy(b, &v.lo, 8);
    std::memcpy(b + 8, &v.hi, 8);
    return b[i];
}
uint16_t lane16(V128 v, unsigned i)
{
    uint8_t b[16];
    std::memcpy(b, &v.lo, 8);
    std::memcpy(b + 8, &v.hi, 8);
    uint16_t x;
    std::memcpy(&x, b + i * 2, 2);
    return x;
}
uint32_t lane32(V128 v, unsigned i)
{
    uint8_t b[16];
    std::memcpy(b, &v.lo, 8);
    std::memcpy(b + 8, &v.hi, 8);
    uint32_t x;
    std::memcpy(&x, b + i * 4, 4);
    return x;
}
V128 from_bytes(const uint8_t *b)
{
    V128 v;
    std::memcpy(&v.lo, b, 8);
    std::memcpy(&v.hi, b + 8, 8);
    return v;
}
void to_bytes(V128 v, uint8_t *b)
{
    std::memcpy(b, &v.lo, 8);
    std::memcpy(b + 8, &v.hi, 8);
}
V128 concat_ext(V128 a, V128 b, unsigned imm)
{
    uint8_t c[32], o[16];
    to_bytes(a, c);
    to_bytes(b, c + 16);
    std::memcpy(o, c + imm, 16);
    return from_bytes(o);
}
V128 lanes_4s(std::initializer_list<uint32_t> l)
{
    uint8_t b[16] = {};
    unsigned i = 0;
    for (uint32_t x : l) {
        if (i < 4)
            std::memcpy(b + i * 4, &x, 4);
        ++i;
    }
    return from_bytes(b);
}

const V128 kA = {0x0102030405060708ULL, 0x1112131415161718ULL};
const V128 kB = {0x0a0b0c0d0e0f1011ULL, 0x1a1b1c1d1e1f2021ULL};
constexpr uint64_t kP = 0x0123456789abcdefULL;
constexpr uint64_t kQ = 0xfedcba9876543210ULL;

constexpr uint8_t kPt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                             0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
constexpr uint8_t kKey[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                              0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
constexpr uint8_t kAfterAese[16] = {0x63, 0x53, 0xe0, 0x8c, 0x09, 0x60, 0xe1, 0x04,
                                    0xcd, 0x70, 0xb7, 0x51, 0xba, 0xca, 0xd0, 0xe7};
constexpr uint8_t kAfterAesd[16] = {0x52, 0x60, 0x47, 0xd0, 0x72, 0x7c, 0xa0, 0xfc,
                                    0x3a, 0x6c, 0x54, 0x17, 0x1f, 0x96, 0x90, 0x08};
constexpr uint8_t kAfterMc[16] = {0x5f, 0x72, 0x64, 0x15, 0x57, 0xf5, 0xbc, 0x92,
                                  0xf7, 0xbe, 0x3b, 0x29, 0x1d, 0xb9, 0xf9, 0x1a};

/* ---- cases ---- */

void case_vec_misc()
{
    run_case({"ext #8", 0x6e014000u,
              [](Machine &m) {
                  m.vset(0, kA.lo, kA.hi);
                  m.vset(1, kB.lo, kB.hi);
              },
              [](Machine &m, bool) {
                  const V128 e = concat_ext(kA, kB, 8);
                  CHECK(m.regs.v[0].lo == e.lo && m.regs.v[0].hi == e.hi);
              }});
    run_case({"ext #15", 0x6e017800u,
              [](Machine &m) {
                  m.vset(0, kA.lo, kA.hi);
                  m.vset(1, kB.lo, kB.hi);
              },
              [](Machine &m, bool) {
                  const V128 e = concat_ext(kA, kB, 15);
                  CHECK(m.regs.v[0].lo == e.lo && m.regs.v[0].hi == e.hi);
              }});
    /* 64-bit ext v0.8b, v1.8b, v2.8b, #3: must pull from v2.lo (not v1.hi) and zero v0.hi */
    run_case({"ext v0.8b,#3", 0x2e021820u,
              [](Machine &m) {
                  m.vset(0, 0ULL, 0xffffffffffffffffULL);
                  m.vset(1, 0x0706050403020100ULL, 0xdeadbeefcafebabeULL);
                  m.vset(2, 0x1716151413121110ULL, 0x9999999999999999ULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0x1211100706050403ULL);
                  CHECK(m.regs.v[0].hi == 0ULL);
              }});
    /* Narrowing *2 shift-imm must preserve Vd.lo (previously wiped to 0 in xlt_vec_shift_imm). */
    run_case({"shrn2 v0.16b,v1.8h,#4", 0x4f0c8420u,
              [](Machine &m) {
                  m.vset(0, 0x1122334455667788ULL, 0xffffffffffffffffULL);
                  m.vset(1, 0x0340023001200010ULL, 0x0780067005600450ULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0x1122334455667788ULL);
                  CHECK(m.regs.v[0].hi == 0x7867564534231201ULL);
              }});
    run_case({"rshrn2 v0.8h,v1.4s,#12", 0x4f148c20u,
              [](Machine &m) {
                  m.vset(0, 0xdeadbeefcafebabeULL, 0ULL);
                  m.vset(1, 0x00012800000017ffULL, 0x00034fff00023800ULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0xdeadbeefcafebabeULL);
                  CHECK(m.regs.v[0].hi == 0x0035002400130001ULL);
              }});
    run_case({"sqshrn2 v0.8h,v1.4s,#8", 0x4f189420u,
              [](Machine &m) {
                  m.vset(0, 0x0123456789abcdefULL, 0ULL);
                  m.vset(1, 0x7fffffff00012300ULL, 0xffffff0080000000ULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0x0123456789abcdefULL);
                  CHECK(m.regs.v[0].hi == 0xffff80007fff0123ULL);
              }});
    run_case({"uqrshrn2 v0.4s,v1.2d,#1", 0x6f3f9c20u,
              [](Machine &m) {
                  m.vset(0, 0xaabbccddeeff0011ULL, 0ULL);
                  m.vset(1, 0xffffffffffffffffULL, 0x0000000000000003ULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0xaabbccddeeff0011ULL);
                  CHECK(m.regs.v[0].hi == 0x00000002ffffffffULL);
              }});
    run_case({"urshr v0.2d,v1.2d,#1", 0x6f7f2420u,
              [](Machine &m) {
                  m.vset(1, 0xffffffffffffffffULL, 0x0000000000000003ULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0x8000000000000000ULL);
                  CHECK(m.regs.v[0].hi == 2ULL);
              }});
    run_case({"sqadd v0.4h,v1.4h,v2.4h", 0x0e620c20u,
              [](Machine &m) {
                  m.vset(0, 0ULL, 0xffffffffffffffffULL);
                  m.vset(1, 0x80007fff00010002ULL, 0x1111111111111111ULL);
                  m.vset(2, 0xffff000100030004ULL, 0x2222222222222222ULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0x80007fff00040006ULL);
                  CHECK(m.regs.v[0].hi == 0ULL);
              }});
    run_case({"sqadd v0.2d,v1.2d,v2.2d", 0x4ee20c20u,
              [](Machine &m) {
                  m.vset(1, 0x7fffffffffffffffULL, 0x8000000000000000ULL);
                  m.vset(2, 1ULL, 0xffffffffffffffffULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0x7fffffffffffffffULL);
                  CHECK(m.regs.v[0].hi == 0x8000000000000000ULL);
              }});
    run_case({"ushl v0.4h,v1.4h,v2.4h", 0x2e624420u,
              [](Machine &m) {
                  m.vset(0, 0ULL, 0xffffffffffffffffULL);
                  m.vset(1, 0x0080004000200010ULL, 0xaaaaaaaaaaaaaaaaULL);
                  m.vset(2, 0x00fe00ff00010002ULL, 0x0001000100010001ULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == 0x0020002000400040ULL);
                  CHECK(m.regs.v[0].hi == 0ULL);
              }});
    /* uzp1 v26.4s, v26.4s, v27.4s: lanes a0,a2,b0,b2 */
    run_case({"uzp1 v26.4s", 0x4e9b1b5au,
              [](Machine &m) {
                  m.vset(26, kA.lo, kA.hi);
                  m.vset(27, kB.lo, kB.hi);
              },
              [](Machine &m, bool) {
                  const V128 e = lanes_4s({lane32(kA, 0), lane32(kA, 2), lane32(kB, 0),
                                           lane32(kB, 2)});
                  CHECK(m.regs.v[26].lo == e.lo && m.regs.v[26].hi == e.hi);
              }});
    /* zip1 v0.4s, v1.4s, v2.4s: a0,b0,a1,b1 */
    run_case({"zip1 v0.4s", 0x4e823820u,
              [](Machine &m) {
                  m.vset(1, kA.lo, kA.hi);
                  m.vset(2, kB.lo, kB.hi);
              },
              [](Machine &m, bool) {
                  const V128 e = lanes_4s({lane32(kA, 0), lane32(kB, 0), lane32(kA, 1),
                                           lane32(kB, 1)});
                  CHECK(m.regs.v[0].lo == e.lo && m.regs.v[0].hi == e.hi);
              }});
    /* trn1 v0.4s: a0,b0,a2,b2 */
    run_case({"trn1 v0.4s", 0x4e822820u,
              [](Machine &m) {
                  m.vset(1, kA.lo, kA.hi);
                  m.vset(2, kB.lo, kB.hi);
              },
              [](Machine &m, bool) {
                  const V128 e = lanes_4s({lane32(kA, 0), lane32(kB, 0), lane32(kA, 2),
                                           lane32(kB, 2)});
                  CHECK(m.regs.v[0].lo == e.lo && m.regs.v[0].hi == e.hi);
              }});
    /* ushl v0.2d, v1.2d, v2.2d: lane0 amount +5, lane1 amount -5 (0xfb) */
    run_case({"ushl v0.2d", 0x6ee24420u,
              [](Machine &m) {
                  m.vset(1, kA.lo, kA.hi);
                  m.vset(2, 0x05ULL, 0xfbULL);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == (kA.lo << 5));
                  CHECK(m.regs.v[0].hi == (kA.hi >> 5));
              }});
    run_case({"shl v1.2d,v6.2d,#32", 0x4f6054c1u,
              [](Machine &m) { m.vset(6, kA.lo, kA.hi); },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[1].lo == (kA.lo << 32));
                  CHECK(m.regs.v[1].hi == (kA.hi << 32));
              }});
    run_case({"ushr v2.2d,v3.2d,#5", 0x6f7b0462u,
              [](Machine &m) { m.vset(3, kA.lo, kA.hi); },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[2].lo == (kA.lo >> 5));
                  CHECK(m.regs.v[2].hi == (kA.hi >> 5));
              }});
    run_case({"sshr v2.2d,v3.2d,#5", 0x4f7b0462u,
              [](Machine &m) { m.vset(3, kA.lo, kA.hi); },
              [](Machine &m, bool) {
                  const int64_t lo = static_cast<int64_t>(kA.lo) >> 5;
                  const int64_t hi = static_cast<int64_t>(kA.hi) >> 5;
                  CHECK(m.regs.v[2].lo == static_cast<uint64_t>(lo));
                  CHECK(m.regs.v[2].hi == static_cast<uint64_t>(hi));
              }});
    run_case({"movi v0.2d,#0", 0x6f00e400u,
              [](Machine &m) { m.vset(0, 0xdead, 0xbeef); },
              [](Machine &m, bool) { CHECK(m.regs.v[0].lo == 0 && m.regs.v[0].hi == 0); }});
    run_case({"movi v0.8h,#0xab", 0x4f058560u,
              [](Machine &m) { m.vset(0, 0, 0); },
              [](Machine &m, bool) {
                  for (unsigned i = 0; i < 8; ++i)
                      CHECK(lane16({m.regs.v[0].lo, m.regs.v[0].hi}, i) == 0x00ab);
              }});
    run_case({"dup v5.2d,x10", 0x4e080d45u,
              [](Machine &m) { m.regs.x[10] = kP; },
              [](Machine &m, bool) { CHECK(m.regs.v[5].lo == kP && m.regs.v[5].hi == kP); }});
    run_case({"mov v3.d[1],x5", 0x4e181ca3u,
              [](Machine &m) {
                  m.vset(3, kA.lo, kA.hi);
                  m.regs.x[5] = kP;
              },
              [](Machine &m, bool) { CHECK(m.regs.v[3].lo == kA.lo && m.regs.v[3].hi == kP); }});
    run_case({"mov w3,v0.s[3]", 0x0e1c3c03u,
              [](Machine &m) { m.vset(0, kA.lo, kA.hi); },
              [](Machine &m, bool) {
                  CHECK(m.regs.x[3] == static_cast<uint64_t>(lane32(kA, 3)));
              }});
    run_case({"neg v4.2d,v5.2d", 0x6ee0b8a4u,
              [](Machine &m) { m.vset(5, kA.lo, kA.hi); },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[4].lo == (0ULL - kA.lo));
                  CHECK(m.regs.v[4].hi == (0ULL - kA.hi));
              }});
    run_case({"add v0.2d,v1.2d,v2.2d", 0x4ee28420u,
              [](Machine &m) {
                  m.vset(1, kA.lo, kA.hi);
                  m.vset(2, kB.lo, kB.hi);
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == kA.lo + kB.lo);
                  CHECK(m.regs.v[0].hi == kA.hi + kB.hi);
              }});
    run_case({"sub v0.8h,v1.8h,v2.8h", 0x6e628420u,
              [](Machine &m) {
                  m.vset(1, kA.lo, kA.hi);
                  m.vset(2, kB.lo, kB.hi);
              },
              [](Machine &m, bool) {
                  for (unsigned i = 0; i < 8; ++i) {
                      const uint16_t e =
                          static_cast<uint16_t>(lane16(kA, i) - lane16(kB, i));
                      CHECK(lane16({m.regs.v[0].lo, m.regs.v[0].hi}, i) == e);
                  }
              }});
    run_case({"ushr v0.16b,v1.16b,#3", 0x6f0d0420u,
              [](Machine &m) { m.vset(1, kA.lo, kA.hi); },
              [](Machine &m, bool) {
                  for (unsigned i = 0; i < 16; ++i)
                      CHECK(lane8({m.regs.v[0].lo, m.regs.v[0].hi}, i) ==
                            static_cast<uint8_t>(lane8(kA, i) >> 3));
              }});
}

void case_scalar_misc()
{
    run_case({"add x0,x1,w2,sxtw", 0x8b22c020u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) {
                  const uint64_t w2 = static_cast<uint64_t>(
                      static_cast<int64_t>(static_cast<int32_t>(kQ)));
                  CHECK(m.regs.x[0] == kP + w2);
              }});
    run_case({"add x0,x1,w2,uxtb #2", 0x8b220820u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) { CHECK(m.regs.x[0] == kP + ((kQ & 0xffULL) << 2)); }});
    run_case({"add x0,x1,w2,uxtw #3", 0x8b224c20u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.x[0] == kP + ((kQ & 0xffffffffULL) << 3));
              }});
    run_case({"sub x0,x1,w2,sxth", 0xcb22a020u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) {
                  const uint64_t v = static_cast<uint64_t>(
                      static_cast<int64_t>(static_cast<int16_t>(kQ)));
                  CHECK(m.regs.x[0] == kP - v);
              }});
    run_case({"cset w2,eq (Z=1)", 0x1a9f17e2u,
              [](Machine &m) { m.regs.nzcv = 0x40000000u; },
              [](Machine &m, bool) { CHECK(m.regs.x[2] == 1); }});
    run_case({"cset w2,ne (Z=1)", 0x1a9f07e2u,
              [](Machine &m) { m.regs.nzcv = 0x40000000u; },
              [](Machine &m, bool) { CHECK(m.regs.x[2] == 0); }});
    run_case({"csetm w0,cc (C=0)", 0x5a9f23e0u,
              [](Machine &m) { m.regs.nzcv = 0; },
              [](Machine &m, bool) { CHECK(m.regs.x[0] == 0xffffffffULL); }});
    run_case({"csetm w0,cc (C=1)", 0x5a9f23e0u,
              [](Machine &m) { m.regs.nzcv = 0x20000000u; },
              [](Machine &m, bool) { CHECK(m.regs.x[0] == 0); }});
    run_case({"cinc x12,x23,ne (Z=0)", 0x9a9706ecu,
              [](Machine &m) {
                  m.regs.x[23] = kP;
                  m.regs.nzcv = 0;
              },
              [](Machine &m, bool) { CHECK(m.regs.x[12] == kP + 1); }});
    run_case({"cinc x12,x23,ne (Z=1)", 0x9a9706ecu,
              [](Machine &m) {
                  m.regs.x[23] = kP;
                  m.regs.nzcv = 0x40000000u;
              },
              [](Machine &m, bool) { CHECK(m.regs.x[12] == kP); }});
    run_case({"ngc x13,xzr (C=0)", 0xda1f03edu,
              [](Machine &m) { m.regs.nzcv = 0; },
              [](Machine &m, bool) { CHECK(m.regs.x[13] == ~0ULL); }});
    run_case({"ngc x13,xzr (C=1)", 0xda1f03edu,
              [](Machine &m) { m.regs.nzcv = 0x20000000u; },
              [](Machine &m, bool) { CHECK(m.regs.x[13] == 0); }});
    run_case({"csinc x8,x8,xzr,hi (Z=1)", 0x9a9f8508u,
              [](Machine &m) {
                  m.regs.x[8] = kP;
                  m.regs.nzcv = 0x40000000u; /* Z=1 => hi false => x8+1 */
              },
              [](Machine &m, bool) { CHECK(m.regs.x[8] == 1); }});
    run_case({"ccmp x0,#2,#0,ne (Z=0)", 0xfa421800u,
              [](Machine &m) { m.regs.x[0] = kP; },
              [](Machine &m, bool) {
                  /* kP - 2: N=0 (positive), Z=0, C=1, V=0 => 0x20000000 */
                  CHECK(m.regs.nzcv == 0x20000000u);
              }});
    run_case({"ccmp x0,#2,#0,ne (Z=1)", 0xfa421800u,
              [](Machine &m) {
                  m.regs.x[0] = kP;
                  m.regs.nzcv = 0x40000000u;
              },
              [](Machine &m, bool) { CHECK(m.regs.nzcv == 0); }});
    run_case({"eor x0,x1,#0x0f0f..", 0xd200cc20u,
              [](Machine &m) { m.regs.x[1] = kP; },
              [](Machine &m, bool) { CHECK(m.regs.x[0] == (kP ^ 0x0f0f0f0f0f0f0f0fULL)); }});
    /* EXTR Rd,Rn,Rm,#lsb = concat(Rn:Rm) >> lsb = (Rm >> lsb) | (Rn << (N-lsb)).  Rn (x1,
     * kP) is the high half, Rm (x2, kQ) the low half; at lsb 0 the result is Rm.  P2 used
     * to compute (Rn>>lsb)|(Rm<<(N-lsb)), disagreeing with the JIT for lsb > 0. */
    run_case({"extr x0,x1,x2,#5", 0x93c21420u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.x[0] == ((kQ >> 5) | (kP << 59)));
              }});
    run_case({"extr x0,x1,x2,#0", 0x93c20020u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) { CHECK(m.regs.x[0] == kQ); }});
    run_case({"extr w0,w1,w2,#0", 0x13820020u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) { CHECK(m.regs.x[0] == (kQ & 0xffffffffULL)); }});
    run_case({"extr w0,w1,w2,#5", 0x13821420u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) {
                  const uint32_t hi = (uint32_t)kP, lo = (uint32_t)kQ;
                  CHECK(m.regs.x[0] == (uint64_t)((lo >> 5) | (hi << 27)));
              }});
    run_case({"extr x0,x1,x2,#63", 0x93c2fc20u,
              [](Machine &m) {
                  m.regs.x[1] = kP;
                  m.regs.x[2] = kQ;
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.x[0] == ((kQ >> 63) | (kP << 1)));
              }});
}

void case_memory()
{
    /* stp q0,q1,[sp],#32 */
    run_case({"stp q0,q1,[sp],#32", 0xac8107e0u,
              [](Machine &m) {
                  m.vset(0, kA.lo, kA.hi);
                  m.vset(1, kB.lo, kB.hi);
              },
              [](Machine &m, bool) {
                  uint8_t e[16];
                  to_bytes(kA, e);
                  CHECK(std::memcmp(m.ram + (kStack - kRamBase), e, 16) == 0);
                  to_bytes(kB, e);
                  CHECK(std::memcmp(m.ram + (kStack + 16 - kRamBase), e, 16) == 0);
                  CHECK(m.regs.sp == kStack + 32);
              }});
    /* ldp q0,q1,[x1,#16] */
    run_case({"ldp q0,q1,[x1,#16]", 0xad408420u,
              [](Machine &m) {
                  uint8_t e[16];
                  to_bytes(kA, e);
                  m.wbytes(kData + 16, e, 16);
                  to_bytes(kB, e);
                  m.wbytes(kData + 32, e, 16);
                  m.regs.x[1] = kData;
              },
              [](Machine &m, bool) {
                  CHECK(m.regs.v[0].lo == kA.lo && m.regs.v[0].hi == kA.hi);
                  CHECK(m.regs.v[1].lo == kB.lo && m.regs.v[1].hi == kB.hi);
              }});
    /* stur q0,[sp,#16] */
    run_case({"stur q0,[sp,#16]", 0x3c8103e0u,
              [](Machine &m) { m.vset(0, kA.lo, kA.hi); },
              [](Machine &m, bool) {
                  uint8_t e[16];
                  to_bytes(kA, e);
                  CHECK(std::memcmp(m.ram + (kStack + 16 - kRamBase), e, 16) == 0);
              }});
    /* st1 {v0.4s-v3.4s},[x4],#64: selem=1, rpt=4 -> register-major (QEMU loop r,e,xs) */
    run_case({"st1 {v0-v3}.4s,[x4],#64", 0x4c9f2880u,
              [](Machine &m) {
                  m.vset(0, kA.lo, kA.hi);
                  m.vset(1, kB.lo, kB.hi);
                  m.vset(2, 0x020406080a0c0e10ULL, 0x121416181a1c1e20ULL);
                  m.vset(3, 0x01030507090b0d0fULL, 0x11131517191b1d1fULL);
                  m.regs.x[4] = kData;
              },
              [](Machine &m, bool) {
                  const V128 vs[4] = {kA, kB,
                                      {0x020406080a0c0e10ULL, 0x121416181a1c1e20ULL},
                                      {0x01030507090b0d0fULL, 0x11131517191b1d1fULL}};
                  for (unsigned i = 0; i < 4; ++i)
                      for (unsigned r = 0; r < 4; ++r) {
                          uint32_t want = lane32(vs[r], i);
                          uint32_t got;
                          std::memcpy(&got, m.ram + (kData - kRamBase) + (r * 4 + i) * 4, 4);
                          CHECK(got == want);
                      }
                  CHECK(m.regs.x[4] == kData + 64);
              }});
    /* ld1 {v0.4s-v3.4s},[x2],#64 */
    run_case({"ld1 {v0-v3}.4s,[x2],#64", 0x4cdf2840u,
              [](Machine &m) {
                  const V128 vs[4] = {kA, kB,
                                      {0x020406080a0c0e10ULL, 0x121416181a1c1e20ULL},
                                      {0x01030507090b0d0fULL, 0x11131517191b1d1fULL}};
                  for (unsigned i = 0; i < 4; ++i)
                      for (unsigned r = 0; r < 4; ++r) {
                          uint32_t v = lane32(vs[r], i);
                          std::memcpy(m.ram + (kData - kRamBase) + (r * 4 + i) * 4, &v, 4);
                      }
                  m.regs.x[2] = kData;
              },
              [](Machine &m, bool) {
                  for (unsigned r = 0; r < 4; ++r) {
                      const V128 e = {m.regs.v[r].lo, m.regs.v[r].hi};
                      for (unsigned i = 0; i < 4; ++i) {
                          uint32_t want;
                          std::memcpy(&want, m.ram + (kData - kRamBase) + (r * 4 + i) * 4, 4);
                          CHECK(lane32(e, i) == want);
                      }
                  }
                  CHECK(m.regs.x[2] == kData + 64);
              }});
}

void case_aes()
{
    auto set16 = [](Machine &m, int r, const uint8_t *b) {
        m.vset(r, 0, 0);
        std::memcpy(&m.regs.v[r].lo, b, 8);
        std::memcpy(&m.regs.v[r].hi, b + 8, 8);
    };
    run_case({"aese v1.16b,v2.16b", 0x4e284841u,
              [=](Machine &m) {
                  set16(m, 1, kPt);
                  set16(m, 2, kKey);
              },
              [=](Machine &m, bool) {
                  uint8_t out[16];
                  std::memcpy(out, &m.regs.v[1].lo, 8);
                  std::memcpy(out + 8, &m.regs.v[1].hi, 8);
                  CHECK(std::memcmp(out, kAfterAese, 16) == 0);
              }});
    run_case({"aesd v1.16b,v2.16b", 0x4e285841u,
              [=](Machine &m) {
                  set16(m, 1, kPt);
                  set16(m, 2, kKey);
              },
              [=](Machine &m, bool) {
                  uint8_t out[16];
                  std::memcpy(out, &m.regs.v[1].lo, 8);
                  std::memcpy(out + 8, &m.regs.v[1].hi, 8);
                  CHECK(std::memcmp(out, kAfterAesd, 16) == 0);
              }});
    run_case({"aesmc v1.16b,v2.16b", 0x4e286841u,
              [=](Machine &m) { set16(m, 2, kAfterAese); },
              [=](Machine &m, bool) {
                  uint8_t out[16];
                  std::memcpy(out, &m.regs.v[1].lo, 8);
                  std::memcpy(out + 8, &m.regs.v[1].hi, 8);
                  CHECK(std::memcmp(out, kAfterMc, 16) == 0);
              }});
    run_case({"aesimc v1.16b,v2.16b", 0x4e287841u,
              [=](Machine &m) { set16(m, 2, kAfterMc); },
              [=](Machine &m, bool) {
                  uint8_t out[16];
                  std::memcpy(out, &m.regs.v[1].lo, 8);
                  std::memcpy(out + 8, &m.regs.v[1].hi, 8);
                  CHECK(std::memcmp(out, kAfterAese, 16) == 0);
              }});
}

void test_decode_words()
{
    const uint32_t words[] = {0x6e014000u, 0x6e017800u, 0x4e9b1b5au, 0x4e823820u,
                              0x4e822820u, 0x6ee24420u, 0x4f6054c1u, 0x6f7b0462u,
                              0x4f7b0462u, 0x6f00e400u, 0x4f058560u, 0x4e080d45u,
                              0x4e181ca3u, 0x0e1c3c03u, 0x6ee0b8a4u, 0x4ee28420u,
                              0x6e628420u, 0x6f0d0420u, 0x8b22c020u, 0x8b220820u,
                              0x8b224c20u, 0xcb22a020u, 0x1a9f17e2u, 0x1a9f07e2u,
                              0x5a9f23e0u, 0x9a9706ecu, 0xda1f03edu, 0x9a9f8508u,
                              0xfa421800u, 0xd200cc20u, 0x93c21420u, 0xac8107e0u,
                              0xad408420u, 0x3c8103e0u, 0x4c9f2880u, 0x4cdf2840u,
                              0x4e284841u, 0x4e285841u, 0x4e286841u, 0x4e287841u};
    for (uint32_t w : words) {
        const Insn in = decode(kCode, w);
        CHECK(!in.unsupported);
    }
}

void case_bitfield_zero_sign_ext()
{
    run_case({"uxtb w4,w4", 0x53001c84u,
              [](Machine &m) { m.regs.x[4] = 0xdeadbeef6d783f70ULL; },
              [](Machine &m, bool) { CHECK(m.regs.x[4] == 0x70ULL); }});
    run_case({"uxth w4,w4", 0x53003c84u,
              [](Machine &m) { m.regs.x[4] = 0xdeadbeef6d783f70ULL; },
              [](Machine &m, bool) { CHECK(m.regs.x[4] == 0x3f70ULL); }});
    run_case({"uxtb w0,wzr", 0x53001fe0u,
              [](Machine &m) { m.regs.x[0] = 0x1234ULL; m.regs.sp = 0xdeadbeef000000ffULL; },
              [](Machine &m, bool) { CHECK(m.regs.x[0] == 0ULL); }});
    run_case({"sxtb x0,wzr", 0x93401fe0u,
              [](Machine &m) { m.regs.x[0] = 0x1234ULL; m.regs.sp = 0xdeadbeef000000ffULL; },
              [](Machine &m, bool) { CHECK(m.regs.x[0] == 0ULL); }});
}

} // namespace

int main()
{
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");
    test_decode_words();
    case_bitfield_zero_sign_ext();
    case_vec_misc();
    case_scalar_misc();
    case_memory();
    case_aes();
    unsetenv("XLT_JIT_THRESHOLD");
    if (g_failures == 0) {
        std::printf("p2_audit_forms_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_audit_forms_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
}
