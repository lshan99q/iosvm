// SPDX-License-Identifier: MIT
/*
 * p2_pacga_test.cpp — M1.10: PACGA (pointer authentication code, generic key).
 *
 * The iOS 27 bring-up passes LLB and then stops on `pacga x1, xzr, x0`
 * (0x9ac033e1) at PC 0x74bcf6dc/0x75eeb6dc with "unsupported P2 instruction".
 *
 * xlt carries no QARMA key state.  The apple-gxf CPU that vresearch101 uses
 * reports FEAT_PAuth as the QEMU "pauth-noop" configuration (cpu64.c sets
 * ID_AA64ISAR1.API = PauthFeat_NOOP and clears APA/GPA), so QEMU's
 * pauth_computepac() takes the impdef path:
 *
 *     pac = qemu_xxhash64_4(data, modifier, key.lo, key.hi)
 *     Xd  = pac & 0xffffffff00000000        (helper_pacga)
 *
 * With guest keys zero (their reset value) that is a pure function of the two
 * source registers.  This test pins the engine to that function:
 *
 *   1. decode: 0x9ac033e1 and the xzr/SP operand forms.
 *   2. known vectors: qemu_xxhash64_4 evaluated by QEMU itself (a host program
 *      built against include/qemu/xxhash.h), truncated to the high half.
 *   3. semantics: Xd gets the high half only, sources are untouched, the
 *      modifier may be SP.
 *   4. replay: 0x9ac033e1 executes at the real bring-up PC.
 *   5. JIT: the same instruction through the C ABI agrees with the interpreter.
 */
#include "decode.h"
#include "libxlt_c.h"
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace xlt
{
/* Defined in p2.cpp; the tests pin the exported helper directly. */
uint64_t xlt_pacga(uint64_t data, uint64_t modifier);
} // namespace xlt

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

/* The real faulting PCs sit at 0x74bcf6dc/0x75eeb6dc, so the window has to
 * cover them (96 MiB of RAM). */
constexpr uint64_t kRamBase = 0x70000000ULL;
constexpr uint64_t kRamSize = 0x6000000ULL;
constexpr uint64_t kCode = kRamBase + 0x1000;
constexpr uint64_t kBootPc = 0x75eeb6dcULL;

/* pacga x1, xzr, x0 — the instruction iBoot stopped on. */
constexpr uint32_t kPacgaX1XzrX0 = 0x9ac033e1u;

constexpr uint32_t encode(uint32_t base, int rd, int rn, int rm)
{
    const uint32_t fields = 0x1fu | (0x1fu << 5) | (0x1fu << 16);
    return (base & ~fields) | static_cast<uint32_t>(rd) | (static_cast<uint32_t>(rn) << 5) |
           (static_cast<uint32_t>(rm) << 16);
}

/* ------------------------------------------------------------------ */
/* Independent model of QEMU include/qemu/xxhash.h and helper_pacga. */

uint64_t rol64(uint64_t v, unsigned n) { return (v << n) | (v >> (64 - n)); }

constexpr uint64_t kXxhPrime64_1 = 0x9E3779B185EBCA87ULL;
constexpr uint64_t kXxhPrime64_2 = 0xC2B2AE3D27D4EB4FULL;
constexpr uint64_t kXxhPrime64_3 = 0x165667B19E3779F9ULL;
constexpr uint64_t kXxhPrime64_4 = 0x85EBCA77C2B2AE63ULL;

uint64_t xxh_round(uint64_t acc, uint64_t input)
{
    return rol64(acc + input * kXxhPrime64_2, 31) * kXxhPrime64_1;
}

uint64_t xxh_mergeround(uint64_t acc, uint64_t value)
{
    return (acc ^ xxh_round(0, value)) * kXxhPrime64_1 + kXxhPrime64_4;
}

uint64_t xxh_avalanche(uint64_t h)
{
    h ^= h >> 33;
    h *= kXxhPrime64_2;
    h ^= h >> 29;
    h *= kXxhPrime64_3;
    h ^= h >> 32;
    return h;
}

uint64_t xxh64_4(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    const uint64_t v1 = xxh_round(1 + kXxhPrime64_1 + kXxhPrime64_2, a);
    const uint64_t v2 = xxh_round(1 + kXxhPrime64_2, b);
    const uint64_t v3 = xxh_round(1, c);
    const uint64_t v4 = xxh_round(1 - kXxhPrime64_1, d);
    uint64_t h = rol64(v1, 1) + rol64(v2, 7) + rol64(v3, 12) + rol64(v4, 18);
    h = xxh_mergeround(h, v1);
    h = xxh_mergeround(h, v2);
    h = xxh_mergeround(h, v3);
    h = xxh_mergeround(h, v4);
    return xxh_avalanche(h);
}

uint64_t ref_pacga(uint64_t data, uint64_t modifier)
{
    return xxh64_4(data, modifier, 0, 0) & 0xffffffff00000000ULL;
}

/* ------------------------------------------------------------------ */
/* Host plumbing shared by the interpreter tests. */

uint64_t read_mem(void *, uint64_t, unsigned) { return 0; }
void write_mem(void *, uint64_t, uint64_t, unsigned) {}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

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

/* 1. Decoding, including the operand roles the real instruction uses. */
void test_decode()
{
    {
        const Insn insn = decode(kCode, kPacgaX1XzrX0);
        CHECK(insn.opcode == Opcode::kPacga);
        CHECK(insn.operand_count == 3);
        CHECK(insn.operands[0].kind == OperandKind::kReg);
        CHECK(insn.operands[0].reg.gpr == Gpr::k1);
        CHECK(insn.operands[0].reg.width == 64);
        CHECK(insn.operands[1].reg.gpr == Gpr::kZr); /* Rn == 11111 is XZR */
        CHECK(insn.operands[2].reg.gpr == Gpr::k0);
        CHECK(insn.operands[2].reg.width == 64);
    }
    {
        const Insn insn = decode(kCode, encode(0x9ac03000u, 5, 6, 7));
        CHECK(insn.opcode == Opcode::kPacga);
        CHECK(insn.operands[0].reg.gpr == Gpr::k5);
        CHECK(insn.operands[1].reg.gpr == Gpr::k6);
        CHECK(insn.operands[2].reg.gpr == Gpr::k7);
    }
    {
        /* Rm == 11111 reads SP (translate-a64.c trans_PACGA uses cpu_reg_sp). */
        const Insn insn = decode(kCode, encode(0x9ac03000u, 1, 0, 31));
        CHECK(insn.opcode == Opcode::kPacga);
        CHECK(insn.operands[2].reg.gpr == Gpr::kSp);
    }
    {
        /* Rd == 11111 discards the result. */
        const Insn insn = decode(kCode, encode(0x9ac03000u, 31, 0, 1));
        CHECK(insn.opcode == Opcode::kPacga);
        CHECK(insn.operands[0].reg.gpr == Gpr::kZr);
    }
}

/* 2. Known vectors: expected values produced by QEMU's own qemu_xxhash64_4
 * (host program built against include/qemu/xxhash.h), truncated by
 * helper_pacga to the high half. */
void test_known_vectors()
{
    struct Vec {
        uint64_t data, modifier, pac;
    };
    static const Vec kVecs[] = {
        {0, 0, 0x6054adc700000000ULL},
        {0x1122334455667788ULL, 0, 0xc97331a400000000ULL},
        {0, 0xdeadbeefcafef00dULL, 0x941cc03a00000000ULL},
        {0x1122334455667788ULL, 0xdeadbeefcafef00dULL, 0x93e2eaa300000000ULL},
        {~0ULL, ~0ULL, 0x4a694d6500000000ULL},
    };
    for (const Vec &v : kVecs) {
        CHECK(xlt_pacga(v.data, v.modifier) == v.pac);
        CHECK(ref_pacga(v.data, v.modifier) == v.pac);
    }
    /* The low half of Xd is always zero, per helper_pacga. */
    for (const Vec &v : kVecs) {
        CHECK((xlt_pacga(v.data, v.modifier) & 0xffffffffULL) == 0);
    }
}

/* 3. Execution semantics: result, untouched sources, xzr/SP operands. */
void test_execute()
{
    Machine m;
    m.regs.x[0] = 0x1122334455667788ULL;
    m.regs.x[1] = 0xffffffffffffffffULL;
    CHECK(m.exec(kCode, kPacgaX1XzrX0));
    CHECK(m.regs.x[1] == ref_pacga(0, m.regs.x[0]));
    CHECK(m.regs.x[0] == 0x1122334455667788ULL); /* source unchanged */
    CHECK(m.regs.pc == kCode + 4);

    /* x1 = pacga(x6, x7). */
    m.regs.x[6] = 0x1122334455667788ULL;
    m.regs.x[7] = 0xdeadbeefcafef00dULL;
    CHECK(m.exec(kCode, encode(0x9ac03000u, 1, 6, 7)));
    CHECK(m.regs.x[1] == ref_pacga(m.regs.x[6], m.regs.x[7]));

    /* x1 = pacga(x0, sp). */
    m.regs.sp = 0x0000fffffcf00000ULL;
    m.regs.x[0] = 0x0f0f0f0f0f0f0f0fULL;
    CHECK(m.exec(kCode, encode(0x9ac03000u, 1, 0, 31)));
    CHECK(m.regs.x[1] == ref_pacga(m.regs.x[0], 0x0000fffffcf00000ULL));

    /* Rd = xzr: the result is discarded, no state changes. */
    const uint64_t keep = m.regs.x[3];
    m.regs.x[0] = 0x5555555555555555ULL;
    CHECK(m.exec(kCode, encode(0x9ac03000u, 31, 0, 1)));
    CHECK(m.regs.x[3] == keep);
}

/* 4. The real bring-up PC decodes and executes. */
void test_boot_replay()
{
    Machine m;
    m.regs.x[0] = 0xdead000000000000ULL;
    CHECK(m.exec(kBootPc, kPacgaX1XzrX0));
    CHECK(m.regs.x[1] == ref_pacga(0, 0xdead000000000000ULL));
    CHECK(m.regs.pc == kBootPc + 4);
}

/* 5. JIT parity through the C ABI. */
uint64_t jread(void *, uint64_t, unsigned) { return 0; }
void jwrite(void *, uint64_t, uint64_t, unsigned) {}
void jhalt(void *, xlt_cpu_regs *regs) { regs->halted = 1; }
void jfatal(void *, const char *, int) { std::abort(); }

void test_jit_parity()
{
    static uint8_t *g_ram = nullptr;
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr) {
        std::abort();
    }
    const uint32_t hlt = 0xd45e0000u; /* hlt #0xf000: semihosting hook halts */
    const uint64_t kCode2 = kRamBase + 0x2000;
    std::memcpy(g_ram + (kCode2 - kRamBase), &kPacgaX1XzrX0, 4);
    std::memcpy(g_ram + (kCode2 - kRamBase) + 4, &hlt, 4);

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

    xlt_cpu_regs regs{};
    regs.pc = kCode2;
    regs.x[0] = 0x1122334455667788ULL;
    regs.x[1] = 0xffffffffffffffffULL;
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);

    int reason = -1;
    CHECK(xlt_engine_run_vcpu(engine, 0, 1000, &reason, buf, sizeof(buf)) == 0);
    CHECK(reason == 0);
    CHECK(regs.halted != 0);
    CHECK(regs.x[1] == ref_pacga(0, 0x1122334455667788ULL));
    CHECK(regs.x[0] == 0x1122334455667788ULL);

    xlt_engine_destroy(engine);
    std::free(g_ram);
    g_ram = nullptr;
}

} // namespace

int main()
{
    test_decode();
    test_known_vectors();
    test_execute();
    test_boot_replay();
    test_jit_parity();

    std::fprintf(stderr, "p2_pacga_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
