// SPDX-License-Identifier: MIT
/*
 * p2_scalar_veccmp_test — verify decode, P2 interpreter, and LibXlt JIT for
 * scalar AdvSIMD compare/neg/abs/shift-reg/sat/sq-unary forms (including exact
 * t178ab instruction 0x5ee13402 = `cmgt d2, d0, d1`) and 64-bit vector
 * upper-half zeroing.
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

void check(bool cond, const char *what)
{
    checks++;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

struct Case {
    const char *name;
    uint32_t word;
    xlt::VecReg v0;
    xlt::VecReg v1;
    uint64_t exp_lo;
    uint64_t exp_hi;
};

void run_case(const Case &tc)
{
    const xlt::Insn insn = xlt::decode(0x1ce88d70cULL, tc.word);
    if (insn.unsupported) {
        std::fprintf(stderr, "FAIL: decode unsupported for %s (0x%08x)\n", tc.name, tc.word);
        checks++;
        failures++;
        return;
    }
    checks++;

    constexpr uint64_t kRamBase = 0x40000000ULL;
    std::vector<uint8_t> ram(0x10000, 0);
    const uint32_t code[2] = {tc.word, 0x14000000u /* b . */};
    std::memcpy(ram.data(), code, sizeof(code));

    xlt::HostOps host{};
    host.ram = ram.data();
    host.ram_base = kRamBase;
    host.ram_size = ram.size();

    auto init_regs = [&](xlt::CpuRegs &r) {
        r = {};
        r.pc = kRamBase;
        r.v[0] = tc.v0;
        r.v[1] = tc.v1;
        r.v[2] = {0xdeadbeefdeadbeefULL, 0xcafebabecafebabeULL};
    };

    /* P2 interpreter path */
    {
        xlt::CpuRegs r{};
        init_regs(r);
        xlt::P2Engine eng(&host, &r);
        eng.make_current();
        eng.sysreg_write(0xc082, 0x300000ULL); /* CPACR_EL1.FPEN = 3 */
        std::string err;
        const int rc = eng.step_one(&err);
        if (rc != 0 || r.v[2].lo != tc.exp_lo || r.v[2].hi != tc.exp_hi) {
            std::fprintf(stderr,
                         "FAIL P2 %s (0x%08x): rc=%d err=%s got={0x%016llx,0x%016llx} "
                         "exp={0x%016llx,0x%016llx}\n",
                         tc.name, tc.word, rc, err.c_str(),
                         static_cast<unsigned long long>(r.v[2].lo),
                         static_cast<unsigned long long>(r.v[2].hi),
                         static_cast<unsigned long long>(tc.exp_lo),
                         static_cast<unsigned long long>(tc.exp_hi));
            failures++;
        }
        checks++;
    }

    /* LibXlt JIT path */
    {
        xlt::CpuRegs r{};
        init_regs(r);
        xlt::LibXlt lx(host);
        std::string err;
        int reason = -1;
        bool ok = lx.init(&err) && lx.add_vcpu(&r) == 0 && lx.run_vcpu(0, 8, &reason, &err) == 0;
        if (!ok || r.v[2].lo != tc.exp_lo || r.v[2].hi != tc.exp_hi) {
            std::fprintf(stderr,
                         "FAIL JIT %s (0x%08x): ok=%d reason=%d err=%s got={0x%016llx,0x%016llx} "
                         "exp={0x%016llx,0x%016llx}\n",
                         tc.name, tc.word, ok ? 1 : 0, reason, err.c_str(),
                         static_cast<unsigned long long>(r.v[2].lo),
                         static_cast<unsigned long long>(r.v[2].hi),
                         static_cast<unsigned long long>(tc.exp_lo),
                         static_cast<unsigned long long>(tc.exp_hi));
            failures++;
        }
        checks++;
    }
}

} // namespace

int main()
{
    constexpr uint64_t kAll = 0xffffffffffffffffULL;
    constexpr uint64_t kJunkHi = 0x1122334455667788ULL;
    constexpr uint64_t kJunkHi2 = 0x1122334455667788ULL; /* equal hi to catch missing clear_hi! */

    /* Exact t178ab encoding metadata check */
    {
        const xlt::Insn insn = xlt::decode(0x1ce88d70cULL, 0x5ee13402u);
        check(!insn.unsupported && insn.opcode == xlt::Opcode::kVecCmp && insn.vec_op == 2 &&
                  insn.access_width == 8 && insn.access_count == 1 &&
                  insn.operands[0].vec == 2 && insn.operands[1].vec == 0 &&
                  insn.operands[2].vec == 1,
              "decode 0x5ee13402 (cmgt d2, d0, d1)");
    }

    const Case cases[] = {
        /* Scalar D compares (reg-reg) */
        {"cmgt d2,d0,d1 (true)",  0x5ee13402u, {5ULL, kJunkHi}, {static_cast<uint64_t>(-3LL), kJunkHi2}, kAll, 0},
        {"cmgt d2,d0,d1 (false)", 0x5ee13402u, {static_cast<uint64_t>(-3LL), kJunkHi}, {5ULL, kJunkHi2}, 0, 0},
        {"cmeq d2,d0,d1 (true)",  0x7ee18c02u, {42ULL, kJunkHi}, {42ULL, kJunkHi2}, kAll, 0},
        {"cmeq d2,d0,d1 (false)", 0x7ee18c02u, {42ULL, kJunkHi}, {43ULL, kJunkHi2}, 0, 0},
        {"cmge d2,d0,d1 (eq)",    0x5ee13c02u, {static_cast<uint64_t>(-10LL), kJunkHi}, {static_cast<uint64_t>(-10LL), kJunkHi2}, kAll, 0},
        {"cmhi d2,d0,d1 (true)",  0x7ee13402u, {0x8000000000000000ULL, kJunkHi}, {1ULL, kJunkHi2}, kAll, 0},
        {"cmhs d2,d0,d1 (true)",  0x7ee13c02u, {0x8000000000000000ULL, kJunkHi}, {0x8000000000000000ULL, kJunkHi2}, kAll, 0},
        {"cmtst d2,d0,d1 (true)", 0x5ee18c02u, {0x00ff0000ULL, kJunkHi}, {0x00010000ULL, kJunkHi2}, kAll, 0},
        {"cmtst d2,d0,d1 (false)",0x5ee18c02u, {0x00ff0000ULL, kJunkHi}, {0x000000ffULL, kJunkHi2}, 0, 0},

        /* Scalar D compares (reg-#0) */
        {"cmeq d2,d0,#0 (true)",  0x5ee09802u, {0ULL, 0ULL}, {0, 0}, kAll, 0},
        {"cmeq d2,d0,#0 (false)", 0x5ee09802u, {1ULL, 0ULL}, {0, 0}, 0, 0},
        {"cmge d2,d0,#0 (true)",  0x7ee08802u, {0ULL, kJunkHi}, {0, 0}, kAll, 0},
        {"cmge d2,d0,#0 (false)", 0x7ee08802u, {static_cast<uint64_t>(-1LL), kJunkHi}, {0, 0}, 0, 0},
        {"cmgt d2,d0,#0 (true)",  0x5ee08802u, {1ULL, kJunkHi}, {0, 0}, kAll, 0},
        {"cmgt d2,d0,#0 (false)", 0x5ee08802u, {0ULL, kJunkHi}, {0, 0}, 0, 0},
        {"cmle d2,d0,#0 (true)",  0x7ee09802u, {0ULL, kJunkHi}, {0, 0}, kAll, 0},
        {"cmle d2,d0,#0 (false)", 0x7ee09802u, {7ULL, kJunkHi}, {0, 0}, 0, 0},
        {"cmlt d2,d0,#0 (true)",  0x5ee0a802u, {static_cast<uint64_t>(-5LL), kJunkHi}, {0, 0}, kAll, 0},
        {"cmlt d2,d0,#0 (false)", 0x5ee0a802u, {0ULL, kJunkHi}, {0, 0}, 0, 0},

        /* 64-bit vector compare & neg & add must clear upper 64 bits */
        {"cmeq v2.2s,v0.2s,v1.2s", 0x2ea18c02u, {0x0000000200000001ULL, kJunkHi}, {0x0000000900000001ULL, kJunkHi2}, 0x00000000ffffffffULL, 0},
        {"neg v2.2s,v0.2s",        0x2ea0b802u, {0x0000000300000001ULL, kJunkHi}, {0, 0}, 0xfffffffdffffffffULL, 0},
        {"add v2.2s,v0.2s,v1.2s",  0x0ea18402u, {0x0000000200000001ULL, kJunkHi}, {0x0000000300000004ULL, kJunkHi2}, 0x0000000500000005ULL, 0},

        /* Scalar D neg/abs */
        {"neg d2,d0",              0x7ee0b802u, {42ULL, kJunkHi}, {0, 0}, static_cast<uint64_t>(-42LL), 0},
        {"abs d2,d0",              0x5ee0b802u, {static_cast<uint64_t>(-1234567890123LL), kJunkHi}, {0, 0}, 1234567890123ULL, 0},

        /* Scalar D variable shift (ushl/sshl) */
        {"ushl d2,d0,d1 (left)",   0x7ee14402u, {0x0000000000000011ULL, kJunkHi}, {4ULL, kJunkHi2}, 0x110ULL, 0},
        {"ushl d2,d0,d1 (right)",  0x7ee14402u, {0x8000000000000000ULL, kJunkHi}, {static_cast<uint64_t>(-4LL) & 0xffULL, kJunkHi2}, 0x0800000000000000ULL, 0},
        {"sshl d2,d0,d1 (right)",  0x5ee14402u, {0x8000000000000000ULL, kJunkHi}, {static_cast<uint64_t>(-4LL) & 0xffULL, kJunkHi2}, 0xf800000000000000ULL, 0},

        /* Scalar saturating add/sub (d, s, b) */
        {"sqadd d2,d0,d1 (sat)",   0x5ee10c02u, {0x7fffffffffffffffULL, kJunkHi}, {10ULL, kJunkHi2}, 0x7fffffffffffffffULL, 0},
        {"uqadd d2,d0,d1 (sat)",   0x7ee10c02u, {0xfffffffffffffffeULL, kJunkHi}, {10ULL, kJunkHi2}, 0xffffffffffffffffULL, 0},
        {"sqsub d2,d0,d1 (sat)",   0x5ee12c02u, {0x8000000000000000ULL, kJunkHi}, {5ULL, kJunkHi2}, 0x8000000000000000ULL, 0},
        {"uqsub d2,d0,d1 (sat)",   0x7ee12c02u, {5ULL, kJunkHi}, {10ULL, kJunkHi2}, 0ULL, 0},
        {"sqadd s2,s0,s1 (sat)",   0x5ea10c02u, {0xdeadbeef7fffffffULL, kJunkHi}, {0x1234567800000005ULL, kJunkHi2}, 0x000000007fffffffULL, 0},
        {"uqsub b2,b0,b1 (sat)",   0x7e212c02u, {0xffffffffffffff05ULL, kJunkHi}, {0xffffffffffffff0aULL, kJunkHi2}, 0x0000000000000000ULL, 0},

        /* Scalar saturating unary (sqabs/sqneg d, h, s) */
        {"sqabs d2,d0 (min)",      0x5ee07802u, {0x8000000000000000ULL, kJunkHi}, {0, 0}, 0x7fffffffffffffffULL, 0},
        {"sqneg d2,d0 (min)",      0x7ee07802u, {0x8000000000000000ULL, kJunkHi}, {0, 0}, 0x7fffffffffffffffULL, 0},
        {"sqabs h2,h0 (min)",      0x5e607802u, {0xffffffffffff8000ULL, kJunkHi}, {0, 0}, 0x0000000000007fffULL, 0},
        {"sqneg s2,s0 (min)",      0x7ea07802u, {0xffffffff80000000ULL, kJunkHi}, {0, 0}, 0x000000007fffffffULL, 0},
    };

    for (const auto &tc : cases)
        run_case(tc);

    std::printf("p2_scalar_veccmp_test: %d/%d PASS\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
