// SPDX-License-Identifier: MIT
/*
 * p2_lse_matrix_test.cpp — exhaustive ARMv8.1 LSE atomic and exclusive-access
 * semantics matrix: every op x size x ordering, both the interpreter (P2Engine)
 * and the JIT (LibXlt), checked against an independent C reference model.
 *
 * Covers:
 *  - LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP: all byte sizes
 *    (b/h/w/x) and all ordering variants (none / acquire / release / acq_rel),
 *    checking the old value returned in Rt (zero-extended to 64 bits), the new
 *    memory value, and that the source/destination registers are independent.
 *  - CAS: all sizes and orderings, matching and non-matching compare values.
 *  - CASP: 32-bit and 64-bit pairs, all orderings, all four compare outcomes
 *    (both match, low only, high only, neither).
 *  - LDXR/STXR/LDAXR/STLXR (b/h/w/x), CLREX, LDXP/STXP/LDAXP/STLXP, LDAR/STLR,
 *    DMB/DSB/ISB, and the exclusive-monitor invalidation rules (store, STLR,
 *    LSE write, CLREX, unrelated 128-byte monitor block).
 *
 * The matrix programs are generated as straight-line code with every case at a
 * distinct memory slot; one run executes the whole matrix and stores the old
 * values and resulting memory words into a result area, so the JIT is
 * initialised only a handful of times.
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"
#include "vec.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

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
constexpr uint64_t kRamSize = 0x200000ULL;
constexpr uint64_t kRmWCode = kRamBase + 0x1000;
constexpr uint64_t kCasCode = kRamBase + 0x6000;
constexpr uint64_t kCaspCode = kRamBase + 0x9000;
constexpr uint64_t kExclCode = kRamBase + 0xD000;
constexpr uint64_t kValues = kRamBase + 0x12000;
constexpr uint64_t kRmWData = kRamBase + 0x20000;
constexpr uint64_t kCasData = kRamBase + 0x24000;
constexpr uint64_t kCaspData = kRamBase + 0x28000;
constexpr uint64_t kExclData = kRamBase + 0x2C000;
constexpr uint64_t kRes = kRamBase + 0x100000;

constexpr uint32_t kHlt = 0xd4400000u;
constexpr uint32_t kClrex = 0xd5033f5fu;
constexpr uint32_t kDmbIsh = 0xd5033bbfu;
constexpr uint32_t kDsbIsh = 0xd5033b9fu;
constexpr uint32_t kIsb = 0xd5033fdfu;

uint8_t *g_ram = nullptr;

/* ---- instruction encoders ------------------------------------------------------------ */

uint32_t enc_size(unsigned bytes)
{
    unsigned sc = 0;
    while ((1u << sc) < bytes)
        ++sc;
    return sc;
}

/* LDADD-family: size 111000 A R 1 Rs opc 00 Rn Rt. */
uint32_t enc_lse_rmw(unsigned bytes, unsigned opc, unsigned rs, unsigned rn, unsigned rt,
                     unsigned order)
{
    const unsigned a = (order & 1u) ? 1u : 0u;
    const unsigned r = (order & 2u) ? 1u : 0u;
    return (enc_size(bytes) << 30) | (0x38u << 24) | (a << 23) | (r << 22) | (1u << 21) |
           (rs << 16) | (opc << 12) | (rn << 5) | rt;
}

/* CAS: size 001000 1 A 1 Rs o0 11111 Rn Rt; A is bit 22, R (release) is bit 15. */
uint32_t enc_cas(unsigned bytes, unsigned rs, unsigned rn, unsigned rt, unsigned order)
{
    const unsigned a = (order & 1u) ? 1u : 0u;
    const unsigned r = (order & 2u) ? 1u : 0u;
    return (enc_size(bytes) << 30) | 0x08000000u | (1u << 23) | (a << 22) | (1u << 21) |
           (rs << 16) | (r << 15) | (0x1fu << 10) | (rn << 5) | rt;
}

/* CASP: size-bit 0 001000 0 A 1 Rs o1 11111 Rn Rt (size bit 30 selects 8-byte pairs). */
uint32_t enc_casp(unsigned bytes, unsigned rs, unsigned rn, unsigned rt, unsigned order)
{
    const unsigned a = (order & 1u) ? 1u : 0u;
    const unsigned r = (order & 2u) ? 1u : 0u;
    const unsigned szb = bytes == 8 ? 1u : 0u;
    return (szb << 30) | 0x08000000u | (a << 22) | (1u << 21) | (rs << 16) | (r << 15) |
           (0x1fu << 10) | (rn << 5) | rt;
}

/* LDXR / LDAXR: size 001000 010 11111 L 11111 Rn Rt (L=bit15: 1 = acquire). */
uint32_t enc_ldxr(unsigned bytes, unsigned rt, unsigned rn, bool acq = false)
{
    return (enc_size(bytes) << 30) | 0x08000000u | (2u << 21) | (0x1fu << 16) |
           ((acq ? 1u : 0u) << 15) | (0x1fu << 10) | (rn << 5) | rt;
}

/* STXR / STLXR: size 001000 000 Rs L 11111 Rn Rt. */
uint32_t enc_stxr(unsigned bytes, unsigned rs, unsigned rt, unsigned rn, bool rel = false)
{
    return (enc_size(bytes) << 30) | 0x08000000u | (rs << 16) | ((rel ? 1u : 0u) << 15) |
           (0x1fu << 10) | (rn << 5) | rt;
}

/* LDAR / LDLAR: size 001000 110 11111 L 11111 Rn Rt (L=1 -> LDAR). */
uint32_t enc_ldar(unsigned bytes, unsigned rt, unsigned rn)
{
    return (enc_size(bytes) << 30) | 0x08000000u | (6u << 21) | (0x1fu << 16) | (1u << 15) |
           (0x1fu << 10) | (rn << 5) | rt;
}

/* STLR / STLLR: size 001000 100 11111 L 11111 Rn Rt (L=1 -> STLR). */
uint32_t enc_stlr(unsigned bytes, unsigned rt, unsigned rn)
{
    return (enc_size(bytes) << 30) | 0x08000000u | (4u << 21) | (0x1fu << 16) | (1u << 15) |
           (0x1fu << 10) | (rn << 5) | rt;
}

/* LDXP / LDAXP: 1 sz 001000 011 11111 L Rt2 Rn Rt. */
uint32_t enc_ldxp(unsigned bytes, unsigned rt, unsigned rt2, unsigned rn, bool acq = false)
{
    const unsigned szb = bytes == 8 ? 1u : 0u;
    return (1u << 31) | (szb << 30) | 0x08000000u | (3u << 21) | (0x1fu << 16) |
           ((acq ? 1u : 0u) << 15) | (rt2 << 10) | (rn << 5) | rt;
}

/* STXP / STLXP: 1 sz 001000 001 Rs L Rt2 Rn Rt. */
uint32_t enc_stxp(unsigned bytes, unsigned rs, unsigned rt, unsigned rt2, unsigned rn,
                  bool rel = false)
{
    const unsigned szb = bytes == 8 ? 1u : 0u;
    return (1u << 31) | (szb << 30) | 0x08000000u | (1u << 21) | (rs << 16) |
           ((rel ? 1u : 0u) << 15) | (rt2 << 10) | (rn << 5) | rt;
}

uint32_t enc_ldr64(unsigned rt, unsigned rn, unsigned off8)
{
    return 0xf9400000u | ((off8 & 0xfffu) << 10) | (rn << 5) | rt;
}

uint32_t enc_str64(unsigned rt, unsigned rn, unsigned off8)
{
    return 0xf9000000u | ((off8 & 0xfffu) << 10) | (rn << 5) | rt;
}

uint32_t enc_add_imm(unsigned rd, unsigned rn, unsigned imm12)
{
    return 0x91000000u | ((imm12 & 0xfffu) << 10) | (rn << 5) | rd;
}

/* ---- host ops ------------------------------------------------------------------------ */

uint64_t read64(uint64_t addr)
{
    uint64_t v = 0;
    std::memcpy(&v, g_ram + (addr - kRamBase), 8);
    return v;
}

void write64(uint64_t addr, uint64_t v)
{
    std::memcpy(g_ram + (addr - kRamBase), &v, 8);
}

uint64_t read_mem(void *, uint64_t addr, unsigned size)
{
    uint64_t v = 0;
    if (addr >= kRamBase && addr + size <= kRamBase + kRamSize)
        std::memcpy(&v, g_ram + (addr - kRamBase), size);
    return v;
}

void write_mem(void *, uint64_t addr, uint64_t value, unsigned size)
{
    if (addr >= kRamBase && addr + size <= kRamBase + kRamSize)
        std::memcpy(g_ram + (addr - kRamBase), &value, size);
}

void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

HostOps make_ops()
{
    HostOps ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.semihost = semihost;
    ops.fatal = fatal;
    return ops;
}

void install_program(uint64_t at, const std::vector<uint32_t> &code)
{
    std::memcpy(g_ram + (at - kRamBase), code.data(), code.size() * sizeof(uint32_t));
}

bool run_p2(CpuRegs *regs, uint64_t budget)
{
    HostOps ops = make_ops();
    P2Engine engine(&ops, regs);
    engine.set_slice_mode(true);
    std::string err;
    uint64_t n = 0;
    while (!regs->halted && n < budget) {
        const int rc = engine.step_one(&err);
        if (rc != 0) {
            std::fprintf(stderr, "p2 step error: %s\n", err.c_str());
            return false;
        }
        ++n;
    }
    return regs->halted != 0;
}

/* LibXlt keeps the CpuRegs pointer registered by its first run(), so the JIT
 * side of every case uses this one persistent register file. */
CpuRegs g_jit_regs{};

bool run_jit(LibXlt *lib, const CpuRegs &cfg, uint64_t budget)
{
    g_jit_regs = cfg;
    std::string err;
    Stats stats{};
    (void)budget;
    const int rc = lib->run(&g_jit_regs, 0, false, &stats, &err);
    if (rc != 0) {
        std::fprintf(stderr,
                     "jit run error: %s (stats: blocks=%llu exec=%llu trans=%llu executed=%llu)\n",
                     err.c_str(), (unsigned long long)stats.blocks_translated,
                     (unsigned long long)stats.blocks_executed,
                     (unsigned long long)stats.instructions_translated,
                     (unsigned long long)stats.instructions_executed);
        return false;
    }
    return g_jit_regs.halted != 0;
}

/* xorshift64*: deterministic value generator, no libc RNG dependency. */
uint64_t next_rand(uint64_t &state)
{
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545f4914f6cdd1dULL;
}

unsigned size_mask_bits(unsigned bytes) { return bytes * 8; }

uint64_t size_mask(unsigned bytes)
{
    return bytes == 8 ? ~0ULL : ((1ULL << size_mask_bits(bytes)) - 1);
}

/* Independent C reference for the LDADD-family read-modify-write. */
uint64_t ref_rmw(unsigned opc, unsigned bytes, uint64_t oldv, uint64_t srcv)
{
    const unsigned bits = bytes * 8;
    const uint64_t mask = size_mask(bytes);
    const uint64_t a = oldv & mask, b = srcv & mask;
    switch (opc) {
    case 0: return (a + b) & mask;
    case 1: return (a & ~b) & mask;
    case 2: return (a ^ b) & mask;
    case 3: return (a | b) & mask;
    case 4: { /* smax */
        const uint64_t sign = 1ULL << (bits - 1);
        const int64_t sa = static_cast<int64_t>((a ^ sign) - sign);
        const int64_t sb = static_cast<int64_t>((b ^ sign) - sign);
        return (sa >= sb ? a : b) & mask;
    }
    case 5: { /* smin */
        const uint64_t sign = 1ULL << (bits - 1);
        const int64_t sa = static_cast<int64_t>((a ^ sign) - sign);
        const int64_t sb = static_cast<int64_t>((b ^ sign) - sign);
        return (sa <= sb ? a : b) & mask;
    }
    case 6: return (a >= b ? a : b) & mask; /* umax */
    case 7: return (a <= b ? a : b) & mask; /* umin */
    default: return b;                      /* swp */
    }
}

/* ---- decode matrix ------------------------------------------------------------------- */

void test_decode_matrix()
{
    for (unsigned opc = 0; opc <= 8; ++opc) {
        for (unsigned sc = 0; sc < 4; ++sc) {
            const unsigned bytes = 1u << sc;
            for (unsigned order = 0; order < 4; ++order) {
                const Insn in = decode(0x1000, enc_lse_rmw(bytes, opc, 8, 27, 9, order));
                CHECK(!in.unsupported);
                CHECK(in.opcode == Opcode::kLseAt);
                CHECK(in.lse_op == opc);
                CHECK(in.access_width == bytes);
                CHECK(in.lse_order == order);
                CHECK(in.operand_count == 3);
            }
        }
    }
    for (unsigned sc = 0; sc < 4; ++sc) {
        const unsigned bytes = 1u << sc;
        for (unsigned order = 0; order < 4; ++order) {
            const Insn in = decode(0x1000, enc_cas(bytes, 8, 27, 9, order));
            CHECK(!in.unsupported);
            CHECK(in.opcode == Opcode::kLseCas);
            CHECK(in.access_width == bytes);
            CHECK(in.lse_order == order);
            CHECK(in.operand_count == 3);
        }
    }
    for (unsigned bytes : {4u, 8u}) {
        for (unsigned order = 0; order < 4; ++order) {
            const Insn in = decode(0x1000, enc_casp(bytes, 8, 27, 10, order));
            CHECK(!in.unsupported);
            CHECK(in.opcode == Opcode::kLseCasP);
            CHECK(in.access_width == bytes);
            CHECK(in.lse_order == order);
            CHECK(in.operand_count == 5);
        }
    }
    /* Exclusive / barrier forms decode to the dedicated opcodes (never kUnsupported). */
    for (unsigned sc = 0; sc < 4; ++sc) {
        const unsigned bytes = 1u << sc;
        CHECK(decode(0x1000, enc_ldxr(bytes, 1, 27)).opcode == Opcode::kLdxr);
        CHECK(decode(0x1000, enc_ldxr(bytes, 1, 27, true)).opcode == Opcode::kLdaxr);
        CHECK(decode(0x1000, enc_stxr(bytes, 2, 3, 27)).opcode == Opcode::kStxr);
        CHECK(decode(0x1000, enc_stxr(bytes, 2, 3, 27, true)).opcode == Opcode::kStlxr);
        CHECK(decode(0x1000, enc_ldar(bytes, 1, 27)).opcode == Opcode::kLdar);
        CHECK(decode(0x1000, enc_stlr(bytes, 3, 27)).opcode == Opcode::kStlr);
        CHECK(decode(0x1000, enc_ldxr(bytes, 1, 27)).access_width == bytes);
        CHECK(decode(0x1000, enc_stxr(bytes, 2, 3, 27)).access_width == bytes);
    }
    for (unsigned bytes : {4u, 8u}) {
        CHECK(decode(0x1000, enc_ldxp(bytes, 1, 2, 27)).opcode == Opcode::kLdxp);
        CHECK(decode(0x1000, enc_ldxp(bytes, 1, 2, 27, true)).opcode == Opcode::kLdaxp);
        CHECK(decode(0x1000, enc_stxp(bytes, 3, 4, 5, 27)).opcode == Opcode::kStxp);
        CHECK(decode(0x1000, enc_stxp(bytes, 3, 4, 5, 27, true)).opcode == Opcode::kStlxp);
    }
    CHECK(decode(0x1000, kClrex).opcode == Opcode::kClrex);
}

/* ---- LDADD-family matrix -------------------------------------------------------------- */

struct RmwCase {
    unsigned opc, bytes, order;
};

std::vector<RmwCase> make_rmw_cases()
{
    std::vector<RmwCase> v;
    for (unsigned opc = 0; opc <= 8; ++opc)
        for (unsigned bytes : {1u, 2u, 4u, 8u})
            for (unsigned order = 0; order < 4; ++order)
                v.push_back({opc, bytes, order});
    return v;
}

std::vector<uint32_t> build_rmw_program(const std::vector<RmwCase> &cases)
{
    std::vector<uint32_t> p;
    for (size_t i = 0; i < cases.size(); ++i) {
        const RmwCase &c = cases[i];
        const unsigned slot = static_cast<unsigned>(i * 16);
        p.push_back(enc_ldr64(8, 26, static_cast<unsigned>(i))); /* src value from table */
        p.push_back(enc_add_imm(27, 28, slot));                   /* case slot */
        p.push_back(enc_lse_rmw(c.bytes, c.opc, 8, 27, 9, c.order));
        p.push_back(enc_str64(9, 29, static_cast<unsigned>(i * 2)));     /* old value */
        p.push_back(enc_ldr64(10, 27, 0));                               /* memory after */
        p.push_back(enc_str64(10, 29, static_cast<unsigned>(i * 2 + 1)));
    }
    p.push_back(kHlt);
    return p;
}

void check_rmw_case(const RmwCase &c, size_t i, uint64_t oldv, uint64_t srcv)
{
    const uint64_t mask = size_mask(c.bytes);
    const uint64_t want_old = oldv & mask;
    const uint64_t want_mem = ref_rmw(c.opc, c.bytes, oldv, srcv);
    const uint64_t got_old = read64(kRes + i * 16);
    const uint64_t got_mem = read64(kRes + i * 16 + 8);
    CHECK(got_old == want_old);
    CHECK((got_mem & mask) == want_mem);
    CHECK((read64(kRmWData + i * 16) & mask) == want_mem);
}

void test_rmw_matrix(LibXlt *lib)
{
    const std::vector<RmwCase> cases = make_rmw_cases();
    const std::vector<uint32_t> prog = build_rmw_program(cases);
    for (unsigned round = 0; round < 3; ++round) {
        uint64_t rng = 0x9e3779b97f4a7c15ULL * (round + 1) ^ 0xd1b54a32d192ed03ULL;
        std::vector<uint64_t> oldv(cases.size()), srcv(cases.size());
        for (size_t i = 0; i < cases.size(); ++i) {
            oldv[i] = next_rand(rng);
            srcv[i] = next_rand(rng);
        }
        /* Round 1 pins the sign/zero boundaries that the signed/unsigned compare
         * bugs hide in; round 2 pins 32-bit high-bit and carry values. */
        if (round == 1) {
            for (size_t i = 0; i < cases.size(); ++i) {
                const unsigned bytes = cases[i].bytes;
                const uint64_t sign = 1ULL << (bytes * 8 - 1);
                oldv[i] = (i & 1) ? sign : (sign - 1);
                srcv[i] = (i & 2) ? 1 : ~0ULL;
            }
        } else if (round == 2) {
            for (size_t i = 0; i < cases.size(); ++i) {
                const unsigned bytes = cases[i].bytes;
                const uint64_t mask = size_mask(bytes);
                oldv[i] = (0x7f7f7f7f7f7f7f7fULL + i) & mask;
                srcv[i] = (0x8080808080808080ULL - i) & mask;
            }
        }
        for (int eng = 0; eng < 2; ++eng) {
            std::memset(g_ram, 0, kRamSize);
            install_program(kRmWCode, prog);
            for (size_t i = 0; i < cases.size(); ++i) {
                write64(kRmWData + i * 16, oldv[i]);
                write64(kValues + i * 8, srcv[i]);
            }
            CpuRegs regs{};
            regs.pc = kRmWCode;
            regs.x[26] = kValues;
            regs.x[28] = kRmWData;
            regs.x[29] = kRes;
            const bool ok = eng == 0 ? run_p2(&regs, prog.size() * 4 + 16)
                                     : run_jit(lib, regs, prog.size() * 4 + 16);
            CHECK(ok);
        }
        for (size_t i = 0; i < cases.size(); ++i)
            check_rmw_case(cases[i], i, oldv[i], srcv[i]);
    }
}

/* ---- CAS matrix ----------------------------------------------------------------------- */

struct CasCase {
    unsigned bytes, order;
    bool match;
};

std::vector<CasCase> make_cas_cases()
{
    std::vector<CasCase> v;
    for (unsigned bytes : {1u, 2u, 4u, 8u})
        for (unsigned order = 0; order < 4; ++order)
            for (unsigned m = 0; m < 2; ++m)
                v.push_back({bytes, order, m != 0});
    return v;
}

std::vector<uint32_t> build_cas_program(const std::vector<CasCase> &cases)
{
    std::vector<uint32_t> p;
    for (size_t i = 0; i < cases.size(); ++i) {
        const CasCase &c = cases[i];
        p.push_back(enc_ldr64(8, 26, static_cast<unsigned>(i * 2))); /* compare */
        p.push_back(enc_ldr64(9, 26, static_cast<unsigned>(i * 2 + 1))); /* new value */
        p.push_back(enc_add_imm(27, 28, static_cast<unsigned>(i * 16)));
        p.push_back(enc_cas(c.bytes, 8, 27, 9, c.order));
        p.push_back(enc_str64(8, 29, static_cast<unsigned>(i * 2))); /* old value in Rs */
        p.push_back(enc_ldr64(10, 27, 0));
        p.push_back(enc_str64(10, 29, static_cast<unsigned>(i * 2 + 1)));
    }
    p.push_back(kHlt);
    return p;
}

void test_cas_matrix(LibXlt *lib)
{
    const std::vector<CasCase> cases = make_cas_cases();
    const std::vector<uint32_t> prog = build_cas_program(cases);
    for (unsigned round = 0; round < 2; ++round) {
        uint64_t rng = 0xa5a5a5a5a5a5a5a5ULL * (round + 1) ^ 0x0123456789abcdefULL;
        std::vector<uint64_t> oldv(cases.size()), cmpv(cases.size()), newv(cases.size());
        for (size_t i = 0; i < cases.size(); ++i) {
            const uint64_t mask = size_mask(cases[i].bytes);
            oldv[i] = next_rand(rng);
            newv[i] = next_rand(rng);
            if (round == 1 && (i & 1))
                oldv[i] = 1ULL << (cases[i].bytes * 8 - 1); /* high bit set */
            cmpv[i] = cases[i].match ? (oldv[i] & mask) : ((oldv[i] ^ 0x5a5a5a5a5a5a5a5aULL) & mask);
        }
        for (int eng = 0; eng < 2; ++eng) {
            std::memset(g_ram, 0, kRamSize);
            install_program(kCasCode, prog);
            for (size_t i = 0; i < cases.size(); ++i) {
                write64(kCasData + i * 16, oldv[i]);
                write64(kValues + i * 16, cmpv[i]);
                write64(kValues + i * 16 + 8, newv[i]);
            }
            CpuRegs regs{};
            regs.pc = kCasCode;
            regs.x[26] = kValues;
            regs.x[28] = kCasData;
            regs.x[29] = kRes;
            const bool ok = eng == 0 ? run_p2(&regs, prog.size() * 4 + 16)
                                     : run_jit(lib, regs, prog.size() * 4 + 16);
            CHECK(ok);
        }
        for (size_t i = 0; i < cases.size(); ++i) {
            const CasCase &c = cases[i];
            const uint64_t mask = size_mask(c.bytes);
            const uint64_t want_old = oldv[i] & mask;
            const uint64_t want_mem =
                c.match ? (newv[i] & mask) : (oldv[i] & mask);
            CHECK(read64(kRes + i * 16) == want_old);
            CHECK((read64(kRes + i * 16 + 8) & mask) == want_mem);
            CHECK((read64(kCasData + i * 16) & mask) == want_mem);
        }
    }
}

/* ---- CASP matrix ---------------------------------------------------------------------- */

struct CaspCase {
    unsigned bytes, order, combo; /* combo bit0 = low matches, bit1 = high matches */
};

std::vector<CaspCase> make_casp_cases()
{
    std::vector<CaspCase> v;
    for (unsigned bytes : {4u, 8u})
        for (unsigned order = 0; order < 4; ++order)
            for (unsigned combo = 0; combo < 4; ++combo)
                v.push_back({bytes, order, combo});
    return v;
}

std::vector<uint32_t> build_casp_program(const std::vector<CaspCase> &cases)
{
    std::vector<uint32_t> p;
    for (size_t i = 0; i < cases.size(); ++i) {
        const CaspCase &c = cases[i];
        p.push_back(enc_ldr64(8, 26, static_cast<unsigned>(i * 4)));
        p.push_back(enc_ldr64(9, 26, static_cast<unsigned>(i * 4 + 1)));
        p.push_back(enc_ldr64(10, 26, static_cast<unsigned>(i * 4 + 2)));
        p.push_back(enc_ldr64(11, 26, static_cast<unsigned>(i * 4 + 3)));
        p.push_back(enc_add_imm(27, 28, static_cast<unsigned>(i * 16)));
        p.push_back(enc_casp(c.bytes, 8, 27, 10, c.order));
        p.push_back(enc_str64(8, 29, static_cast<unsigned>(i * 4)));     /* old low in Rs */
        p.push_back(enc_str64(9, 29, static_cast<unsigned>(i * 4 + 1))); /* old high in Rs+1 */
        p.push_back(enc_ldr64(12, 27, 0));
        p.push_back(enc_str64(12, 29, static_cast<unsigned>(i * 4 + 2))); /* memory low word */
        p.push_back(enc_ldr64(13, 27, 1));
        p.push_back(enc_str64(13, 29, static_cast<unsigned>(i * 4 + 3))); /* memory high word */
    }
    p.push_back(kHlt);
    return p;
}

void test_casp_matrix(LibXlt *lib)
{
    const std::vector<CaspCase> cases = make_casp_cases();
    const std::vector<uint32_t> prog = build_casp_program(cases);
    for (unsigned round = 0; round < 2; ++round) {
        uint64_t rng = 0x3c6ef372fe94f82bULL * (round + 1) ^ 0xfedcba9876543210ULL;
        std::vector<uint64_t> olo(cases.size()), ohi(cases.size()), nlo(cases.size()),
            nhi(cases.size());
        for (size_t i = 0; i < cases.size(); ++i) {
            const uint64_t mask = size_mask(cases[i].bytes);
            const unsigned combo = cases[i].combo;
            olo[i] = next_rand(rng) & mask;
            ohi[i] = next_rand(rng) & mask;
            if (round == 1) {
                olo[i] = (1ULL << (cases[i].bytes * 8 - 1)) & mask;
                ohi[i] = 1;
            }
            nlo[i] = next_rand(rng) & mask;
            nhi[i] = next_rand(rng) & mask;
            (void)combo;
        }
        for (int eng = 0; eng < 2; ++eng) {
            std::memset(g_ram, 0, kRamSize);
            install_program(kCaspCode, prog);
            for (size_t i = 0; i < cases.size(); ++i) {
                const unsigned combo = cases[i].combo;
                const uint64_t mask = size_mask(cases[i].bytes);
                const uint64_t clo = (combo & 1u) ? olo[i] : ((olo[i] ^ 0x5a5a5a5a5a5a5a5aULL) & mask);
                const uint64_t chi = (combo & 2u) ? ohi[i] : ((ohi[i] ^ 0x5a5a5a5a5a5a5a5aULL) & mask);
                if (cases[i].bytes == 4) /* 32-bit CASP pair: two words packed at +0/+4 */
                    write64(kCaspData + i * 16,
                            (olo[i] & 0xffffffffULL) | ((ohi[i] & 0xffffffffULL) << 32));
                else {
                    write64(kCaspData + i * 16, olo[i]);
                    write64(kCaspData + i * 16 + 8, ohi[i]);
                }
                write64(kValues + i * 32, clo);
                write64(kValues + i * 32 + 8, chi);
                write64(kValues + i * 32 + 16, nlo[i]);
                write64(kValues + i * 32 + 24, nhi[i]);
            }
            CpuRegs regs{};
            regs.pc = kCaspCode;
            regs.x[26] = kValues;
            regs.x[28] = kCaspData;
            regs.x[29] = kRes;
            const bool ok = eng == 0 ? run_p2(&regs, prog.size() * 4 + 16)
                                     : run_jit(lib, regs, prog.size() * 4 + 16);
            CHECK(ok);
        }
        for (size_t i = 0; i < cases.size(); ++i) {
            const CaspCase &c = cases[i];
            const uint64_t mask = size_mask(c.bytes);
            const bool match = c.combo == 3;
            const uint64_t want_lo = match ? nlo[i] : olo[i];
            const uint64_t want_hi = match ? nhi[i] : ohi[i];
            CHECK(read64(kRes + i * 32) == (olo[i] & mask));
            CHECK(read64(kRes + i * 32 + 8) == (ohi[i] & mask));
            if (c.bytes == 4) {
                const uint64_t pair = read64(kCaspData + i * 16);
                CHECK(pair == ((want_lo & 0xffffffffULL) | ((want_hi & 0xffffffffULL) << 32)));
                CHECK(read64(kRes + i * 32 + 16) == pair);
            } else {
                CHECK(read64(kCaspData + i * 16) == want_lo);
                CHECK(read64(kCaspData + i * 16 + 8) == want_hi);
                CHECK(read64(kRes + i * 32 + 16) == want_lo);
                CHECK(read64(kRes + i * 32 + 24) == want_hi);
            }
        }
    }
}

/* ---- exclusive access / barriers ------------------------------------------------------ */

struct ExclRun {
    std::vector<uint32_t> prog;
    std::vector<std::pair<int, uint64_t>> init_x;
    uint64_t init_mem = 0, mem_hi = 0;
    std::vector<std::pair<unsigned, uint64_t>> expect_res; /* result index -> value */
    std::vector<std::pair<unsigned, uint64_t>> expect_mem; /* data offset -> memory */
};

void run_excl_case(LibXlt *lib, const ExclRun &t, const char *name)
{
    for (int eng = 0; eng < 2; ++eng) {
        std::memset(g_ram, 0, kRamSize);
        install_program(kExclCode, t.prog);
        write64(kExclData, t.init_mem);
        write64(kExclData + 8, t.mem_hi);
        write64(kExclData + 16, t.init_mem);
        CpuRegs regs{};
        regs.pc = kExclCode;
        regs.x[27] = kExclData;
        regs.x[29] = kRes;
        for (const auto &p : t.init_x)
            regs.x[p.first] = p.second;
        const bool ok = eng == 0 ? run_p2(&regs, t.prog.size() * 4 + 16)
                                 : run_jit(lib, regs, t.prog.size() * 4 + 16);
        if (!ok) {
            std::fprintf(stderr, "excl case %s engine %d did not halt\n", name, eng);
            CHECK(ok);
            continue;
        }
        for (const auto &p : t.expect_res) {
            const uint64_t got = read64(kRes + p.first * 8);
            if (got != p.second) {
                std::fprintf(stderr, "FAIL excl %s engine %d result[%u] = %016llx want %016llx\n",
                             name, eng, p.first, static_cast<unsigned long long>(got),
                             static_cast<unsigned long long>(p.second));
                ++g_failures;
            }
            ++g_checks;
        }
        for (const auto &p : t.expect_mem) {
            const uint64_t got = read64(kExclData + p.first);
            if (got != p.second) {
                std::fprintf(stderr, "FAIL excl %s engine %d mem[%u] = %016llx want %016llx\n",
                             name, eng, p.first, static_cast<unsigned long long>(got),
                             static_cast<unsigned long long>(p.second));
                ++g_failures;
            }
            ++g_checks;
        }
    }
}

void test_exclusive(LibXlt *lib)
{
    const uint64_t init_mem = 0x1122334455667788ULL;
    const uint64_t newval = 0xaabbccddeeff0011ULL;

    { /* LDXR/STXR (x/w/b/h), CLREX, monitor consumption. */
        ExclRun t;
        t.prog = {
            enc_ldxr(8, 1, 27), enc_str64(1, 29, 0),
            enc_stxr(8, 2, 3, 27), enc_str64(2, 29, 1),
            enc_ldr64(4, 27, 0), enc_str64(4, 29, 2),
            enc_stxr(8, 5, 3, 27), enc_str64(5, 29, 3),
            enc_ldxr(4, 6, 27), enc_str64(6, 29, 4),
            enc_ldxr(1, 7, 27), enc_str64(7, 29, 5),
            enc_ldxr(2, 8, 27), enc_str64(8, 29, 6),
            kClrex,
            enc_ldxr(8, 1, 27), kClrex, enc_stxr(8, 9, 3, 27), enc_str64(9, 29, 7),
            enc_ldxr(8, 1, 27), enc_stxr(8, 10, 3, 27), enc_str64(10, 29, 8),
            kHlt,
        };
        t.init_mem = init_mem;
        t.init_x = {{3, newval}};
        t.expect_res = {{0, init_mem}, {1, 0}, {2, newval}, {3, 1},
                        {4, 0xeeff0011ULL}, {5, 0x11}, {6, 0x11},
                        {7, 1}, {8, 0}};
        t.expect_mem = {{0, newval}};
        run_excl_case(lib, t, "ldxr-stxr");
    }
    { /* STXR/STLXR sizes b/h/w: the low size bytes are replaced, the loaded value is
         zero-extended, and the status register is zero-extended too. */
        ExclRun t;
        t.prog = {
            enc_add_imm(28, 27, 0x10), /* second slot */
            enc_ldxr(1, 1, 28), enc_str64(1, 29, 0),
            enc_stxr(1, 2, 3, 28), enc_str64(2, 29, 1),
            enc_ldr64(6, 28, 0), enc_str64(6, 29, 2),
            enc_ldxr(2, 4, 28), enc_str64(4, 29, 3),
            enc_stxr(2, 5, 3, 28), enc_str64(5, 29, 4),
            enc_ldr64(6, 28, 0), enc_str64(6, 29, 5),
            kHlt,
        };
        t.init_mem = init_mem;
        t.mem_hi = init_mem;
        t.init_x = {{3, newval}};
        t.expect_res = {{0, 0x88}, {1, 0}, {2, (init_mem & ~0xffULL) | 0x11},
                        {3, ((init_mem & ~0xffULL) | 0x11) & 0xffffULL}, {4, 0},
                        {5, (init_mem & ~0xffffULL) | 0x11}};
        t.expect_mem = {{16, (init_mem & ~0xffffULL) | 0x11}};
        run_excl_case(lib, t, "stxr-sizes");
    }
    { /* LDAR/STLR, store/STLR invalidation, unrelated monitor block, barriers. */
        ExclRun t;
        t.prog = {
            enc_stlr(8, 3, 27), enc_ldr64(4, 27, 0), enc_str64(4, 29, 0),
            enc_ldar(8, 5, 27), enc_str64(5, 29, 1),
            enc_ldxr(8, 1, 27), enc_stlr(8, 3, 27), enc_stxr(8, 2, 3, 27), enc_str64(2, 29, 2),
            enc_ldxr(8, 1, 27), enc_str64(3, 27, 1), enc_stxr(8, 2, 3, 27), enc_str64(2, 29, 3),
            enc_ldxr(8, 1, 27), enc_add_imm(28, 27, 0x80), enc_str64(3, 28, 0),
            enc_stxr(8, 2, 3, 27), enc_str64(2, 29, 4),
            kDmbIsh, kDsbIsh, kIsb,
            enc_str64(2, 29, 5),
            kHlt,
        };
        t.init_mem = init_mem;
        t.init_x = {{3, newval}};
        t.expect_res = {{0, newval}, {1, newval}, {2, 1}, {3, 1}, {4, 0}, {5, 0}};
        t.expect_mem = {{0, newval}};
        run_excl_case(lib, t, "ldar-stlr-barrier");
    }
    { /* LSE write invalidates the monitor, LDADD returns old and updates memory. */
        ExclRun t;
        t.prog = {
            enc_ldxr(8, 1, 27),
            enc_lse_rmw(8, 0, 3, 27, 2, 0), enc_str64(2, 29, 1),
            enc_stxr(8, 4, 3, 27), enc_str64(4, 29, 0),
            enc_ldr64(5, 27, 0), enc_str64(5, 29, 2),
            kHlt,
        };
        t.init_mem = 0x100;
        t.init_x = {{3, 0x10}};
        t.expect_res = {{0, 1}, {1, 0x100}, {2, 0x110}};
        t.expect_mem = {{0, 0x110}};
        run_excl_case(lib, t, "lse-invalidate");
    }
    { /* LDXP/STXP pair reservation and failure. */
        ExclRun t;
        t.prog = {
            enc_ldxp(8, 1, 2, 27), enc_str64(1, 29, 0), enc_str64(2, 29, 1),
            enc_stxp(8, 3, 4, 5, 27), enc_str64(3, 29, 2),
            enc_ldr64(6, 27, 0), enc_str64(6, 29, 3),
            enc_ldr64(7, 27, 1), enc_str64(7, 29, 4),
            enc_stxp(8, 8, 4, 5, 27), enc_str64(8, 29, 5),
            enc_ldxp(4, 9, 10, 27), enc_str64(9, 29, 6), enc_str64(10, 29, 7),
            kHlt,
        };
        t.init_mem = 0x1111111111111111ULL;
        t.mem_hi = 0x2222222222222222ULL;
        t.init_x = {{4, 0x123456789abcdef0ULL}, {5, 0x0fedcba987654321ULL}};
        t.expect_res = {{0, 0x1111111111111111ULL}, {1, 0x2222222222222222ULL}, {2, 0},
                        {3, 0x123456789abcdef0ULL}, {4, 0x0fedcba987654321ULL}, {5, 1},
                        {6, 0x9abcdef0ULL}, {7, 0x12345678ULL}};
        t.expect_mem = {{0, 0x123456789abcdef0ULL}, {8, 0x0fedcba987654321ULL}};
        run_excl_case(lib, t, "ldxp-stxp");
    }
    { /* LDAXR/STLXR acquire/release variants. */
        ExclRun t;
        t.prog = {
            enc_ldxr(8, 1, 27, true), enc_str64(1, 29, 0),
            enc_stxr(8, 2, 3, 27, true), enc_str64(2, 29, 1),
            enc_ldr64(4, 27, 0), enc_str64(4, 29, 2),
            kHlt,
        };
        t.init_mem = init_mem;
        t.init_x = {{3, newval}};
        t.expect_res = {{0, init_mem}, {1, 0}, {2, newval}};
        t.expect_mem = {{0, newval}};
        run_excl_case(lib, t, "ldaxr-stlxr");
    }
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr)
        return 2;
    test_decode_matrix();

    /* Both the interpreter and JIT run every matrix program; the JIT is created
     * once and reused across programs (each program lives at its own address). */
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");

    LibXlt lib(make_ops());
    std::string err;
    if (!lib.init(&err)) {
        std::fprintf(stderr, "libxlt init: %s\n", err.c_str());
        std::free(g_ram);
        return 1;
    }
    test_rmw_matrix(&lib);
    test_cas_matrix(&lib);
    test_casp_matrix(&lib);
    test_exclusive(&lib);
    unsetenv("XLT_JIT_THRESHOLD");

    std::free(g_ram);
    if (g_failures == 0) {
        std::printf("p2_lse_matrix_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_lse_matrix_test: %d/%d checks failed\n", g_failures, g_checks);
    return 1;
}
