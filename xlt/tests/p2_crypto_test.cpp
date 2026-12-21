// SPDX-License-Identifier: MIT
/*
 * p2_crypto_test.cpp — M1.9: Armv8 SHA-1/SHA-256 update instructions.
 *
 * The iOS 27 bring-up reached LLB and then stopped on
 * `sha256su0 v0.4s, v1.4s` (0x5e282820) at PC 0x70103228 with
 * "unsupported P2 instruction": the decoder had no path for the Armv8 crypto
 * extension, which the kernel (sha2-ce) and iBoot use for every SHA-256 block.
 *
 * This test covers the ten update instructions the guest can legally issue from
 * EL0/EL1 (the FEAT_SHA1/FEAT_SHA256 pair; the AES, SHA-512 and SHA-3 families
 * remain unsupported and are not claimed):
 *
 *   sha256su0 <Vd>.4S, <Vn>.4S                    (0)
 *   sha256su1 <Vd>.4S, <Vn>.4S, <Vm>.4S           (1)
 *   sha256h   <Qd>, <Qn>, <Vm>.4S                 (2)
 *   sha256h2  <Qd>, <Qn>, <Vm>.4S                 (3)
 *   sha1c     <Qd>, <Sn>, <Vm>.4S                 (4)
 *   sha1p     <Qd>, <Sn>, <Vm>.4S                 (5)
 *   sha1m     <Qd>, <Sn>, <Vm>.4S                 (6)
 *   sha1h     <Sd>, <Sn>                          (7)
 *   sha1su0   <Vd>.4S, <Vn>.4S, <Vm>.4S           (8)
 *   sha1su1   <Vd>.4S, <Vm>.4S                    (9)
 *
 * The semantics are the architectural ones (Arm ARM C7.2.x, word-lane order as
 * in QEMU's target/arm/tcg/crypto_helper.c); the test models them independently
 * and then checks the engine against that model.  The FIPS 180-4 vectors drive
 * a whole SHA-256 and SHA-1 compression through the actual instructions, which
 * proves the state-carrying forms (sha256h/h2, sha1c/p/m) and the schedule
 * forms compose the way the kernel expects.
 *
 *   1. decode: every word maps to kVecCrypto with the right vec_op and shape.
 *   2. semantics: each instruction against the reference model, including the
 *      untouched lanes of the destination register.
 *   3. FIPS 180-4: SHA-256("abc") and SHA-1("abc") computed with the
 *      instructions and compared against scalar reference implementations.
 *   4. replay: 0x5e282820 executes at the real bring-up PC 0x70103228.
 *   5. JIT: the same instruction under the C ABI agrees with the interpreter.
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

/* RAM window big enough to also cover the iBoot PC 0x70103228. */
constexpr uint64_t kRamBase = 0x70000000ULL;
constexpr uint64_t kRamSize = 0x200000ULL;
constexpr uint64_t kCode = kRamBase + 0x1000;
constexpr uint64_t kIbootPc = 0x70103228ULL;

/* Instruction encodings, assembled with aarch64-linux-gnu-as. */
constexpr uint32_t kSha256su0 = 0x5e282820u; /* sha256su0 v0.4s, v1.4s */
constexpr uint32_t kSha256su1 = 0x5e026020u; /* sha256su1 v0.4s, v1.4s, v2.4s */
constexpr uint32_t kSha256h = 0x5e024020u;   /* sha256h   q0, q1, v2.4s */
constexpr uint32_t kSha256h2 = 0x5e025020u;  /* sha256h2  q0, q1, v2.4s */
constexpr uint32_t kSha1c = 0x5e020020u;     /* sha1c     q0, s1, v2.4s */
constexpr uint32_t kSha1p = 0x5e021020u;     /* sha1p     q0, s1, v2.4s */
constexpr uint32_t kSha1m = 0x5e022020u;     /* sha1m     q0, s1, v2.4s */
constexpr uint32_t kSha1h = 0x5e280820u;     /* sha1h     s0, s1 */
constexpr uint32_t kSha1su0 = 0x5e023020u;   /* sha1su0   v0.4s, v1.4s, v2.4s */
constexpr uint32_t kSha1su1 = 0x5e281820u;   /* sha1su1   v0.4s, v1.4s */

/* Rd in [4:0], Rn in [9:5], Rm in [20:16].  Two-operand forms keep opcode bits
 * in [20:16], so only the register fields that actually carry a register may be
 * rewritten (the templates already hold Rd=0, Rn=1, Rm=2). */
constexpr uint32_t encode2(uint32_t base, int rd, int rn)
{
    const uint32_t fields = 0x1fu | (0x1fu << 5);
    return (base & ~fields) | static_cast<uint32_t>(rd) | (static_cast<uint32_t>(rn) << 5);
}

constexpr uint32_t encode(uint32_t base, int rd, int rn, int rm)
{
    const uint32_t fields = 0x1fu | (0x1fu << 5) | (0x1fu << 16);
    return (base & ~fields) | static_cast<uint32_t>(rd) | (static_cast<uint32_t>(rn) << 5) |
           (static_cast<uint32_t>(rm) << 16);
}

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

    void set_vec(int reg, const uint32_t w[4])
    {
        regs.v[reg].lo = static_cast<uint64_t>(w[0]) | (static_cast<uint64_t>(w[1]) << 32);
        regs.v[reg].hi = static_cast<uint64_t>(w[2]) | (static_cast<uint64_t>(w[3]) << 32);
    }

    void get_vec(int reg, uint32_t w[4]) const
    {
        w[0] = static_cast<uint32_t>(regs.v[reg].lo);
        w[1] = static_cast<uint32_t>(regs.v[reg].lo >> 32);
        w[2] = static_cast<uint32_t>(regs.v[reg].hi);
        w[3] = static_cast<uint32_t>(regs.v[reg].hi >> 32);
    }

    bool exec(uint64_t at, uint32_t word)
    {
        load(at, word);
        regs.pc = at;
        std::string error;
        const int rc = engine->step_one(&error);
        if (rc != 0) {
            std::fprintf(stderr, "step at %#llx failed: %s\n",
                         static_cast<unsigned long long>(at), error.c_str());
            ++g_failures;
            return false;
        }
        return true;
    }
};

const Operand &op(const Insn &insn, unsigned index)
{
    return insn.operands[index];
}

/* ------------------------------------------------------------------ */
/* Independent reference model (Arm ARM C7.2.x). */

uint32_t ror32(uint32_t x, unsigned r)
{
    return (x >> r) | (x << (32 - r));
}

uint32_t rol32(uint32_t x, unsigned r)
{
    return (x << r) | (x >> (32 - r));
}

uint32_t cho(uint32_t x, uint32_t y, uint32_t z)
{
    return (x & (y ^ z)) ^ z;
}

uint32_t par(uint32_t x, uint32_t y, uint32_t z)
{
    return x ^ y ^ z;
}

uint32_t maj(uint32_t x, uint32_t y, uint32_t z)
{
    return (x & y) | ((x | y) & z);
}

uint32_t s256_0(uint32_t x) { return ror32(x, 7) ^ ror32(x, 18) ^ (x >> 3); }
uint32_t s256_1(uint32_t x) { return ror32(x, 17) ^ ror32(x, 19) ^ (x >> 10); }
uint32_t bsig0(uint32_t x) { return ror32(x, 2) ^ ror32(x, 13) ^ ror32(x, 22); }
uint32_t bsig1(uint32_t x) { return ror32(x, 6) ^ ror32(x, 11) ^ ror32(x, 25); }

struct V4 {
    uint32_t w[4];
};

V4 ref_sha256su0(V4 d, V4 n)
{
    const uint32_t d1 = d.w[1];
    d.w[0] += s256_0(d1);
    d.w[1] += s256_0(d.w[2]);
    d.w[2] += s256_0(d.w[3]);
    d.w[3] += s256_0(n.w[0]);
    return d;
}

V4 ref_sha256su1(V4 d, V4 n, V4 m)
{
    /* Lanes 2 and 3 chain off the already-updated lanes 0 and 1. */
    d.w[0] += s256_1(m.w[2]) + n.w[1];
    d.w[1] += s256_1(m.w[3]) + n.w[2];
    d.w[2] += s256_1(d.w[0]) + n.w[3];
    d.w[3] += s256_1(d.w[1]) + m.w[0];
    return d;
}

V4 ref_sha256h(V4 d, V4 n, V4 m)
{
    uint32_t a = d.w[0], b = d.w[1], c = d.w[2], dd = d.w[3];
    uint32_t e = n.w[0], f = n.w[1], g = n.w[2], h = n.w[3];
    for (int i = 0; i < 4; ++i) {
        const uint32_t t0 = cho(e, f, g) + h + bsig1(e) + m.w[i];
        h = g;
        g = f;
        f = e;
        e = dd + t0;
        const uint32_t t1 = t0 + maj(a, b, c) + bsig0(a);
        dd = c;
        c = b;
        b = a;
        a = t1;
    }
    return V4{{a, b, c, dd}};
}

V4 ref_sha256h2(V4 d, V4 n, V4 m)
{
    uint32_t e = d.w[0], f = d.w[1], g = d.w[2], h = d.w[3];
    for (int i = 0; i < 4; ++i) {
        const uint32_t t0 = cho(e, f, g) + h + bsig1(e) + m.w[i];
        h = g;
        g = f;
        f = e;
        e = n.w[3 - i] + t0;
    }
    return V4{{e, f, g, h}};
}

V4 ref_sha1_3reg(V4 d, uint32_t e, V4 m, uint32_t (*fn)(uint32_t, uint32_t, uint32_t))
{
    uint32_t a = d.w[0], b = d.w[1], c = d.w[2], dd = d.w[3];
    for (int i = 0; i < 4; ++i) {
        const uint32_t t = fn(b, c, dd) + rol32(a, 5) + e + m.w[i];
        e = dd;
        dd = c;
        c = ror32(b, 2);
        b = a;
        a = t;
    }
    return V4{{a, b, c, dd}};
}

V4 ref_sha1h(V4 m)
{
    return V4{{ror32(m.w[0], 2), 0, 0, 0}};
}

V4 ref_sha1su0(V4 d, V4 n, V4 m)
{
    /* QEMU (crypto_helper.c crypto_sha1su0) folds the 64-bit words:
     *   d.l[0] = d.l[1] ^ d.l[0] ^ m.l[0];
     *   d.l[1] = n.l[0] ^ d.l[1] ^ m.l[1];
     * A 32-bit-lane form leaves the high word untouched and schedules wrongly. */
    const uint64_t d0 = (static_cast<uint64_t>(d.w[1]) << 32) | d.w[0];
    const uint64_t d1 = (static_cast<uint64_t>(d.w[3]) << 32) | d.w[2];
    const uint64_t n0 = (static_cast<uint64_t>(n.w[1]) << 32) | n.w[0];
    const uint64_t m0 = (static_cast<uint64_t>(m.w[1]) << 32) | m.w[0];
    const uint64_t m1 = (static_cast<uint64_t>(m.w[3]) << 32) | m.w[2];
    const uint64_t out0 = d1 ^ d0 ^ m0;
    const uint64_t out1 = n0 ^ d1 ^ m1;
    d.w[0] = static_cast<uint32_t>(out0);
    d.w[1] = static_cast<uint32_t>(out0 >> 32);
    d.w[2] = static_cast<uint32_t>(out1);
    d.w[3] = static_cast<uint32_t>(out1 >> 32);
    return d;
}

V4 ref_sha1su1(V4 d, V4 m)
{
    const uint32_t d0 = rol32(d.w[0] ^ m.w[1], 1);
    const uint32_t d1 = rol32(d.w[1] ^ m.w[2], 1);
    const uint32_t d2 = rol32(d.w[2] ^ m.w[3], 1);
    const uint32_t d3 = rol32(d.w[3] ^ d0, 1);
    return V4{{d0, d1, d2, d3}};
}

/* Scalar references for the FIPS vectors. */
void sha256_ref(const uint8_t *data, size_t len, uint32_t out[8])
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

    /* One 512-bit block (the FIPS vector's message is shorter than 56 bytes). */
    uint8_t block[64] = {};
    std::memcpy(block, data, len);
    block[len] = 0x80;
    const uint64_t bits = static_cast<uint64_t>(len) * 8;
    for (int i = 0; i < 8; ++i) {
        block[63 - i] = static_cast<uint8_t>(bits >> (8 * i));
    }

    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[4 * i]) << 24) |
               (static_cast<uint32_t>(block[4 * i + 1]) << 16) |
               (static_cast<uint32_t>(block[4 * i + 2]) << 8) | block[4 * i + 3];
    }
    for (int i = 16; i < 64; ++i) {
        w[i] = s256_1(w[i - 2]) + w[i - 7] + s256_0(w[i - 15]) + w[i - 16];
    }

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t t1 = hh + bsig1(e) + cho(e, f, g) + k[i] + w[i];
        const uint32_t t2 = bsig0(a) + maj(a, b, c);
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
    std::memcpy(out, h, sizeof(h));
}

void sha1_ref(const uint8_t *data, size_t len, uint32_t out[5])
{
    uint32_t h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    uint8_t block[64] = {};
    std::memcpy(block, data, len);
    block[len] = 0x80;
    const uint64_t bits = static_cast<uint64_t>(len) * 8;
    for (int i = 0; i < 8; ++i) {
        block[63 - i] = static_cast<uint8_t>(bits >> (8 * i));
    }
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[4 * i]) << 24) |
               (static_cast<uint32_t>(block[4 * i + 1]) << 16) |
               (static_cast<uint32_t>(block[4 * i + 2]) << 8) | block[4 * i + 3];
    }
    for (int i = 16; i < 80; ++i) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20) {
            f = cho(b, c, d);
            k = 0x5a827999;
        } else if (i < 40) {
            f = par(b, c, d);
            k = 0x6ed9eba1;
        } else if (i < 60) {
            f = maj(b, c, d);
            k = 0x8f1bbcdc;
        } else {
            f = par(b, c, d);
            k = 0xca62c1d6;
        }
        const uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = ror32(b, 2);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    std::memcpy(out, h, sizeof(h));
}

/* ------------------------------------------------------------------ */
/* 1. Decode. */

void test_decode_family()
{
    struct Case {
        uint32_t word;
        uint8_t vec_op;
        uint8_t operands;
        const char *name;
    };
    const Case cases[] = {
        {kSha256su0, 0, 2, "sha256su0"}, {kSha256su1, 1, 3, "sha256su1"},
        {kSha256h, 2, 3, "sha256h"},     {kSha256h2, 3, 3, "sha256h2"},
        {kSha1c, 4, 3, "sha1c"},         {kSha1p, 5, 3, "sha1p"},
        {kSha1m, 6, 3, "sha1m"},         {kSha1h, 7, 2, "sha1h"},
        {kSha1su0, 8, 3, "sha1su0"},     {kSha1su1, 9, 2, "sha1su1"},
    };
    for (const Case &c : cases) {
        const Insn insn = decode(kIbootPc, c.word);
        CHECK(!insn.unsupported);
        CHECK(insn.opcode == Opcode::kVecCrypto);
        CHECK(insn.vec_op == c.vec_op);
        CHECK(insn.operand_count == c.operands);
        for (unsigned i = 0; i < insn.operand_count; ++i) {
            CHECK(op(insn, i).kind == OperandKind::kVec);
            CHECK(op(insn, i).vec_width != 0);
        }
        /* Four 32-bit lanes are the message half of every form. */
        CHECK(insn.access_width == 4 && insn.access_count == 4);
        CHECK(!insn.vec_upper);
        (void)c.name;
    }

    /* Register numbers survive the decode. */
    const Insn su0 = decode(kIbootPc, kSha256su0);
    CHECK(op(su0, 0).vec == 0 && op(su0, 1).vec == 1);
    const Insn su1 = decode(kIbootPc, kSha256su1);
    CHECK(op(su1, 0).vec == 0 && op(su1, 1).vec == 1 && op(su1, 2).vec == 2);
}

/* ------------------------------------------------------------------ */
/* 2. Per-instruction semantics, including lane preservation. */

void test_sha256_schedule()
{
    Machine m;
    const V4 d{{0x11111111, 0x22222222, 0x33333333, 0x44444444}};
    const V4 n{{0x55555555, 0x66666666, 0x77777777, 0x88888888}};
    const V4 msg{{0xaaaa0001, 0xbbbb0002, 0xcccc0003, 0xdddd0004}};

    m.set_vec(0, d.w);
    m.set_vec(1, n.w);
    m.set_vec(2, msg.w);
    CHECK(m.exec(kCode, encode2(kSha256su0, 0, 1)));
    uint32_t got[4];
    m.get_vec(0, got);
    const V4 want = ref_sha256su0(d, n);
    CHECK(std::memcmp(got, want.w, sizeof(got)) == 0);
    /* sha256su0 only touches Vd. */
    m.get_vec(1, got);
    CHECK(std::memcmp(got, n.w, sizeof(got)) == 0);

    m.set_vec(0, d.w);
    m.set_vec(1, n.w);
    m.set_vec(2, msg.w);
    CHECK(m.exec(kCode, encode(kSha256su1, 0, 1, 2)));
    m.get_vec(0, got);
    const V4 want1 = ref_sha256su1(d, n, msg);
    CHECK(std::memcmp(got, want1.w, sizeof(got)) == 0);
    m.get_vec(2, got);
    CHECK(std::memcmp(got, msg.w, sizeof(got)) == 0);
}

void test_sha256_round()
{
    Machine m;
    const V4 abcd{{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a}};
    const V4 efgh{{0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}};
    const V4 msg{{0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5}};

    m.set_vec(0, abcd.w); /* q0 = A..D, written */
    m.set_vec(1, efgh.w); /* q1 = E..H, read   */
    m.set_vec(2, msg.w);
    CHECK(m.exec(kCode, encode(kSha256h, 0, 1, 2)));
    uint32_t got[4];
    m.get_vec(0, got);
    const V4 want = ref_sha256h(abcd, efgh, msg);
    CHECK(std::memcmp(got, want.w, sizeof(got)) == 0);
    m.get_vec(1, got); /* sha256h never writes Vn */
    CHECK(std::memcmp(got, efgh.w, sizeof(got)) == 0);

    /* sha256h2 updates E..H from the saved pre-round A..D. */
    m.set_vec(0, efgh.w); /* q0 now E..H, written */
    m.set_vec(1, abcd.w); /* q1 = saved A..D, read */
    m.set_vec(2, msg.w);
    CHECK(m.exec(kCode, encode(kSha256h2, 0, 1, 2)));
    m.get_vec(0, got);
    const V4 want2 = ref_sha256h2(efgh, abcd, msg);
    CHECK(std::memcmp(got, want2.w, sizeof(got)) == 0);
}

void test_sha1_ops()
{
    Machine m;
    uint32_t got[4];
    const V4 d{{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}};
    const uint32_t e = 0xc3d2e1f0;
    const V4 msg{{0x61626380, 0x00000000, 0x00000000, 0x00000000}};

    struct Ch {
        uint32_t word;
        uint32_t (*fn)(uint32_t, uint32_t, uint32_t);
    };
    const Ch chs[] = {
        {encode(kSha1c, 0, 1, 2), cho},
        {encode(kSha1p, 0, 1, 2), par},
        {encode(kSha1m, 0, 1, 2), maj},
    };
    for (const Ch &c : chs) {
        m.set_vec(0, d.w);
        m.set_vec(1, V4{{e, 0, 0, 0}}.w); /* s1 carries E in lane 0 only */
        m.set_vec(2, msg.w);
        CHECK(m.exec(kCode, c.word));
        m.get_vec(0, got);
        const V4 want = ref_sha1_3reg(d, e, msg, c.fn);
        CHECK(std::memcmp(got, want.w, sizeof(got)) == 0);
    }

    /* sha1h: Sd = ROR(Sn, 2). */
    m.set_vec(1, V4{{0x12345678, 0xaaaaaaaa, 0xbbbbbbbb, 0xcccccccc}}.w);
    m.regs.v[0].lo = 0xdeadbeefdeadbeefULL;
    m.regs.v[0].hi = 0xdeadbeefdeadbeefULL;
    const V4 hsrc{{0x12345678, 0xaaaaaaaa, 0xbbbbbbbb, 0xcccccccc}};
    CHECK(m.exec(kCode, encode2(kSha1h, 0, 1)));
    m.get_vec(0, got);
    const V4 hwant = ref_sha1h(hsrc);
    CHECK(std::memcmp(got, hwant.w, sizeof(got)) == 0);

    /* sha1su0 / sha1su1 schedule forms. */
    const V4 n{{0x11111111, 0x22222222, 0x33333333, 0x44444444}};
    m.set_vec(0, d.w);
    m.set_vec(1, n.w);
    m.set_vec(2, msg.w);
    CHECK(m.exec(kCode, encode(kSha1su0, 0, 1, 2)));
    m.get_vec(0, got);
    const V4 want0 = ref_sha1su0(d, n, msg);
    CHECK(std::memcmp(got, want0.w, sizeof(got)) == 0);

    m.set_vec(0, d.w);
    m.set_vec(1, msg.w);
    CHECK(m.exec(kCode, encode2(kSha1su1, 0, 1)));
    m.get_vec(0, got);
    const V4 want1 = ref_sha1su1(d, msg);
    CHECK(std::memcmp(got, want1.w, sizeof(got)) == 0);
}

/* ------------------------------------------------------------------ */
/* 3. FIPS 180-4: whole compressions driven through the instructions. */

void test_fips_sha256()
{
    static const uint8_t message[] = {'a', 'b', 'c'};
    constexpr int kGroups = 16;

    /* Message schedule: W[0..15] as four-word groups in v4..v19, then each later
     * group is built by the two update instructions (the kernel's layout). */
    uint8_t block[64] = {};
    std::memcpy(block, message, sizeof(message));
    block[3] = 0x80;
    block[62] = 0;
    block[63] = 24;
    /* Scalar schedule: seeds groups 0..3 (the raw message) and gives the
     * expected value of every computed group. */
    uint32_t W[64];
    for (int i = 0; i < 16; ++i) {
        W[i] = (static_cast<uint32_t>(block[4 * i]) << 24) |
               (static_cast<uint32_t>(block[4 * i + 1]) << 16) |
               (static_cast<uint32_t>(block[4 * i + 2]) << 8) | block[4 * i + 3];
    }
    for (int i = 16; i < 64; ++i) {
        W[i] = s256_1(W[i - 2]) + W[i - 7] + s256_0(W[i - 15]) + W[i - 16];
    }
    V4 wv[kGroups];
    for (int i = 0; i < 4; ++i) {
        for (int l = 0; l < 4; ++l) {
            wv[i].w[l] = W[4 * i + l];
        }
    }

    Machine m;
    const uint32_t abcd[4] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a};
    const uint32_t efgh[4] = {0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const V4 q0{{abcd[0], abcd[1], abcd[2], abcd[3]}};
    const V4 q1{{efgh[0], efgh[1], efgh[2], efgh[3]}};
    (void)q0;
    (void)q1;

    for (int i = 0; i < kGroups; ++i) {
        m.set_vec(4 + i, wv[i].w);
    }

    /* Groups 4..15 are produced by sha256su0/sha256su1 from the four previous
     * groups (the kernel layout: Vd = group i, Vn = group i+1, then i+2, i+3). */
    for (int g = 4; g < kGroups; ++g) {
        const V4 d = wv[g - 4];
        const V4 n = wv[g - 3];
        const V4 n2 = wv[g - 2];
        const V4 mm = wv[g - 1];
        m.set_vec(4 + g, d.w);
        CHECK(m.exec(kCode, encode2(kSha256su0, 4 + g, 4 + (g - 3))));
        CHECK(m.exec(kCode, encode(kSha256su1, 4 + g, 4 + (g - 2), 4 + (g - 1))));
        uint32_t got[4];
        m.get_vec(4 + g, got);
        const V4 want = ref_sha256su1(ref_sha256su0(d, n), n2, mm);
        CHECK(std::memcmp(got, want.w, sizeof(got)) == 0);
        /* The instruction chain also has to reproduce the scalar recurrence. */
        const V4 scalar{{W[4 * g], W[4 * g + 1], W[4 * g + 2], W[4 * g + 3]}};
        CHECK(std::memcmp(got, scalar.w, sizeof(got)) == 0);
        wv[g] = scalar;
    }

    static const uint32_t rc[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};

    V4 a = q0, b = q1;
    for (int g = 0; g < kGroups; ++g) {
        uint32_t msg[4];
        uint32_t got[4];
        m.get_vec(4 + g, msg);
        for (int l = 0; l < 4; ++l) {
            msg[l] += rc[4 * g + l];
        }
        m.set_vec(0, a.w);
        m.set_vec(1, b.w);
        m.set_vec(2, msg);
        /* sha256h updates A..D; sha256h2 rotates E..H from the saved A..D. */
        m.set_vec(3, a.w);
        CHECK(m.exec(kCode, encode(kSha256h, 0, 1, 2)));
        CHECK(m.exec(kCode, encode(kSha256h2, 1, 3, 2)));
        m.get_vec(0, got);
        a = V4{{got[0], got[1], got[2], got[3]}};
        m.get_vec(1, got);
        b = V4{{got[0], got[1], got[2], got[3]}};
    }

    const uint32_t digest[8] = {a.w[0] + abcd[0], a.w[1] + abcd[1], a.w[2] + abcd[2],
                                a.w[3] + abcd[3], b.w[0] + efgh[0], b.w[1] + efgh[1],
                                b.w[2] + efgh[2], b.w[3] + efgh[3]};
    static const uint32_t kExpected[8] = {0xba7816bf, 0x8f01cfea, 0x414140de, 0x5dae2223,
                                          0xb00361a3, 0x96177a9c, 0xb410ff61, 0xf20015ad};
    CHECK(std::memcmp(digest, kExpected, sizeof(digest)) == 0);

    /* Cross-check the reference implementation itself. */
    uint32_t ref[8];
    sha256_ref(message, sizeof(message), ref);
    CHECK(std::memcmp(ref, kExpected, sizeof(ref)) == 0);
}

void test_fips_sha1()
{
    static const uint8_t message[] = {'a', 'b', 'c'};
    constexpr int kGroups = 20;

    uint8_t block[64] = {};
    std::memcpy(block, message, sizeof(message));
    block[3] = 0x80;
    block[63] = 24;
    /* Scalar schedule: the round instructions below are what this test drives;
     * the schedule forms have their own per-instruction checks. */
    uint32_t W[80];
    for (int i = 0; i < 16; ++i) {
        W[i] = (static_cast<uint32_t>(block[4 * i]) << 24) |
               (static_cast<uint32_t>(block[4 * i + 1]) << 16) |
               (static_cast<uint32_t>(block[4 * i + 2]) << 8) | block[4 * i + 3];
    }
    for (int i = 16; i < 80; ++i) {
        W[i] = rol32(W[i - 3] ^ W[i - 8] ^ W[i - 14] ^ W[i - 16], 1);
    }
    V4 wv[kGroups];
    for (int g = 0; g < kGroups; ++g) {
        for (int l = 0; l < 4; ++l) {
            wv[g].w[l] = W[4 * g + l];
        }
    }

    Machine m;
    const uint32_t init[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    const uint32_t init_e = 0xc3d2e1f0;
    V4 q{{init[0], init[1], init[2], init[3]}};
    uint32_t e = init_e;

    for (int g = 0; g < kGroups; ++g) {
        uint32_t msg[4] = {wv[g].w[0], wv[g].w[1], wv[g].w[2], wv[g].w[3]};
        uint32_t k;
        if (g < 5) {
            k = 0x5a827999;
        } else if (g < 10) {
            k = 0x6ed9eba1;
        } else if (g < 15) {
            k = 0x8f1bbcdc;
        } else {
            k = 0xca62c1d6;
        }
        for (int l = 0; l < 4; ++l) {
            msg[l] += k;
        }

        /* sha1h reads the current A..D and becomes the E input of the next group. */
        m.set_vec(0, q.w);
        CHECK(m.exec(kCode, encode2(kSha1h, 10, 0)));
        uint32_t hh[4];
        m.get_vec(10, hh);

        m.set_vec(0, q.w);
        m.set_vec(1, V4{{e, 0, 0, 0}}.w); /* Sn carries E in lane 0 */
        m.set_vec(2, msg);
        const uint32_t op_word = g < 5 ? kSha1c : (g < 10 || g >= 15) ? kSha1p : kSha1m;
        CHECK(m.exec(kCode, encode(op_word, 0, 1, 2)));
        uint32_t got[4];
        m.get_vec(0, got);
        q = V4{{got[0], got[1], got[2], got[3]}};
        e = hh[0];
    }

    const uint32_t digest[5] = {q.w[0] + init[0], q.w[1] + init[1], q.w[2] + init[2],
                                q.w[3] + init[3], e + init_e};
    static const uint32_t kExpected[5] = {0xa9993e36, 0x4706816a, 0xba3e2571, 0x7850c26c,
                                          0x9cd0d89d};
    CHECK(std::memcmp(digest, kExpected, sizeof(digest)) == 0);

    uint32_t ref[5];
    sha1_ref(message, sizeof(message), ref);
    CHECK(std::memcmp(ref, kExpected, sizeof(ref)) == 0);
}

/* ------------------------------------------------------------------ */
/* 4. Replay of the word that stopped the bring-up. */

void test_iboot_replay()
{
    Machine m;
    const V4 d{{0xa0000000, 0xa0000001, 0xa0000002, 0xa0000003}};
    const V4 n{{0xb0000000, 0xb0000001, 0xb0000002, 0xb0000003}};
    m.set_vec(0, d.w);
    m.set_vec(1, n.w);
    CHECK(m.exec(kIbootPc, kSha256su0));
    uint32_t got[4];
    m.get_vec(0, got);
    const V4 want = ref_sha256su0(d, n);
    CHECK(std::memcmp(got, want.w, sizeof(got)) == 0);
    const Insn insn = decode(kIbootPc, kSha256su0);
    CHECK(insn.opcode == Opcode::kVecCrypto);
    CHECK(insn.vec_op == 0);
}

/* ------------------------------------------------------------------ */
/* 5. JIT parity through the C ABI (one schedule instruction). */

uint64_t jread(void *, uint64_t, unsigned) { return 0; }
void jwrite(void *, uint64_t, uint64_t, unsigned) {}
void jhalt(void *, xlt_cpu_regs *regs) { regs->halted = 1; }
void jfatal(void *, const char *, int) { std::abort(); }

void test_jit_crypto()
{
    static uint8_t *g_ram = nullptr;
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr) {
        std::abort();
    }
    const uint32_t hlt = 0xd45e0000u; /* hlt #0xf000: semihosting hook halts */
    /* Fresh code page: JIT blocks are cached by PC, and the shared Machine
     * above has already executed other instructions at kCode. */
    const uint64_t kJitCode = kRamBase + 0x3000;
    std::memcpy(g_ram + (kJitCode - kRamBase), &kSha256su0, 4);
    std::memcpy(g_ram + (kJitCode - kRamBase) + 4, &hlt, 4);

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

    const V4 d{{0x11111111, 0x22222222, 0x33333333, 0x44444444}};
    const V4 n{{0x55555555, 0x66666666, 0x77777777, 0x88888888}};
    xlt_cpu_regs regs{};
    regs.pc = kJitCode;
    regs.v[0].lo = static_cast<uint64_t>(d.w[0]) | (static_cast<uint64_t>(d.w[1]) << 32);
    regs.v[0].hi = static_cast<uint64_t>(d.w[2]) | (static_cast<uint64_t>(d.w[3]) << 32);
    regs.v[1].lo = static_cast<uint64_t>(n.w[0]) | (static_cast<uint64_t>(n.w[1]) << 32);
    regs.v[1].hi = static_cast<uint64_t>(n.w[2]) | (static_cast<uint64_t>(n.w[3]) << 32);
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);

    int reason = -1;
    CHECK(xlt_engine_run_vcpu(engine, 0, 1000, &reason, buf, sizeof(buf)) == 0);
    CHECK(reason == 0);
    CHECK(regs.halted != 0);
    const V4 want = ref_sha256su0(d, n);
    const uint32_t got[4] = {static_cast<uint32_t>(regs.v[0].lo),
                             static_cast<uint32_t>(regs.v[0].lo >> 32),
                             static_cast<uint32_t>(regs.v[0].hi),
                             static_cast<uint32_t>(regs.v[0].hi >> 32)};
    CHECK(std::memcmp(got, want.w, sizeof(got)) == 0);

    xlt_engine_destroy(engine);
    std::free(g_ram);
    g_ram = nullptr;
}

/* 6. Regression: a hot JIT loop containing 64 crypto instructions must not
 * grow the host thread stack per iteration (non-entry CreateAlloca in lift.cpp
 * previously overflowed the 8 MiB pthread stack with SIGSEGV inside xlt_vec_crypto). */
void test_jit_crypto_loop_no_stack_overflow()
{
    uint8_t *ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (ram == nullptr)
        std::abort();
    const uint64_t kLoopCode = kRamBase + 0x4000;
    uint32_t *p = reinterpret_cast<uint32_t *>(ram + (kLoopCode - kRamBase));
    constexpr int kOpsPerIter = 64;
    for (int i = 0; i < kOpsPerIter; ++i)
        *p++ = kSha256su0; /* sha256su0 v0.4s, v1.4s */
    *p++ = 0xf1000400u; /* subs x0, x0, #1 */
    /* b.ne -(kOpsPerIter + 1) instructions */
    const uint32_t imm19 = static_cast<uint32_t>(-(kOpsPerIter + 1)) & 0x7ffffu;
    *p++ = 0x54000001u | (imm19 << 5);
    *p++ = 0xd45e0000u; /* hlt #0xf000 */

    xlt_host_ops ops{};
    ops.ram = ram;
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

    const V4 d0{{0x11111111, 0x22222222, 0x33333333, 0x44444444}};
    const V4 n0{{0x55555555, 0x66666666, 0x77777777, 0x88888888}};
    constexpr uint64_t kIters = 5000;
    xlt_cpu_regs regs{};
    regs.pc = kLoopCode;
    regs.x[0] = kIters;
    regs.v[0].lo = static_cast<uint64_t>(d0.w[0]) | (static_cast<uint64_t>(d0.w[1]) << 32);
    regs.v[0].hi = static_cast<uint64_t>(d0.w[2]) | (static_cast<uint64_t>(d0.w[3]) << 32);
    regs.v[1].lo = static_cast<uint64_t>(n0.w[0]) | (static_cast<uint64_t>(n0.w[1]) << 32);
    regs.v[1].hi = static_cast<uint64_t>(n0.w[2]) | (static_cast<uint64_t>(n0.w[3]) << 32);
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);

    int reason = -1;
    for (int s = 0; s < 64 && regs.halted == 0; ++s) {
        CHECK(xlt_engine_run_vcpu(engine, 0, 1000000, &reason, buf, sizeof(buf)) == 0);
    }
    CHECK(regs.halted != 0);
    CHECK(regs.x[0] == 0);
    V4 want = d0;
    for (uint64_t i = 0; i < kIters * kOpsPerIter; ++i)
        want = ref_sha256su0(want, n0);
    const uint32_t got[4] = {static_cast<uint32_t>(regs.v[0].lo),
                             static_cast<uint32_t>(regs.v[0].lo >> 32),
                             static_cast<uint32_t>(regs.v[0].hi),
                             static_cast<uint32_t>(regs.v[0].hi >> 32)};
    CHECK(std::memcmp(got, want.w, sizeof(got)) == 0);

    xlt_engine_destroy(engine);
    std::free(ram);
}

} // namespace

int main()
{
    test_decode_family();
    test_sha256_schedule();
    test_sha256_round();
    test_sha1_ops();
    test_fips_sha256();
    test_fips_sha1();
    test_iboot_replay();
    test_jit_crypto();
    test_jit_crypto_loop_no_stack_overflow();

    std::fprintf(stderr, "p2_crypto_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
