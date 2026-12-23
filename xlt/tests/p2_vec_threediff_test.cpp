// SPDX-License-Identifier: MIT
/*
 * p2_vec_threediff_test.cpp — AdvSIMD Three Different instructions:
 * SUBHN/SUBHN2/RSUBHN/RSUBHN2, SABDL/UABDL/SABAL/UABAL (+*2),
 * SQDMULL/SQDMLAL/SQDMLSL (+*2, indexed, scalar) on both P2 and JIT.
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

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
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

void run_one(const char *name, bool jit, uint32_t insn, CpuRegs &regs)
{
    uint8_t *ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (!ram)
        std::abort();
    std::memcpy(ram + (kCode - kRamBase), &insn, 4);
    std::memcpy(ram + (kCode + 4 - kRamBase), &kHlt, 4);

    HostOps ops{};
    ops.ram = ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.semihost = semihost;
    ops.fatal = fatal;

    regs.pc = kCode;
    regs.sp = kRamBase + 0x80000;
    regs.halted = 0;

    setenv("XLT_CACHE", "off", 1);
    unsetenv("XLT_JIT_MMU");
    if (jit) {
        setenv("XLT_JIT_THRESHOLD", "1", 1);
        unsetenv("XLT_P2_FORCE");
    } else {
        unsetenv("XLT_JIT_THRESHOLD");
        setenv("XLT_P2_FORCE", "1", 1);
    }

    LibXlt lib(ops);
    std::string err;
    CHECK(lib.init(&err));
    Stats stats{};
    const int rc = lib.run(&regs, 100, false, &stats, &err);
    if (rc != 0 || !err.empty())
        std::fprintf(stderr, "%s (%s): rc=%d err=[%s]\n", name, jit ? "JIT" : "P2", rc,
                     err.c_str());
    CHECK(rc == 0);
    CHECK(err.empty());
    CHECK(regs.halted != 0);
    if (jit)
        CHECK(stats.blocks_executed > 0);
    std::free(ram);
}

void run_suite(bool jit)
{
    /* 1. Exact iOS 27 faulting insn: subhn v6.8b, v4.8h, v6.8h (0x0e266086) */
    {
        CpuRegs r{};
        /* v4.8h = [0x0300, 0x0000, 0x8000, 0xffff | 0x1234, 0x0080, 0x0100, 0xabcd] */
        r.v[4].lo = 0xffff800000000300ull;
        r.v[4].hi = 0xabcd010000801234ull;
        /* v6.8h = [0x0100, 0x0001, 0x0001, 0x00ff | 0x0234, 0x0081, 0x0100, 0x00cd] */
        r.v[6].lo = 0x00ff000100010100ull;
        r.v[6].hi = 0x00cd010000810234ull;
        run_one("subhn 8b", jit, 0x0e266086u, r);
        /* diffs:
         *   0x0300 - 0x0100 = 0x0200 -> 0x02
         *   0x0000 - 0x0001 = 0xffff -> 0xff
         *   0x8000 - 0x0001 = 0x7fff -> 0x7f
         *   0xffff - 0x00ff = 0xff00 -> 0xff
         *   0x1234 - 0x0234 = 0x1000 -> 0x10
         *   0x0080 - 0x0081 = 0xffff -> 0xff
         *   0x0100 - 0x0100 = 0x0000 -> 0x00
         *   0xabcd - 0x00cd = 0xab00 -> 0xab */
        CHECK(r.v[6].lo == 0xab00ff10ff7fff02ull);
        CHECK(r.v[6].hi == 0ull); /* 64-bit dest zeroes upper 64 bits */
    }

    /* 2. subhn2 v6.16b, v4.8h, v5.8h (0x4e256086): preserves v6.lo */
    {
        CpuRegs r{};
        r.v[6].lo = 0x1122334455667788ull;
        r.v[6].hi = 0xdeadbeefcafebabeull;
        r.v[4].lo = 0x0500040003000200ull;
        r.v[4].hi = 0x0900080007000600ull;
        r.v[5].lo = 0x0100010001000100ull;
        r.v[5].hi = 0x0100010001000100ull;
        run_one("subhn2 16b", jit, 0x4e256086u, r);
        CHECK(r.v[6].lo == 0x1122334455667788ull);
        CHECK(r.v[6].hi == 0x0807060504030201ull);
    }

    /* 3. rsubhn v0.4h, v1.4s, v2.4s (0x2e626020) + rsubhn2 v0.8h (0x6e626020) */
    {
        CpuRegs r{};
        r.v[0].hi = 0xfeedfacecafebeefull;
        r.v[1].lo = (0x00008000ull << 32) | 0x00018000ull;
        r.v[1].hi = (0x00000000ull << 32) | 0x00007fffull;
        r.v[2].lo = (0x00000000ull << 32) | 0x00000000ull;
        r.v[2].hi = (0x00008001ull << 32) | 0x00000000ull;
        run_one("rsubhn 4h", jit, 0x2e626020u, r);
        /* lane0: 0x00018000 + 0x8000 = 0x00020000 -> 0x0002
         * lane1: 0x00008000 + 0x8000 = 0x00010000 -> 0x0001
         * lane2: 0x00007fff + 0x8000 = 0x0000ffff -> 0x0000
         * lane3: 0x00000000 - 0x00008001 + 0x8000 = 0xffffffff -> 0xffff */
        CHECK(r.v[0].lo == 0xffff000000010002ull);
        CHECK(r.v[0].hi == 0ull);

        r.v[0].lo = 0x123456789abcdef0ull;
        run_one("rsubhn2 8h", jit, 0x6e626020u, r);
        CHECK(r.v[0].lo == 0x123456789abcdef0ull);
        CHECK(r.v[0].hi == 0xffff000000010002ull);
    }

    /* 4. rsubhn v0.2s, v1.2d, v2.2d (0x2ea26020) */
    {
        CpuRegs r{};
        r.v[1].lo = 0x0000000000000000ull;
        r.v[2].lo = 0x0000000080000001ull; /* diff = -1 -> hi32 = 0xffffffff */
        r.v[1].hi = 0x0000000580000000ull;
        r.v[2].hi = 0x0000000200000000ull; /* diff+0x80000000 = 0x00000004_00000000 -> 4 */
        run_one("rsubhn 2s", jit, 0x2ea26020u, r);
        CHECK(r.v[0].lo == ((4ull << 32) | 0xffffffffull));
        CHECK(r.v[0].hi == 0ull);
    }

    /* 5. sabdl/sabdl2, uabdl/uabdl2, sabal/sabal2, uabal/uabal2 */
    {
        CpuRegs r{};
        /* v1.8b = [-128(0x80), 10, -5(0xfb), 127, 0, 0, 0, 0] */
        r.v[1].lo = 0x000000007ffb0a80ull;
        /* v2.8b = [ 127(0x7f), -10(0xf6), 5, -128(0x80), 0, 0, 0, 0] */
        r.v[2].lo = 0x000000008005f67full;
        run_one("sabdl 8h", jit, 0x0e227020u, r);
        /* abs diffs: 255(0x00ff), 20(0x0014), 10(0x000a), 255(0x00ff) */
        CHECK(r.v[0].lo == 0x00ff000a001400ffull);
        CHECK(r.v[0].hi == 0ull);

        /* uabal v0.8h, v1.8b, v2.8b (0x2e225020): unsigned abs diff + old v0 */
        r.v[0].lo = 0x0001000200030004ull;
        r.v[0].hi = 0x0000000000000000ull;
        /* unsigned diffs: |0x80-0x7f|=1, |0x0a-0xf6|=0xec(236), |0xfb-0x05|=0xf6(246), |0x7f-0x80|=1 */
        run_one("uabal 8h", jit, 0x2e225020u, r);
        CHECK(r.v[0].lo == 0x000200f800ef0005ull);
        CHECK(r.v[0].hi == 0ull);
    }
    {
        /* sabal2 v0.2d, v1.4s, v2.4s (0x4ea25020) */
        CpuRegs r{};
        r.v[0].lo = 100ull;
        r.v[0].hi = 200ull;
        r.v[1].hi = (0x80000000ull << 32) | 0x00000005ull; /* lane2=5, lane3=INT32_MIN */
        r.v[2].hi = (0x7fffffffull << 32) | 0xfffffffbull; /* lane2=-5, lane3=INT32_MAX */
        run_one("sabal2 2d", jit, 0x4ea25020u, r);
        CHECK(r.v[0].lo == 110ull);
        CHECK(r.v[0].hi == 200ull + 0xffffffffull);
    }

    /* 6. sqdmull (vector, *2, indexed, scalar) + saturation on INT_MIN * INT_MIN */
    {
        CpuRegs r{};
        /* v1.4h = [-32768(0x8000), 1000, -1000, 32767] */
        r.v[1].lo = 0x7ffffc1803e88000ull;
        /* v2.4h = [-32768(0x8000), 2000,  2000,     2] */
        r.v[2].lo = 0x000207d007d08000ull;
        run_one("sqdmull 4s", jit, 0x0e62d020u, r);
        /* lane0: 2*(-32768)*(-32768) = 2^31 -> sat 0x7fffffff
         * lane1: 2*1000*2000 = 4000000 (0x003d0900)
         * lane2: 2*(-1000)*2000 = -4000000 (0xffc2f700)
         * lane3: 2*32767*2 = 131068 (0x0001fffc) */
        CHECK(r.v[0].lo == ((0x003d0900ull << 32) | 0x7fffffffull));
        CHECK(r.v[0].hi == ((0x0001fffcull << 32) | 0xffc2f700ull));
    }
    {
        /* sqdmull v0.4s, v1.4h, v2.h[3] (0x0f72b020) */
        CpuRegs r{};
        r.v[1].lo = 0x0004000300020001ull;
        r.v[2].lo = 0x000a000000000000ull; /* h[3] = 10 */
        run_one("sqdmull indexed", jit, 0x0f72b020u, r);
        CHECK(r.v[0].lo == ((40ull << 32) | 20ull));
        CHECK(r.v[0].hi == ((80ull << 32) | 60ull));
    }
    {
        /* sqdmull s0, h1, h2 (0x5e62d020) — scalar, zeroes upper 96 bits */
        CpuRegs r{};
        r.v[0].lo = 0xffffffffffffffffull;
        r.v[0].hi = 0xffffffffffffffffull;
        r.v[1].lo = 0x8000ull;
        r.v[2].lo = 0x8000ull;
        run_one("sqdmull scalar s", jit, 0x5e62d020u, r);
        CHECK(r.v[0].lo == 0x7fffffffull);
        CHECK(r.v[0].hi == 0ull);
    }
    {
        /* sqdmull d0, s1, v2.s[1] (0x5fa2b020) — scalar 64-bit indexed */
        CpuRegs r{};
        r.v[0].hi = 0xdeadbeefull;
        r.v[1].lo = 0x80000000ull;
        r.v[2].lo = 0x8000000000000000ull; /* s[1] = INT32_MIN */
        run_one("sqdmull scalar d indexed", jit, 0x5fa2b020u, r);
        CHECK(r.v[0].lo == 0x7fffffffffffffffull);
        CHECK(r.v[0].hi == 0ull);
    }

    /* 7. sqdmlal / sqdmlsl — single saturation: acc(-1) + 2*(-32768)*(-32768) = INT32_MAX (NO premature sat!) */
    {
        CpuRegs r{};
        r.v[0].lo = (0x7ffffff0ull << 32) | 0xffffffffull; /* lane0=-1, lane1=INT32_MAX-15 */
        r.v[0].hi = 0ull;
        r.v[1].lo = 0x00000000000a8000ull; /* lane0=-32768, lane1=10 */
        r.v[2].lo = 0x00000000000a8000ull; /* lane0=-32768, lane1=10 */
        run_one("sqdmlal 4s", jit, 0x0e629020u, r);
        /* lane0: -1 + 2^31 = 0x7fffffff
         * lane1: (INT32_MAX-15) + 200 -> sat 0x7fffffff */
        CHECK(r.v[0].lo == 0x7fffffff7fffffffull);
        CHECK(r.v[0].hi == 0ull);

        /* sqdmlal with acc = -100 and 2*(-32768)*(-32768) = 2^31: exact = 2^31 - 100 (NOT 0x7fffffff-100!) */
        r.v[0].lo = static_cast<uint32_t>(-100);
        run_one("sqdmlal single-sat", jit, 0x0e629020u, r);
        CHECK(static_cast<uint32_t>(r.v[0].lo) == static_cast<uint32_t>(0x80000000u - 100u));
    }
    {
        /* sqdmlsl d0, s1, s2 (0x5ea2b020) — scalar 64-bit sub-accumulate with sat */
        CpuRegs r{};
        r.v[0].lo = 0x8000000000000005ull; /* INT64_MIN + 5 */
        r.v[0].hi = 0x12345678ull;
        r.v[1].lo = 1000ull;
        r.v[2].lo = 1000ull; /* prod = 2,000,000 -> underflows INT64_MIN */
        run_one("sqdmlsl scalar d", jit, 0x5ea2b020u, r);
        CHECK(r.v[0].lo == 0x8000000000000000ull);
        CHECK(r.v[0].hi == 0ull);
    }

    /* 8. Halving add/sub: SHADD/UHADD/SRHADD/URHADD/SHSUB/UHSUB */
    {
        /* shadd v0.8b, v1.8b, v2.8b (0x0e220420) */
        CpuRegs r{};
        r.v[0].hi = 0xfeedfaceull;
        r.v[1].lo = 0x00000000807f01ffull; /* -1, 1, 127, -128 */
        r.v[2].lo = 0x00000000807f0000ull; /*  0, 0, 127, -128 */
        run_one("shadd 8b", jit, 0x0e220420u, r);
        /* (-1+0)>>1=-1(0xff), (1+0)>>1=0, (127+127)>>1=127(0x7f), (-128-128)>>1=-128(0x80) */
        CHECK(r.v[0].lo == 0x00000000807f00ffull);
        CHECK(r.v[0].hi == 0ull);

        /* uhadd v0.16b, v1.16b, v2.16b (0x6e220420) */
        r.v[1].lo = 0x000000000000ffffull; /* 255, 255 */
        r.v[2].lo = 0x00000000000001ffull; /* 255, 1 */
        r.v[1].hi = 0x0000000000000005ull;
        r.v[2].hi = 0x0000000000000002ull;
        run_one("uhadd 16b", jit, 0x6e220420u, r);
        /* (255+255)>>1=255(0xff), (255+1)>>1=128(0x80); hi: (5+2)>>1=3 */
        CHECK(r.v[0].lo == 0x00000000000080ffull);
        CHECK(r.v[0].hi == 0x0000000000000003ull);

        /* srhadd v0.4h, v1.4h, v2.4h (0x0e621420) */
        r.v[1].lo = 0x0000ffff00017fffull; /* 32767, 1, -1, 0 */
        r.v[2].lo = 0x0000000000007fffull; /* 32767, 0,  0, 0 */
        run_one("srhadd 4h", jit, 0x0e621420u, r);
        /* (32767+32767+1)>>1=32767, (1+0+1)>>1=1, (-1+0+1)>>1=0, 0 */
        CHECK(r.v[0].lo == 0x0000000000017fffull);
        CHECK(r.v[0].hi == 0ull);

        /* urhadd v0.8h, v1.8h, v2.8h (0x6e621420) */
        r.v[1].lo = 0x000000000003ffffull; /* 65535, 3 */
        r.v[2].lo = 0x000000000002ffffull; /* 65535, 2 */
        r.v[1].hi = 0; r.v[2].hi = 0;
        run_one("urhadd 8h", jit, 0x6e621420u, r);
        /* (65535+65535+1)>>1=65535, (3+2+1)>>1=3 */
        CHECK(r.v[0].lo == 0x000000000003ffffull);
        CHECK(r.v[0].hi == 0ull);

        /* shsub v0.2s, v1.2s, v2.2s (0x0ea22420) */
        r.v[1].lo = (0x80000000ull << 32) | 0x00000000ull; /* 0, INT32_MIN */
        r.v[2].lo = (0x7fffffffull << 32) | 0x00000001ull; /* 1, INT32_MAX */
        run_one("shsub 2s", jit, 0x0ea22420u, r);
        /* (0-1)>>1=-1(0xffffffff); (-2^31 - (2^31-1))>>1 = (-2^32+1)>>1 = -2^31 (0x80000000) */
        CHECK(r.v[0].lo == ((0x80000000ull << 32) | 0xffffffffull));
        CHECK(r.v[0].hi == 0ull);

        /* uhsub v0.4s, v1.4s, v2.4s (0x6ea22420) */
        r.v[1].lo = (0x00000000ull << 32) | 0x00000000ull; /* 0, 0 */
        r.v[2].lo = (0x00000003ull << 32) | 0x00000001ull; /* 1, 3 */
        r.v[1].hi = 10ull; r.v[2].hi = 3ull;
        run_one("uhsub 4s", jit, 0x6ea22420u, r);
        /* floor((0-1)/2)=-1(0xffffffff), floor((0-3)/2)=-2(0xfffffffe), floor((10-3)/2)=3 */
        CHECK(r.v[0].lo == ((0xfffffffeull << 32) | 0xffffffffull));
        CHECK(r.v[0].hi == 3ull);
    }
}

} // namespace

int main()
{
    run_suite(false);
    run_suite(true);
    if (g_failures == 0) {
        std::printf("p2_vec_threediff_test: PASS (%d checks)\n", g_checks);
        return 0;
    }
    std::printf("p2_vec_threediff_test: FAIL (%d of %d checks)\n", g_failures, g_checks);
    return 1;
}
