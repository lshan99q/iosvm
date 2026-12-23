// SPDX-License-Identifier: MIT
// M1.22: FMADD/FMSUB (scalar S/D, 4-register form) — the fused multiply-add the
// kernel's crypto (and the FIPS POST) uses.  d = n*m +/- a with a single rounding.

#include "fp.h"
#include "p2.h"

#include <cstdio>
#include <cstring>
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

static uint64_t fbits(float f) { uint32_t b; std::memcpy(&b, &f, 4); return b; }
static uint64_t dbits(double d) { uint64_t b; std::memcpy(&b, &d, 8); return b; }
static float from_f(uint64_t b) { uint32_t l = static_cast<uint32_t>(b); float f; std::memcpy(&f, &l, 4); return f; }
static double from_d(uint64_t b) { double d; std::memcpy(&d, &b, 8); return d; }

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
};

int main()
{
    // fmadd s0, s1, s2, s3  (0x1f030820: Sd=0, Sn=1, Sm=2, Sa=3) and fmsub (0x1f034820).
    {
        Fixture f;
        f.regs.v[1].lo = fbits(1.5f);
        f.regs.v[2].lo = fbits(2.0f);
        f.regs.v[3].lo = fbits(0.25f);
        f.put(0x40010000, 0x1f020c20u); // fmadd s0, s1, s2, s3
        f.put(0x40010004, 0xd503201fu);
        uint64_t n = 0;
        std::string err;
        CHECK(f.engine.run(2, &n, &err) == 0, "fmadd S runs");
        CHECK(from_f(f.regs.v[0].lo) == 3.25f, "fmadd s: 1.5*2+0.25 = 3.25");
        CHECK(f.regs.v[0].hi == 0, "fmadd s clears the upper lanes");
    }
    {
        Fixture f;
        f.regs.v[1].lo = fbits(1.5f);
        f.regs.v[2].lo = fbits(2.0f);
        f.regs.v[3].lo = fbits(0.25f);
        f.put(0x40010000, 0x1f028c20u); // fmsub s0, s1, s2, s3 -> s3 - s1*s2 = 0.25 - 3.0 = -2.75
        f.put(0x40010004, 0xd503201fu);
        uint64_t n = 0;
        std::string err;
        CHECK(f.engine.run(2, &n, &err) == 0, "fmsub S runs");
        CHECK(from_f(f.regs.v[0].lo) == -2.75f, "fmsub s: 0.25 - 1.5*2 = -2.75");
    }
    {
        Fixture f;
        f.regs.v[1].lo = dbits(4.0);
        f.regs.v[2].lo = dbits(100.0);
        f.regs.v[3].lo = dbits(430.0);
        f.put(0x40010000, 0x1f428c20u); // fmsub d0, d1, d2, d3 -> 430 - 4*100 = 30
        f.put(0x40010004, 0xd503201fu);
        uint64_t n = 0;
        std::string err;
        CHECK(f.engine.run(2, &n, &err) == 0, "fmsub D runs");
        CHECK(from_d(f.regs.v[0].lo) == 30.0, "fmsub d: 430 - 4*100 = 30");
    }
    {
        Fixture f;
        f.regs.v[1].lo = dbits(1.5);
        f.regs.v[2].lo = dbits(2.0);
        f.regs.v[3].lo = dbits(0.25);
        f.put(0x40010000, 0x1f628c20u); // fnmsub d0, d1, d2, d3 -> -0.25 + 1.5*2 = +2.75
        f.put(0x40010004, 0xd503201fu);
        uint64_t n = 0;
        std::string err;
        CHECK(f.engine.run(2, &n, &err) == 0, "fnmsub D runs");
        CHECK(from_d(f.regs.v[0].lo) == 2.75, "fnmsub d: -0.25 + 1.5*2 = 2.75");
    }
    {
        Fixture f;
        f.regs.v[1].lo = dbits(1.5);
        f.regs.v[2].lo = dbits(2.0);
        f.regs.v[3].lo = dbits(0.25);
        f.put(0x40010000, 0x1f420c20u); // fmadd d0, d1, d2, d3
        f.put(0x40010004, 0xd503201fu);
        uint64_t n = 0;
        std::string err;
        CHECK(f.engine.run(2, &n, &err) == 0, "fmadd D runs");
        CHECK(from_d(f.regs.v[0].lo) == 3.25, "fmadd d: 1.5*2+0.25 = 3.25");
        CHECK(f.regs.v[0].hi == 0, "fmadd d clears the upper lanes");
    }
    // True 106-bit single-rounding FMA: (1+2^-52)*(1+2^-52) - (1+2^-51) = 2^-104.
    // An 80-bit long double intermediate (64-bit significand) would wrongly round to 0.
    {
        Fixture f;
        f.regs.v[1].lo = 0x3ff0000000000001ull; // 1 + 2^-52
        f.regs.v[2].lo = 0x3ff0000000000001ull; // 1 + 2^-52
        f.regs.v[3].lo = 0xbff0000000000002ull; // -(1 + 2^-51)
        f.put(0x40010000, 0x1f420c20u); // fmadd d0, d1, d2, d3
        f.put(0x40010004, 0xd503201fu);
        uint64_t n = 0;
        std::string err;
        CHECK(f.engine.run(2, &n, &err) == 0, "fmadd 106-bit fused runs");
        CHECK(f.regs.v[0].lo == 0x3970000000000000ull,
              "fmadd 106-bit fused: (1+2^-52)^2 - (1+2^-51) = 2^-104");
    }
    // Helper-level: 0=FMADD, 1=FMSUB (c - a*b), 2=FNMADD (-c - a*b), 3=FNMSUB (a*b - c).
    {
        CHECK(xlt_fp_fma(fbits(1.5f), fbits(2.0f), fbits(0.25f), 0, 0, 0) == fbits(3.25f), "helper fmadd s");
        CHECK(xlt_fp_fma(dbits(1.5), dbits(2.0), dbits(0.25), 1, 1, 0) == dbits(-2.75), "helper fmsub d");
        CHECK(xlt_fp_fma(dbits(1.5), dbits(2.0), dbits(0.25), 1, 2, 0) == dbits(-3.25), "helper fnmadd d");
        CHECK(xlt_fp_fma(dbits(1.5), dbits(2.0), dbits(0.25), 1, 3, 0) == dbits(2.75), "helper fnmsub d");
    }
    if (g_failures == 0)
        std::printf("p2_fmadd_test: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
