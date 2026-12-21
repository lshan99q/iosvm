// SPDX-License-Identifier: MIT
/*
 * p2_vec_shift_test — verify decode, P2 interpreter, and LibXlt JIT for
 * URSRA (including exact t178ad instruction 0x6f183463 = `ursra v3.8h, v3.8h, #8`),
 * SQSHRUN/SQRSHRUN/SQSHRUN2, SQSHL/UQSHL/SQSHLU (imm), and
 * URSHL/SRSHL/UQSHL/SQSHL/UQRSHL/SQRSHL (reg, vector & scalar D).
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

constexpr uint64_t pack4h(uint16_t a, uint16_t b, uint16_t c, uint16_t d)
{
    return static_cast<uint64_t>(a) | (static_cast<uint64_t>(b) << 16) |
           (static_cast<uint64_t>(c) << 32) | (static_cast<uint64_t>(d) << 48);
}

constexpr uint64_t pack2s(uint32_t a, uint32_t b)
{
    return static_cast<uint64_t>(a) | (static_cast<uint64_t>(b) << 32);
}

struct Case {
    const char *name;
    uint32_t word;
    unsigned dst_reg;
    xlt::VecReg v0;
    xlt::VecReg v1;
    xlt::VecReg dst_init;
    uint64_t exp_lo;
    uint64_t exp_hi;
};

void run_case(const Case &tc)
{
    const xlt::Insn insn = xlt::decode(0x195fea894ULL, tc.word);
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
        r.v[tc.dst_reg] = tc.dst_init;
    };

    /* P2 interpreter path */
    {
        xlt::CpuRegs r{};
        init_regs(r);
        xlt::P2Engine eng(&host, &r);
        eng.make_current();
        eng.sysreg_write(0xc082, 0x300000ULL);
        std::string err;
        const int rc = eng.step_one(&err);
        if (rc != 0 || r.v[tc.dst_reg].lo != tc.exp_lo || r.v[tc.dst_reg].hi != tc.exp_hi) {
            std::fprintf(stderr,
                         "FAIL P2 %s (0x%08x): rc=%d err=%s got={0x%016llx,0x%016llx} "
                         "exp={0x%016llx,0x%016llx}\n",
                         tc.name, tc.word, rc, err.c_str(),
                         static_cast<unsigned long long>(r.v[tc.dst_reg].lo),
                         static_cast<unsigned long long>(r.v[tc.dst_reg].hi),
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
        if (!ok || r.v[tc.dst_reg].lo != tc.exp_lo || r.v[tc.dst_reg].hi != tc.exp_hi) {
            std::fprintf(stderr,
                         "FAIL JIT %s (0x%08x): ok=%d reason=%d err=%s got={0x%016llx,0x%016llx} "
                         "exp={0x%016llx,0x%016llx}\n",
                         tc.name, tc.word, ok ? 1 : 0, reason, err.c_str(),
                         static_cast<unsigned long long>(r.v[tc.dst_reg].lo),
                         static_cast<unsigned long long>(r.v[tc.dst_reg].hi),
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
    constexpr uint64_t kJunk = 0x1122334455667788ULL;

    /* Exact t178ad encoding check */
    {
        const xlt::Insn insn = xlt::decode(0x195fea894ULL, 0x6f183463u);
        check(!insn.unsupported && insn.opcode == xlt::Opcode::kVecShiftImm && insn.vec_op == 16 &&
                  insn.access_width == 2 && insn.access_count == 8 &&
                  insn.operands[0].vec == 3 && insn.operands[1].vec == 3 &&
                  insn.operands[2].imm == 8,
              "decode 0x6f183463 (ursra v3.8h, v3.8h, #8)");
    }

    const Case cases[] = {
        /* Exact t178ad instruction: ursra v3.8h, v3.8h, #8
         * lane x -> (x + ((x + 128) >> 8)) & 0xffff */
        {"t178ad ursra v3.8h,v3.8h,#8", 0x6f183463u, 3, {}, {},
         {pack4h(0x0180u, 0x017fu, 0xff80u, 0x0080u), pack4h(0x007fu, 0x0280u, 0xffffu, 0x0000u)},
         pack4h(0x0182u, 0x0180u, 0x0080u, 0x0081u), pack4h(0x007fu, 0x0283u, 0x00ffu, 0x0000u)},

        {"ursra v2.4h,v0.4h,#4", 0x2f1c3402u, 2,
         {pack4h(0x0018u, 0x0017u, 0x00f8u, 0x0008u), kJunk}, {},
         {pack4h(10, 20, 30, 40), kJunk},
         pack4h(12, 21, 46, 41), 0},

        {"ursra d2,d0,#4", 0x7f7c3402u, 2,
         {0x18ULL, kJunk}, {}, {100ULL, kJunk}, 102ULL, 0},

        /* SQSHRUN / SQRSHRUN / SQSHRUN2 */
        {"sqshrun v2.4h,v0.4s,#4", 0x2f1c8402u, 2,
         {pack2s(static_cast<uint32_t>(-100), 0x00000028u), pack2s(0x00200000u, 0x0000010fu)}, {},
         {kJunk, kJunk},
         pack4h(0, 2, 0xffffu, 0x10u), 0},

        {"sqrshrun v2.4h,v0.4s,#4", 0x2f1c8c02u, 2,
         {pack2s(static_cast<uint32_t>(-100), 0x00000028u), pack2s(0x00200000u, 0x00000027u)}, {},
         {kJunk, kJunk},
         pack4h(0, 3, 0xffffu, 2), 0},

        {"sqshrun2 v2.8h,v0.4s,#4", 0x6f1c8402u, 2,
         {pack2s(static_cast<uint32_t>(-5), 0x00000050u), pack2s(0x00100000u, 0x00000010u)}, {},
         {0xaabbccddeeff0011ULL, kJunk},
         0xaabbccddeeff0011ULL, pack4h(0, 5, 0xffffu, 1)},

        /* SQSHL / UQSHL / SQSHLU (imm) */
        {"sqshl v2.4s,v0.4s,#4", 0x4f247402u, 2,
         {pack2s(1, 0x10000000u), pack2s(static_cast<uint32_t>(-0x10000000), static_cast<uint32_t>(-2))}, {},
         {kJunk, kJunk},
         pack2s(16, 0x7fffffffu), pack2s(0x80000000u, static_cast<uint32_t>(-32))},

        {"uqshl v2.4s,v0.4s,#4", 0x6f247402u, 2,
         {pack2s(3, 0x20000000u), pack2s(0, 0x0fffffffu)}, {},
         {kJunk, kJunk},
         pack2s(48, 0xffffffffu), pack2s(0, 0xfffffff0u)},

        {"sqshlu v2.4s,v0.4s,#4", 0x6f246402u, 2,
         {pack2s(static_cast<uint32_t>(-5), 3), pack2s(0x20000000u, 0)}, {},
         {kJunk, kJunk},
         pack2s(0, 48), pack2s(0xffffffffu, 0)},

        /* Variable shifts (reg): URSHL, SRSHL, UQSHL, SQSHL, UQRSHL, SQRSHL, scalar URSHL D */
        {"urshl v2.4s", 0x6ea15402u, 2,
         {pack2s(0x18u, 0x17u), pack2s(3u, 0x80000000u)},
         {pack2s(static_cast<uint32_t>(-4) & 0xffu, static_cast<uint32_t>(-4) & 0xffu),
          pack2s(4u, static_cast<uint32_t>(-32) & 0xffu)},
         {kJunk, kJunk},
         pack2s(2, 1), pack2s(48, 1)},

        {"srshl v2.4s", 0x4ea15402u, 2,
         {pack2s(static_cast<uint32_t>(-9), static_cast<uint32_t>(-8)), pack2s(5u, static_cast<uint32_t>(-1))},
         {pack2s(static_cast<uint32_t>(-2) & 0xffu, static_cast<uint32_t>(-2) & 0xffu),
          pack2s(3u, static_cast<uint32_t>(-32) & 0xffu)},
         {kJunk, kJunk},
         pack2s(static_cast<uint32_t>(-2), static_cast<uint32_t>(-2)), pack2s(40, 0)},

        {"uqshl v2.4s (reg)", 0x6ea14c02u, 2,
         {pack2s(0x20000000u, 0), pack2s(0x80u, 0x10u)},
         {pack2s(4u, 40u), pack2s(static_cast<uint32_t>(-3) & 0xffu, 40u)},
         {kJunk, kJunk},
         pack2s(0xffffffffu, 0), pack2s(0x10u, 0xffffffffu)},

        {"sqshl v2.4s (reg)", 0x4ea14c02u, 2,
         {pack2s(0x20000000u, static_cast<uint32_t>(-0x20000000)), pack2s(0, static_cast<uint32_t>(-16))},
         {pack2s(4u, 4u), pack2s(40u, static_cast<uint32_t>(-2) & 0xffu)},
         {kJunk, kJunk},
         pack2s(0x7fffffffu, 0x80000000u), pack2s(0, static_cast<uint32_t>(-4))},

        {"uqrshl v2.4s", 0x6ea15c02u, 2,
         {pack2s(0x18u, 0x20000000u), pack2s(0x17u, 1u)},
         {pack2s(static_cast<uint32_t>(-4) & 0xffu, 4u), pack2s(static_cast<uint32_t>(-4) & 0xffu, 31u)},
         {kJunk, kJunk},
         pack2s(2, 0xffffffffu), pack2s(1, 0x80000000u)},

        {"sqrshl v2.4s", 0x4ea15c02u, 2,
         {pack2s(static_cast<uint32_t>(-9), 0x20000000u), pack2s(7u, static_cast<uint32_t>(-1))},
         {pack2s(static_cast<uint32_t>(-2) & 0xffu, 4u), pack2s(static_cast<uint32_t>(-2) & 0xffu, 40u)},
         {kJunk, kJunk},
         pack2s(static_cast<uint32_t>(-2), 0x7fffffffu), pack2s(2, 0x80000000u)},

        {"urshl d2,d0,d1", 0x7ee15402u, 2,
         {0x18ULL, kJunk}, {static_cast<uint64_t>(-4LL) & 0xffULL, kJunk},
         {kJunk, kJunk}, 2ULL, 0},
    };

    for (const auto &tc : cases)
        run_case(tc);

    std::printf("p2_vec_shift_test: %d/%d PASS\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
