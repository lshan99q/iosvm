// SPDX-License-Identifier: MIT
/*
 * p2_fabd_test — verify decode, P2 interpreter, and JIT execution of FABD
 * (scalar S/D including 0x7ee0d52d = `fabd d13, d9, d0` hit in t178x, and
 * vector 2S/4S/2D).
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{

int checks = 0;
int failures = 0;

void check(bool cond, const char *what)
{
    checks++;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

uint64_t f64_bits(double v)
{
    uint64_t b = 0;
    std::memcpy(&b, &v, 8);
    return b;
}

uint32_t f32_bits(float v)
{
    uint32_t b = 0;
    std::memcpy(&b, &v, 4);
    return b;
}

} // namespace

int main()
{
    /* 1. Decode exact t178x instruction: 0x7ee0d52d = fabd d13, d9, d0 */
    {
        const xlt::Insn insn = xlt::decode(0x102d98a1cULL, 0x7ee0d52du);
        check(!insn.unsupported && insn.opcode == xlt::Opcode::kVecFpMinMax && insn.vec_op == 4,
              "decode 0x7ee0d52d (fabd d13, d9, d0)");
        check(insn.access_width == 8 && insn.access_count == 1 &&
                  insn.operands[0].vec == 13 && insn.operands[1].vec == 9 &&
                  insn.operands[2].vec == 0,
              "fabd d13, d9, d0 operands and width");
    }

    /* 2. Decode scalar S (0x7ea2d420 = fabd s0, s1, s2), vec 2S (0x2ea2d420),
     *    vec 4S (0x6ea2d420), vec 2D (0x6ee2d420), reject Q=0 sz=1 (0x2ee2d420). */
    {
        const auto s = xlt::decode(0, 0x7ea2d420u);
        check(!s.unsupported && s.vec_op == 4 && s.access_width == 4 && s.access_count == 1,
              "decode fabd s0, s1, s2");
        const auto v2s = xlt::decode(0, 0x2ea2d420u);
        check(!v2s.unsupported && v2s.vec_op == 4 && v2s.access_width == 4 && v2s.access_count == 2,
              "decode fabd v0.2s, v1.2s, v2.2s");
        const auto v4s = xlt::decode(0, 0x6ea2d420u);
        check(!v4s.unsupported && v4s.vec_op == 4 && v4s.access_width == 4 && v4s.access_count == 4,
              "decode fabd v0.4s, v1.4s, v2.4s");
        const auto v2d = xlt::decode(0, 0x6ee2d420u);
        check(!v2d.unsupported && v2d.vec_op == 4 && v2d.access_width == 8 && v2d.access_count == 2,
              "decode fabd v0.2d, v1.2d, v2.2d");
        const auto bad = xlt::decode(0, 0x2ee2d420u);
        check(bad.unsupported, "reject invalid Q=0 sz=1 fabd");
    }

    /* 3. Execute scalar D, scalar S, vector 4S, vector 2D via LibXlt JIT and P2 interpreter. */
    constexpr uint64_t kRamBase = 0x40000000ULL;
    std::vector<uint8_t> ram(0x10000, 0);
    const uint32_t code[] = {
        0x7ee0d52du, /* fabd d13, d9, d0 */
        0x7ea2d423u, /* fabd s3, s1, s2 */
        0x6ea5d484u, /* fabd v4.4s, v4.4s, v5.4s */
        0x6ee7d4c6u, /* fabd v6.2d, v6.2d, v7.2d */
        0x14000000u, /* b . */
    };
    std::memcpy(ram.data(), code, sizeof(code));

    xlt::HostOps host{};
    host.ram = ram.data();
    host.ram_base = kRamBase;
    host.ram_size = ram.size();

    auto init_regs = [](xlt::CpuRegs &r) {
        r = {};
        r.pc = kRamBase;
        /* fabd d13, d9, d0: |1.5 - 4.25| = 2.75, upper 64 bits cleared */
        r.v[9].lo = f64_bits(1.5);
        r.v[9].hi = 0xdeadbeefcafebabeULL;
        r.v[0].lo = f64_bits(4.25);
        r.v[13].hi = 0xffffffffffffffffULL;

        /* fabd s3, s1, s2: |-0.0f - +0.0f| = +0.0f (positive zero!), upper 96 bits cleared */
        r.v[1].lo = f32_bits(-0.0f);
        r.v[2].lo = f32_bits(0.0f);
        r.v[3].lo = 0xffffffffffffffffULL;
        r.v[3].hi = 0xffffffffffffffffULL;

        /* fabd v4.4s, v4.4s, v5.4s: [|1-3|=2, |-5-2|=7, |3.5-3.5|=0, |-Inf - 1|=+Inf] */
        r.v[4].lo = (uint64_t)f32_bits(1.0f) | ((uint64_t)f32_bits(-5.0f) << 32);
        r.v[4].hi = (uint64_t)f32_bits(3.5f) | ((uint64_t)f32_bits(-INFINITY) << 32);
        r.v[5].lo = (uint64_t)f32_bits(3.0f) | ((uint64_t)f32_bits(2.0f) << 32);
        r.v[5].hi = (uint64_t)f32_bits(3.5f) | ((uint64_t)f32_bits(1.0f) << 32);

        /* fabd v6.2d, v6.2d, v7.2d: [|-10.0 - (-2.5)| = 7.5, |NaN - 1.0| = qNaN] */
        r.v[6].lo = f64_bits(-10.0);
        r.v[6].hi = 0x7ff8000000001234ULL; /* qNaN */
        r.v[7].lo = f64_bits(-2.5);
        r.v[7].hi = f64_bits(1.0);
    };

    auto verify_regs = [&](const xlt::CpuRegs &r, const char *mode) {
        check(r.v[13].lo == f64_bits(2.75) && r.v[13].hi == 0,
              (std::string(mode) + ": fabd d13, d9, d0 == 2.75 & hi==0").c_str());
        check(r.v[3].lo == 0 && r.v[3].hi == 0,
              (std::string(mode) + ": fabd s3, -0.0, +0.0 == +0.0 & upper zeroed").c_str());
        check(r.v[4].lo == ((uint64_t)f32_bits(2.0f) | ((uint64_t)f32_bits(7.0f) << 32)) &&
                  r.v[4].hi == ((uint64_t)f32_bits(0.0f) | ((uint64_t)f32_bits(INFINITY) << 32)),
              (std::string(mode) + ": fabd v4.4s lanes").c_str());
        check(r.v[6].lo == f64_bits(7.5) && ((r.v[6].hi & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                  (r.v[6].hi & 0x000fffffffffffffULL) != 0,
              (std::string(mode) + ": fabd v6.2d lane0==7.5 & lane1==NaN").c_str());
    };

    /* Interpreter path */
    {
        xlt::CpuRegs r{};
        init_regs(r);
        xlt::P2Engine eng(&host, &r);
        eng.make_current();
        eng.sysreg_write(0xc082, 0x300000ULL); /* CPACR_EL1.FPEN = 3 */
        std::string err;
        bool step_ok = true;
        for (int i = 0; i < 4; ++i) {
            if (eng.step_one(&err) != 0) {
                step_ok = false;
                break;
            }
        }
        check(step_ok, "P2 interpreter executed 4 FABD instructions");
        verify_regs(r, "P2");
    }

    /* JIT path */
    {
        xlt::CpuRegs r{};
        init_regs(r);
        xlt::LibXlt lx(host);
        std::string err;
        check(lx.init(&err), "LibXlt::init");
        check(lx.add_vcpu(&r) == 0, "LibXlt::add_vcpu");
        int reason = -1;
        check(lx.run_vcpu(0, 16, &reason, &err) == 0, "LibXlt JIT executed FABD block");
        verify_regs(r, "JIT");
    }

    if (failures != 0) {
        std::fprintf(stderr, "p2_fabd_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_fabd_test: %d/%d checks passed\n", checks, checks);
    return 0;
}
