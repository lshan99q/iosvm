// SPDX-License-Identifier: MIT
// M1.28: table lookup (tbl/tbx), structured loads (ld1/ld2/ld3/ld4/ld1r),
// rev32/rev16/rbit and the bitfield/select primitives, against QEMU's semantics.
// The FIPS POST's software AES uses table lookups and structured loads heavily;
// a byte-order or index-limit error here corrupts the AES KAT without any AES
// instruction being executed.

#include "p2.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace xlt;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                              \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

struct Fixture {
    std::vector<uint8_t> ram;
    HostOps ops{};
    CpuRegs regs{};
    P2Engine engine;

    Fixture() : ram(1 << 20, 0), engine(&ops, &regs)
    {
        ops.ram = ram.data();
        ops.ram_base = 0x40000000;
        ops.ram_size = ram.size();
        ops.read_mem = [](void *, uint64_t, unsigned) { return uint64_t(0); };
        ops.write_mem = [](void *, uint64_t, uint64_t, unsigned) {};
        ops.fatal = [](void *, const char *, int) {};
        regs.pc = 0x40010000;
        engine.activate();
        engine.set_slice_mode(true);
    }
    void put(uint64_t addr, uint32_t word) { std::memcpy(ram.data() + (addr - 0x40000000), &word, 4); }
    void put_bytes(uint64_t addr, const uint8_t *b, size_t n) { std::memcpy(ram.data() + (addr - 0x40000000), b, n); }
    int run2() { uint64_t n = 0; std::string err; return engine.run(2, &n, &err); }
};

static uint64_t vlo(const Fixture &f, int r) { return f.regs.v[r].lo; }
static uint64_t vhi(const Fixture &f, int r) { return f.regs.v[r].hi; }
static void setv(Fixture &f, int r, const uint8_t *b) { std::memcpy(&f.regs.v[r].lo, b, 8); std::memcpy(&f.regs.v[r].hi, b + 8, 8); }

int main()
{
    /* tbl v0.16b, {v1.16b}, v2.16b: index space 16, out-of-range -> 0. */
    {
        Fixture f;
        uint8_t t[16], idx[16], exp[16];
        for (int i = 0; i < 16; ++i) t[i] = (uint8_t)(0x10 + i);
        const uint8_t ids[16] = {0, 1, 15, 16, 20, 31, 0xff, 0x80, 3, 7, 9, 11, 13, 14, 2, 4};
        std::memcpy(idx, ids, 16);
        for (int i = 0; i < 16; ++i) exp[i] = (ids[i] < 16) ? (uint8_t)(0x10 + ids[i]) : 0;
        setv(f, 1, t); setv(f, 2, idx);
        f.put(0x40010000, 0x4e020020u); // tbl v0.16b, {v1.16b}, v2.16b
        f.put(0x40010004, 0xd503201fu);
        CHECK(f.run2() == 0, "tbl 1-reg runs");
        uint8_t got[16]; std::memcpy(got, &f.regs.v[0].lo, 8); std::memcpy(got + 8, &f.regs.v[0].hi, 8);
        CHECK(std::memcmp(got, exp, 16) == 0, "tbl 1-reg: idx<16 table[idx], else 0");
    }
    /* tbl 2-reg: index space 32 (v4||v5). */
    {
        Fixture f;
        uint8_t a[16], b[16], idx[16], exp[16];
        for (int i = 0; i < 16; ++i) { a[i] = (uint8_t)(0x40 + i); b[i] = (uint8_t)(0x50 + i); }
        const uint8_t ids[16] = {0, 15, 16, 31, 32, 40, 0xff, 0, 8, 24, 5, 20, 31, 33, 1, 2};
        std::memcpy(idx, ids, 16);
        for (int i = 0; i < 16; ++i) {
            const int k = ids[i];
            exp[i] = (k < 16) ? a[k] : (k < 32 ? b[k - 16] : 0);
        }
        setv(f, 4, a); setv(f, 5, b); setv(f, 6, idx);
        f.put(0x40010000, 0x4e062083u); // tbl v3.16b, {v4.16b,v5.16b}, v6.16b
        f.put(0x40010004, 0xd503201fu);
        CHECK(f.run2() == 0, "tbl 2-reg runs");
        uint8_t got[16]; std::memcpy(got, &f.regs.v[3].lo, 8); std::memcpy(got + 8, &f.regs.v[3].hi, 8);
        CHECK(std::memcmp(got, exp, 16) == 0, "tbl 2-reg: index space 32");
    }
    /* tbx 2-reg: out-of-range keeps the old destination. */
    {
        Fixture f;
        uint8_t a[16], b[16], idx[16], old[16], exp[16];
        for (int i = 0; i < 16; ++i) { a[i] = (uint8_t)(0x40 + i); b[i] = (uint8_t)(0x50 + i); old[i] = (uint8_t)(0xa0 + i); }
        const uint8_t ids[16] = {0, 31, 32, 33, 40, 0xff, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
        std::memcpy(idx, ids, 16);
        for (int i = 0; i < 16; ++i) {
            const int k = ids[i];
            exp[i] = (k < 16) ? a[k] : (k < 32 ? b[k - 16] : old[i]);
        }
        setv(f, 19, a); setv(f, 20, b); setv(f, 21, idx); setv(f, 18, old);
        f.put(0x40010000, 0x4e153272u); // tbx v18.16b, {v19.16b,v20.16b}, v21.16b
        f.put(0x40010004, 0xd503201fu);
        CHECK(f.run2() == 0, "tbx 2-reg runs");
        uint8_t got[16]; std::memcpy(got, &f.regs.v[18].lo, 8); std::memcpy(got + 8, &f.regs.v[18].hi, 8);
        CHECK(std::memcmp(got, exp, 16) == 0, "tbx 2-reg: out-of-range keeps old");
    }
    /* tbl 3-reg and 4-reg. */
    {
        Fixture f;
        uint8_t t[64], idx[16], exp[16];
        for (int i = 0; i < 64; ++i) t[i] = (uint8_t)(0x10 + i);
        const uint8_t ids[16] = {0, 15, 16, 31, 32, 47, 48, 63, 64, 0xff, 5, 20, 40, 60, 1, 2};
        std::memcpy(idx, ids, 16);
        for (int i = 0; i < 16; ++i) exp[i] = (ids[i] < 48) ? t[ids[i]] : 0;
        setv(f, 8, t); setv(f, 9, t + 16); setv(f, 10, t + 32); setv(f, 11, idx);
        f.put(0x40010000, 0x4e0b4107u); // tbl v7.16b, {v8..v10}, v11.16b
        f.put(0x40010004, 0xd503201fu);
        CHECK(f.run2() == 0, "tbl 3-reg runs");
        uint8_t got[16]; std::memcpy(got, &f.regs.v[7].lo, 8); std::memcpy(got + 8, &f.regs.v[7].hi, 8);
        CHECK(std::memcmp(got, exp, 16) == 0, "tbl 3-reg: index space 48");

        Fixture g;
        for (int i = 0; i < 16; ++i) exp[i] = (ids[i] < 64) ? t[ids[i]] : 0;
        setv(g, 13, t); setv(g, 14, t + 16); setv(g, 15, t + 32); setv(g, 16, t + 48); setv(g, 17, idx);
        g.put(0x40010000, 0x4e1161acu); // tbl v12.16b, {v13..v16}, v17.16b
        g.put(0x40010004, 0xd503201fu);
        CHECK(g.run2() == 0, "tbl 4-reg runs");
        uint8_t got4[16]; std::memcpy(got4, &g.regs.v[12].lo, 8); std::memcpy(got4 + 8, &g.regs.v[12].hi, 8);
        CHECK(std::memcmp(got4, exp, 16) == 0, "tbl 4-reg: index space 64");
    }
    /* Structured loads: ld1/ld2/ld3/ld4 16b, ld1 4s/2d, ld1r. */
    {
        const uint64_t base = 0x40020000;
        uint8_t data[64];
        for (int i = 0; i < 64; ++i) data[i] = (uint8_t)i;
        Fixture f;
        f.put_bytes(base, data, 64);
        f.regs.x[1] = base;
        f.put(0x40010000, 0x4c407020u); // ld1 {v0.16b}, [x1]
        f.put(0x40010004, 0xd503201fu);
        CHECK(f.run2() == 0, "ld1 16b runs");
        uint8_t got[16]; std::memcpy(got, &f.regs.v[0].lo, 8); std::memcpy(got + 8, &f.regs.v[0].hi, 8);
        CHECK(std::memcmp(got, data, 16) == 0, "ld1 16b: sequential");

        Fixture f2;
        f2.put_bytes(base, data, 64); f2.regs.x[1] = base;
        f2.put(0x40010000, 0x4c408020u); // ld2 {v0.16b,v1.16b}, [x1]
        f2.put(0x40010004, 0xd503201fu);
        CHECK(f2.run2() == 0, "ld2 16b runs");
        uint8_t e0[16], e1[16];
        for (int i = 0; i < 16; ++i) { e0[i] = data[2 * i]; e1[i] = data[2 * i + 1]; }
        uint8_t g0[16], g1[16];
        std::memcpy(g0, &f2.regs.v[0].lo, 8); std::memcpy(g0 + 8, &f2.regs.v[0].hi, 8);
        std::memcpy(g1, &f2.regs.v[1].lo, 8); std::memcpy(g1 + 8, &f2.regs.v[1].hi, 8);
        CHECK(std::memcmp(g0, e0, 16) == 0 && std::memcmp(g1, e1, 16) == 0, "ld2 16b: de-interleave");

        Fixture f3;
        f3.put_bytes(base, data, 64); f3.regs.x[1] = base;
        f3.put(0x40010000, 0x4c404020u); // ld3 {v0.16b,v1.16b,v2.16b}, [x1]
        f3.put(0x40010004, 0xd503201fu);
        CHECK(f3.run2() == 0, "ld3 16b runs");
        for (int i = 0; i < 16; ++i) { e0[i] = data[3 * i]; e1[i] = data[3 * i + 1]; }
        uint8_t e2[16];
        for (int i = 0; i < 16; ++i) e2[i] = data[3 * i + 2];
        std::memcpy(g0, &f3.regs.v[0].lo, 8); std::memcpy(g0 + 8, &f3.regs.v[0].hi, 8);
        std::memcpy(g1, &f3.regs.v[1].lo, 8); std::memcpy(g1 + 8, &f3.regs.v[1].hi, 8);
        std::memcpy(g1, &f3.regs.v[1].lo, 8); std::memcpy(g1 + 8, &f3.regs.v[1].hi, 8);
        uint8_t g2[16];
        std::memcpy(g2, &f3.regs.v[2].lo, 8); std::memcpy(g2 + 8, &f3.regs.v[2].hi, 8);
        CHECK(std::memcmp(g0, e0, 16) == 0 && std::memcmp(g1, e1, 16) == 0 && std::memcmp(g2, e2, 16) == 0, "ld3 16b: de-interleave");

        Fixture f4;
        f4.put_bytes(base, data, 64); f4.regs.x[1] = base;
        f4.put(0x40010000, 0x4c400020u); // ld4 {v0..v3.16b}, [x1]
        f4.put(0x40010004, 0xd503201fu);
        CHECK(f4.run2() == 0, "ld4 16b runs");
        uint8_t q[4][16];
        for (int v = 0; v < 4; ++v)
            for (int i = 0; i < 16; ++i) q[v][i] = data[4 * i + v];
        bool ok = true;
        for (int v = 0; v < 4; ++v) {
            uint8_t gg[16]; std::memcpy(gg, &f4.regs.v[v].lo, 8); std::memcpy(gg + 8, &f4.regs.v[v].hi, 8);
            ok = ok && std::memcmp(gg, q[v], 16) == 0;
        }
        CHECK(ok, "ld4 16b: de-interleave");

        Fixture f5;
        f5.put_bytes(base, data, 64); f5.regs.x[1] = base;
        f5.put(0x40010000, 0x4c407820u); // ld1 {v0.4s}, [x1]
        f5.put(0x40010004, 0xd503201fu);
        CHECK(f5.run2() == 0, "ld1 4s runs");
        CHECK(f5.regs.v[0].lo == 0x0706050403020100ull && f5.regs.v[0].hi == 0x0f0e0d0c0b0a0908ull, "ld1 4s: words");

        Fixture f6;
        f6.put_bytes(base, data, 64); f6.regs.x[1] = base;
        f6.put(0x40010000, 0x4c407c20u); // ld1 {v0.2d}, [x1]
        f6.put(0x40010004, 0xd503201fu);
        CHECK(f6.run2() == 0, "ld1 2d runs");
        CHECK(f6.regs.v[0].lo == 0x0706050403020100ull && f6.regs.v[0].hi == 0x0f0e0d0c0b0a0908ull, "ld1 2d: dwords");

        Fixture f7;
        f7.put_bytes(base, data, 64); f7.regs.x[1] = base;
        f7.put(0x40010000, 0x4d40c020u); // ld1r {v0.16b}, [x1]
        f7.put(0x40010004, 0xd503201fu);
        CHECK(f7.run2() == 0, "ld1r 16b runs");
        CHECK(f7.regs.v[0].lo == 0x0000000000000000ull && f7.regs.v[0].hi == 0x0000000000000000ull, "ld1r 16b: byte0 replicated");

        Fixture f8;
        f8.put_bytes(base, data, 64); f8.regs.x[1] = base;
        f8.put(0x40010000, 0x4d40c820u); // ld1r {v0.4s}, [x1]
        f8.put(0x40010004, 0xd503201fu);
        CHECK(f8.run2() == 0, "ld1r 4s runs");
        CHECK(f8.regs.v[0].lo == 0x0302010003020100ull && f8.regs.v[0].hi == 0x0302010003020100ull, "ld1r 4s: word0 replicated");
    }
    /* rev32/rev16/rbit over bytes 0x00..0x0f. */
    {
        Fixture f;
        uint8_t v[16]; for (int i = 0; i < 16; ++i) v[i] = (uint8_t)i;
        setv(f, 1, v);
        f.put(0x40010000, 0x6e200820u); // rev32 v0.16b, v1.16b
        f.put(0x40010004, 0xd503201fu);
        CHECK(f.run2() == 0, "rev32 runs");
        uint8_t got[16]; std::memcpy(got, &f.regs.v[0].lo, 8); std::memcpy(got + 8, &f.regs.v[0].hi, 8);
        uint8_t exp[16]; for (int g = 0; g < 4; ++g) for (int i = 0; i < 4; ++i) exp[4 * g + i] = (uint8_t)(4 * g + 3 - i);
        CHECK(std::memcmp(got, exp, 16) == 0, "rev32: 4-byte groups reversed");

        Fixture f2;
        setv(f2, 1, v);
        f2.put(0x40010000, 0x4e201820u); // rev16 v0.16b, v1.16b
        f2.put(0x40010004, 0xd503201fu);
        CHECK(f2.run2() == 0, "rev16 runs");
        std::memcpy(got, &f2.regs.v[0].lo, 8); std::memcpy(got + 8, &f2.regs.v[0].hi, 8);
        for (int g = 0; g < 8; ++g) { exp[2 * g] = (uint8_t)(2 * g + 1); exp[2 * g + 1] = (uint8_t)(2 * g); }
        CHECK(std::memcmp(got, exp, 16) == 0, "rev16: 2-byte groups reversed");

        Fixture f3;
        setv(f3, 1, v);
        f3.put(0x40010000, 0x6e605820u); // rbit v0.16b, v1.16b
        f3.put(0x40010004, 0xd503201fu);
        CHECK(f3.run2() == 0, "rbit runs");
        std::memcpy(got, &f3.regs.v[0].lo, 8); std::memcpy(got + 8, &f3.regs.v[0].hi, 8);
        for (int i = 0; i < 16; ++i) {
            uint8_t x = (uint8_t)i, r = 0;
            for (int b = 0; b < 8; ++b) r = (uint8_t)((r << 1) | ((x >> b) & 1));
            exp[i] = r;
        }
        CHECK(std::memcmp(got, exp, 16) == 0, "rbit: per-byte bit reverse");
    }
    /* ubfx/sbfx/extr/rorv/csel/csinc. */
    {
        Fixture f;
        f.regs.x[1] = 0x123456789abcdef0ull;
        f.put(0x40010000, 0xd3442c20u); // ubfx x0, x1, #4, #8
        f.put(0x40010004, 0xd503201fu);
        CHECK(f.run2() == 0, "ubfx runs");
        CHECK(f.regs.x[0] == 0xefull, "ubfx: (x1>>4)&0xff");

        Fixture f2;
        f2.regs.x[1] = 0x123456789abcdef0ull;
        f2.put(0x40010000, 0x93442c20u); // sbfx x0, x1, #4, #8
        f2.put(0x40010004, 0xd503201fu);
        CHECK(f2.run2() == 0, "sbfx runs");
        CHECK(f2.regs.x[0] == 0xffffffffffffffefull, "sbfx: sign-extended");

        Fixture f3;
        f3.regs.x[1] = 0x0123456789abcdefull;
        f3.regs.x[2] = 0xfedcba9876543210ull;
        f3.put(0x40010000, 0x93c22020u); // extr x0, x1, x2, #8
        f3.put(0x40010004, 0xd503201fu);
        CHECK(f3.run2() == 0, "extr runs");
        CHECK(f3.regs.x[0] == ((0xfedcba9876543210ull >> 8) | (0x0123456789abcdefull << 56)), "extr: (x2>>8)|(x1<<56)");

        Fixture f4;
        f4.regs.x[1] = 0x8000000000000001ull;
        f4.regs.x[2] = 4;
        f4.put(0x40010000, 0x9ac22c20u); // ror x0, x1, x2
        f4.put(0x40010004, 0xd503201fu);
        CHECK(f4.run2() == 0, "rorv runs");
        CHECK(f4.regs.x[0] == 0x1800000000000000ull, "rorv: rotate right by 4");

        Fixture f5;
        f5.regs.x[1] = 0x11; f5.regs.x[2] = 0x22; f5.regs.nzcv = 0x40000000u; // Z=1
        f5.put(0x40010000, 0x9a820020u); // csel x0, x1, x2, eq
        f5.put(0x40010004, 0xd503201fu);
        CHECK(f5.run2() == 0, "csel runs");
        CHECK(f5.regs.x[0] == 0x11ull, "csel eq with Z=1 takes x1");

        Fixture f6;
        f6.regs.x[1] = 0x11; f6.regs.x[2] = 0x22; f6.regs.nzcv = 0; // Z=0
        f6.put(0x40010000, 0x9a821420u); // csinc x0, x1, x2, ne
        f6.put(0x40010004, 0xd503201fu);
        CHECK(f6.run2() == 0, "csinc runs");
        CHECK(f6.regs.x[0] == 0x11ull, "csinc ne with Z=0 takes x1");
    }
    if (g_failures == 0)
        std::printf("p2_tbl_prims_test: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
