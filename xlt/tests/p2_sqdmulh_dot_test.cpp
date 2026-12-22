// SPDX-License-Identifier: MIT
/*
 * p2_sqdmulh_dot_test — verify decode, P2 interpreter, and LibXlt JIT for:
 *   - SQDMULH / SQRDMULH / SQRDMLAH / SQRDMLSH (vector & scalar, 3-same & indexed, H & S),
 *     including the exact t178ap instruction 0x4f40d0e1 (`sqrdmulh v1.8h, v7.8h, v0.h[0]`)
 *     and fused single-rounding saturation edge cases;
 *   - SDOT / UDOT (vector 2S/4S, 3-same & indexed including M=1 -> V16..V31).
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{

int checks = 0;
int failures = 0;

constexpr uint64_t pack4h(uint16_t a, uint16_t b, uint16_t c, uint16_t d)
{
    return static_cast<uint64_t>(a) | (static_cast<uint64_t>(b) << 16) |
           (static_cast<uint64_t>(c) << 32) | (static_cast<uint64_t>(d) << 48);
}

constexpr uint64_t pack2s(uint32_t a, uint32_t b)
{
    return static_cast<uint64_t>(a) | (static_cast<uint64_t>(b) << 32);
}

constexpr uint64_t pack8b(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3, uint8_t b4, uint8_t b5,
                          uint8_t b6, uint8_t b7)
{
    return static_cast<uint64_t>(b0) | (static_cast<uint64_t>(b1) << 8) |
           (static_cast<uint64_t>(b2) << 16) | (static_cast<uint64_t>(b3) << 24) |
           (static_cast<uint64_t>(b4) << 32) | (static_cast<uint64_t>(b5) << 40) |
           (static_cast<uint64_t>(b6) << 48) | (static_cast<uint64_t>(b7) << 56);
}

struct Case {
    const char *name;
    uint32_t word;
    unsigned dst_reg;
    unsigned rn_reg;
    unsigned rm_reg;
    xlt::VecReg rn_val;
    xlt::VecReg rm_val;
    xlt::VecReg dst_init;
    uint64_t exp_lo;
    uint64_t exp_hi;
};

void run_case(const Case &tc)
{
    const xlt::Insn insn = xlt::decode(0x24e10ca2cULL, tc.word);
    if (insn.unsupported) {
        std::fprintf(stderr, "FAIL: decode unsupported for %s (0x%08x)\n", tc.name, tc.word);
        checks++;
        failures++;
        return;
    }
    checks++;

    constexpr uint64_t kRamBase = 0x40000000ULL;
    constexpr uint64_t kRamSize = 0x10000ULL;
    std::vector<uint8_t> ram(kRamSize, 0);
    const uint32_t prog[2] = {tc.word, 0x14000000u}; /* insn; b . */
    std::memcpy(ram.data(), prog, sizeof(prog));

    for (int mode = 0; mode < 2; ++mode) {
        xlt::HostOps host{};
        host.ram = ram.data();
        host.ram_base = kRamBase;
        host.ram_size = kRamSize;

        xlt::CpuRegs regs{};
        regs.pc = kRamBase;
        regs.v[tc.dst_reg] = tc.dst_init;
        regs.v[tc.rn_reg] = tc.rn_val;
        regs.v[tc.rm_reg] = tc.rm_val;

        if (mode == 0) {
            /* P2 interpreter */
            xlt::P2Engine eng(&host, &regs);
            eng.make_current();
            eng.sysreg_write(0xc082, 0x300000ULL);
            std::string err;
            const int rc = eng.step_one(&err);
            eng.clear_current();
            if (rc != 0) {
                std::fprintf(stderr, "FAIL [P2] %s: rc=%d err=%s\n", tc.name, rc, err.c_str());
                checks++;
                failures++;
                continue;
            }
        } else {
            /* LibXlt JIT */
            xlt::LibXlt eng(host);
            std::string err;
            int reason = -1;
            const bool ok = eng.init(&err) && eng.add_vcpu(&regs) == 0 &&
                            eng.run_vcpu(0, 8, &reason, &err) == 0;
            if (!ok) {
                std::fprintf(stderr, "FAIL [JIT] %s: ok=%d reason=%d err=%s\n", tc.name, ok ? 1 : 0,
                             reason, err.c_str());
                checks++;
                failures++;
                continue;
            }
        }

        const xlt::VecReg got = regs.v[tc.dst_reg];
        const bool ok = (got.lo == tc.exp_lo && got.hi == tc.exp_hi);
        checks++;
        if (!ok) {
            std::fprintf(stderr,
                         "FAIL [%s] %s: got=(0x%016llx,0x%016llx) exp=(0x%016llx,0x%016llx)\n",
                         mode == 0 ? "P2" : "JIT", tc.name, (unsigned long long)got.lo,
                         (unsigned long long)got.hi, (unsigned long long)tc.exp_lo,
                         (unsigned long long)tc.exp_hi);
            failures++;
        }
    }
}

} // namespace

int main()
{
    const xlt::VecReg zero{0, 0};
    const xlt::VecReg dead{0xdeadbeefcafebabeULL, 0x1122334455667788ULL};

    /* 1. Exact t178ap instruction: 0x4f40d0e1 = sqrdmulh v1.8h, v7.8h, v0.h[0]
     *    v0.h[0] = 16384 (0.5 in Q15): sqrdmulh(x, 16384) = floor((x*32768 + 32768)/65536)
     *      x = 0x8000 (-32768) -> (-1073741824 + 32768)>>16 = -16384 (0xc000)
     *      x = 0x7fff (+32767) -> (1073709056 + 32768)>>16 = 16384 (0x4000)
     *      x = 1               -> (32768 + 32768)>>16 = 1
     *      x = -1              -> (-32768 + 32768)>>16 = 0
     *      x = 0x4000 (16384)  -> 8192 (0x2000)
     *      x = -16384 (0xc000) -> -8192 (0xe000)
     *      x = 3               -> (98304 + 32768)>>16 = 2
     *      x = -3              -> (-98304 + 32768)>>16 = -1 (0xffff) */
    run_case({
        "sqrdmulh_v8h_elem0_t178ap",
        0x4f40d0e1u,
        1, 7, 0,
        {pack4h(0x8000, 0x7fff, 1, 0xffff), pack4h(0x4000, 0xc000, 3, 0xfffd)},
        {pack4h(0x4000, 0x1234, 0x5678, 0x9abc), 0},
        dead,
        pack4h(0xc000, 0x4000, 1, 0),
        pack4h(0x2000, 0xe000, 2, 0xffff),
    });

    /* 2. SQDMULH v1.8h, v7.8h, v2.8h (3-same, including INT16_MIN*INT16_MIN sat -> 0x7fff
     *    and -1 * 1 -> -1 [no rounding bias!]) */
    run_case({
        "sqdmulh_v8h_3same",
        0x4e62b4e1u,
        1, 7, 2,
        {pack4h(0x8000, 0xffff, 0x4000, 0x7fff), pack4h(0x8000, 0x0001, 0, 0xc000)},
        {pack4h(0x8000, 0x0001, 0x4000, 0x7fff), pack4h(0x0001, 0x4000, 0x7fff, 0x4000)},
        dead,
        pack4h(0x7fff, 0xffff, 0x2000, 0x7ffe),
        pack4h(0xffff, 0x0000, 0x0000, 0xe000),
    });

    /* 3. SQDMULH v1.4s, v7.4s, v2.4s (32-bit S, including INT32_MIN*INT32_MIN sat -> 0x7fffffff) */
    run_case({
        "sqdmulh_v4s_3same",
        0x4ea2b4e1u,
        1, 7, 2,
        {pack2s(0x80000000u, 0xffffffffu), pack2s(0x40000000u, 0x7fffffffu)},
        {pack2s(0x80000000u, 0x00000001u), pack2s(0x40000000u, 0x7fffffffu)},
        dead,
        pack2s(0x7fffffffu, 0xffffffffu),
        pack2s(0x20000000u, 0x7ffffffeu),
    });

    /* 4. SQRDMULH v1.4s, v7.4s, v2.s[2] (32-bit indexed S, H=1 L=0 -> index 2) */
    run_case({
        "sqrdmulh_v4s_elem2",
        0x4f82d8e1u,
        1, 7, 2,
        {pack2s(0x80000000u, 0xffffffffu), pack2s(0x40000000u, 0x00000001u)},
        {pack2s(0x11111111u, 0x22222222u), pack2s(0x80000000u, 0x33333333u)},
        dead,
        pack2s(0x7fffffffu, 0x00000001u),
        pack2s(0xc0000000u, 0xffffffffu),
    });

    /* 5. Scalar SQRDMULH h1, h7, h2 (zero-extends upper bits!) */
    run_case({
        "sqrdmulh_h_scalar",
        0x7e62b4e1u,
        1, 7, 2,
        {pack4h(0x8000, 0x1111, 0x2222, 0x3333), 0xffffffffffffffffULL},
        {pack4h(0x8000, 0x4444, 0x5555, 0x6666), 0xffffffffffffffffULL},
        dead,
        0x7fffULL,
        0ULL,
    });

    /* 6. Scalar SQDMULH s1, s7, s2 */
    run_case({
        "sqdmulh_s_scalar",
        0x5ea2b4e1u,
        1, 7, 2,
        {pack2s(0x40000000u, 0xaaaaaaaaU), 0},
        {pack2s(0xc0000000u, 0xbbbbbbbbU), 0},
        dead,
        0xe0000000ULL,
        0ULL,
    });

    /* 7. Fused SQRDMLAH v1.8h, v7.8h, v2.8h:
     *    lane 0: acc=-32768, a=-32768, b=-32768 -> ((-32768<<16) + 2^31 + 32768)>>16 = 0 (fused!)
     *    lane 1: acc=+32767, a=+32767, b=+32767 -> sat +32767 (0x7fff)
     *    lane 2: acc=10,     a=0x4000, b=0x4000 -> 10 + 8192 = 8202
     *    lane 3: acc=-32760, a=0x4000, b=0xc000 -> -32760 - 8192 -> sat -32768 (0x8000) */
    run_case({
        "sqrdmlah_v8h_fused",
        0x6e4284e1u,
        1, 7, 2,
        {pack4h(0x8000, 0x7fff, 0x4000, 0x4000), pack4h(0, 0, 0, 0)},
        {pack4h(0x8000, 0x7fff, 0x4000, 0xc000), pack4h(0, 0, 0, 0)},
        {pack4h(0x8000, 0x7fff, 10, 0x8008), pack4h(1, 2, 3, 4)},
        pack4h(0x0000, 0x7fff, 8202, 0x8000),
        pack4h(1, 2, 3, 4),
    });

    /* 8. Fused SQRDMLSH v1.8h, v7.8h, v0.h[0] (indexed):
     *    v0.h[0] = -32768 (0x8000)
     *    lane 0: acc=+32767, a=-32768, b=-32768 -> ((32767<<16) - 2^31 + 32768)>>16 = -1 (0xffff)
     *    lane 1: acc=100,    a=0x4000, b=0x8000 -> 100 - (-16384) = 16484 */
    run_case({
        "sqrdmlsh_v8h_elem0_fused",
        0x6f40f0e1u,
        1, 7, 0,
        {pack4h(0x8000, 0x4000, 0, 0), 0},
        {pack4h(0x8000, 0, 0, 0), 0},
        {pack4h(0x7fff, 100, 5, 6), 0},
        pack4h(0xffff, 16484, 5, 6),
        0,
    });

    /* 9. Scalar SQRDMLAH h1, h7, v0.h[0] */
    run_case({
        "sqrdmlah_h_elem0_scalar",
        0x7f40d0e1u,
        1, 7, 0,
        {pack4h(0x8000, 0x1234, 0, 0), 0},
        {pack4h(0x8000, 0x5678, 0, 0), 0},
        {pack4h(0x8000, 0x9999, 0, 0), 0x1111},
        0ULL,
        0ULL,
    });

    /* 10. SDOT v1.4s, v7.16b, v2.16b */
    run_case({
        "sdot_v4s_3same",
        0x4e8294e1u,
        1, 7, 2,
        {pack8b(1, 2, 3, 4, 0xff, 0xfe, 0xfd, 0xfc), pack8b(10, -10, 20, -20, 0x80, 0x80, 0x80, 0x80)},
        {pack8b(1, 1, 1, 1, 1, 2, 3, 4), pack8b(1, 2, 3, 4, 0x80, 0x80, 0x80, 0x80)},
        {pack2s(100, 50), pack2s(0, 1)},
        pack2s(100 + 10, 50 - 30),
        pack2s(static_cast<uint32_t>(10 - 20 + 60 - 80), 1 + 4 * 128 * 128),
    });

    /* 11. UDOT v1.4s, v7.16b, v2.4b[2] (indexed, H=1 L=0 -> group 2 = bytes 8..11) */
    run_case({
        "udot_v4s_elem2",
        0x6f82e8e1u,
        1, 7, 2,
        {pack8b(1, 2, 3, 4, 200, 200, 200, 200), pack8b(0, 0, 0, 0, 255, 255, 255, 255)},
        {pack8b(0, 0, 0, 0, 0, 0, 0, 0), pack8b(2, 3, 4, 5, 0, 0, 0, 0)},
        {pack2s(10, 20), pack2s(30, 40)},
        pack2s(10 + 1 * 2 + 2 * 3 + 3 * 4 + 4 * 5, 20 + 200 * (2 + 3 + 4 + 5)),
        pack2s(30, 40 + 255 * (2 + 3 + 4 + 5)),
    });

    /* 12. SDOT v1.4s, v7.16b, v18.4b[0] (indexed with M=1 -> rm=18!) */
    run_case({
        "sdot_v4s_elem0_v18",
        0x4f92e0e1u,
        1, 7, 18,
        {pack8b(2, -3, 4, -5, 1, 1, 1, 1), zero.hi},
        {pack8b(10, 10, 10, 10, 0, 0, 0, 0), 0},
        {pack2s(100, 0), 0},
        pack2s(100 + (2 - 3 + 4 - 5) * 10, 40),
        0,
    });

    if (failures != 0) {
        std::fprintf(stderr, "p2_sqdmulh_dot_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_sqdmulh_dot_test: %d checks passed\n", checks);
    return 0;
}
