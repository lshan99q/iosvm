// SPDX-License-Identifier: MIT
/*
 * p2_ldapr_test.cpp — M1.11: FEAT_LRCPC load-acquire RCpc (LDAPR/LDAPRB/LDAPRH).
 *
 * After the PACGA fix the iOS 27 bring-up crossed the iBoot → XNU handoff and stopped
 * on the first instruction XNU itself executes that xlt cannot decode:
 *
 *     xlt: vCPU 0 engine error: unsupported P2 instruction f8bfc128 at fffffe00220679a0
 *
 * 0xf8bfc128 is `ldapr x8, [x9]` (ARMv8.3-RCpc).  capstone 4.0.2 predates the
 * feature, so the engine decodes the class from the encoding:
 *
 *   mask 0xfffffc00: 0x38bfc000 LDAPRB (size 0), 0x78bfc000 LDAPRH (size 1)
 *   mask 0xbffffc00: 0xb8bfc000 LDAPR, bit 30 selects 32-bit (0) / 64-bit (1) Xt
 *
 * Execution reuses the LDAR path: a vCPU slice runs on a single host thread, so
 * RCpc ordering is not observable and the load itself is identical.
 *
 *   1. decode: the real instruction, both LDAPR widths, the byte/half forms,
 *      xzr/SP operands and encodings that must not be captured.
 *   2. interpreter: 8/4/2/1-byte loads, zero extension, unaligned address, PC+4.
 *   3. replay: 0xf8bfc128 decodes at the real bring-up PC without `unsupported`.
 *   4. JIT: the same instructions through the translated block agree with the
 *      interpreter.
 */
#include "decode.h"
#include "jit.h"
#include "lift.h"
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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
constexpr uint64_t kRamSize = 0x8000ULL;
constexpr uint64_t kCode = kRamBase + 0x1000;
constexpr uint64_t kData = kRamBase + 0x2000;

/* ldaprb/ldaprh/ldapr base encodings; bits 20:16 = Rn, bits 4:0 = Rt. */
constexpr uint32_t kLdaprb = 0x38bfc000u;
constexpr uint32_t kLdaprh = 0x78bfc000u;
constexpr uint32_t kLdapr32 = 0xb8bfc000u;
constexpr uint32_t kLdapr64 = 0xf8bfc000u;

/* `ldapr x8, [x9]` — the instruction XNU stopped on. */
constexpr uint32_t kLdaprX8X9 = 0xf8bfc128u;

constexpr uint32_t encode(uint32_t base, int rt, int rn)
{
    const uint32_t fields = 0x1fu | (0x1fu << 5);
    return (base & ~fields) | static_cast<uint32_t>(rt) | (static_cast<uint32_t>(rn) << 5);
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
        if (ram == nullptr)
            std::abort();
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

    uint8_t *at(uint64_t address) { return ram + (address - kRamBase); }

    void put64(uint64_t address, uint64_t value) { std::memcpy(at(address), &value, 8); }
    void put32(uint64_t address, uint32_t value) { std::memcpy(at(address), &value, 4); }
    void put8(uint64_t address, uint8_t value) { *at(address) = value; }

    bool exec(uint64_t code_pc, uint32_t word)
    {
        put32(code_pc, word);
        regs.pc = code_pc;
        std::string error;
        const int rc = engine->step_one(&error);
        if (rc != 0) {
            std::fprintf(stderr, "step at %#llx failed: %s\n",
                         static_cast<unsigned long long>(code_pc), error.c_str());
            ++g_failures;
            return false;
        }
        return true;
    }
};

/* 1. Decoding. */
void test_decode()
{
    {
        const Insn insn = decode(0xfffffe00220679a0ULL, kLdaprX8X9);
        CHECK(insn.opcode == Opcode::kLdapr);
        CHECK(insn.unsupported == false);
        CHECK(std::strcmp(insn.mnemonic, "ldapr") == 0);
        CHECK(insn.operand_count == 2);
        CHECK(insn.access_width == 8);
        CHECK(insn.operands[0].kind == OperandKind::kReg);
        CHECK(insn.operands[0].reg.gpr == Gpr::k8);
        CHECK(insn.operands[0].reg.width == 64);
        CHECK(insn.operands[1].kind == OperandKind::kMem);
        CHECK(insn.operands[1].base.gpr == Gpr::k9);
        CHECK(insn.operands[1].base.width == 64);
        CHECK(insn.operands[1].disp == 0);
    }
    {
        /* 32-bit LDAPR: bit 30 clear, Wt destination. */
        const Insn insn = decode(kCode, encode(kLdapr32, 8, 9));
        CHECK(insn.opcode == Opcode::kLdapr);
        CHECK(insn.access_width == 4);
        CHECK(insn.operands[0].reg.gpr == Gpr::k8);
        CHECK(insn.operands[0].reg.width == 32);
        CHECK(insn.operands[1].base.gpr == Gpr::k9);
    }
    {
        const Insn insn = decode(kCode, encode(kLdaprb, 2, 3));
        CHECK(insn.opcode == Opcode::kLdapr);
        CHECK(std::strcmp(insn.mnemonic, "ldaprb") == 0);
        CHECK(insn.access_width == 1);
        CHECK(insn.operands[0].reg.gpr == Gpr::k2);
        CHECK(insn.operands[0].reg.width == 32);
    }
    {
        const Insn insn = decode(kCode, encode(kLdaprh, 4, 5));
        CHECK(insn.opcode == Opcode::kLdapr);
        CHECK(std::strcmp(insn.mnemonic, "ldaprh") == 0);
        CHECK(insn.access_width == 2);
        CHECK(insn.operands[0].reg.gpr == Gpr::k4);
        CHECK(insn.operands[0].reg.width == 32);
    }
    {
        /* Rt == 11111 discards the load; Rn == 11111 reads SP. */
        const Insn rt_zr = decode(kCode, encode(kLdapr64, 31, 9));
        CHECK(rt_zr.opcode == Opcode::kLdapr);
        CHECK(rt_zr.operands[0].reg.gpr == Gpr::kZr);
        const Insn rn_sp = decode(kCode, encode(kLdapr64, 8, 31));
        CHECK(rn_sp.opcode == Opcode::kLdapr);
        CHECK(rn_sp.operands[1].base.gpr == Gpr::kSp);
    }
    /* The byte/half masks must not capture the 32-bit LDAPR form and vice versa. */
    CHECK(decode(kCode, encode(kLdapr32, 8, 9)).access_width == 4);
    CHECK(decode(kCode, encode(kLdapr64, 8, 9)).access_width == 8);
    /* A different load class must not be decoded as LDAPR. */
    CHECK(decode(kCode, 0xf9400128u).opcode != Opcode::kLdapr); /* ldr x8,[x9] */
    CHECK(decode(kCode, 0xc85f7d28u).opcode != Opcode::kLdapr); /* ldxr x8,[x9] */
}

/* 2. Interpreter semantics for every width. */
void test_execute()
{
    Machine m;
    m.put64(kData, 0x1122334455667788ULL);
    m.put8(kData + 8, 0xaa);
    m.put8(kData + 9, 0x11);
    m.put8(kData + 10, 0xcc);
    m.put8(kData + 11, 0xbb);
    m.put32(kData + 16, 0xdeadfaceu);

    /* 64-bit. */
    m.regs.x[0] = kData;
    m.regs.x[1] = 0;
    CHECK(m.exec(kCode, encode(kLdapr64, 1, 0)));
    CHECK(m.regs.x[1] == 0x1122334455667788ULL);
    CHECK(m.regs.pc == kCode + 4);
    CHECK(m.regs.x[0] == kData); /* source register untouched */

    /* 32-bit: zero-extended into the X register. */
    m.regs.x[2] = kData + 16;
    m.regs.x[3] = 0xffffffffffffffffULL;
    CHECK(m.exec(kCode, encode(kLdapr32, 3, 2)));
    CHECK(m.regs.x[3] == 0x00000000deadfaceULL);

    /* Byte: zero-extended, no alignment requirement (SCTLR.A = 0 at reset). */
    m.regs.x[4] = kData + 8;
    m.regs.x[5] = 0xffffffffffffffffULL;
    CHECK(m.exec(kCode, encode(kLdaprb, 5, 4)));
    CHECK(m.regs.x[5] == 0xaaULL);

    /* Halfword. */
    m.regs.x[6] = kData + 10;
    m.regs.x[7] = 0xffffffffffffffffULL;
    CHECK(m.exec(kCode, encode(kLdaprh, 7, 6)));
    CHECK(m.regs.x[7] == 0xbbccULL);

    /* Unaligned 64-bit load: RCpc loads have no alignment fault when SCTLR.A = 0. */
    m.regs.x[8] = kData + 1;
    m.regs.x[9] = 0;
    CHECK(m.exec(kCode, encode(kLdapr64, 9, 8)));
    CHECK(m.regs.x[9] == 0xaa11223344556677ULL);

    /* Rn == SP: the base comes from the stack pointer. */
    m.regs.sp = kData + 16;
    m.regs.x[10] = 0;
    CHECK(m.exec(kCode, encode(kLdapr32, 10, 31)));
    CHECK(m.regs.x[10] == 0x00000000deadfaceULL);

    /* Rt == XZR: the load is performed but the result is discarded. */
    const uint64_t keep = m.regs.sp;
    m.regs.x[11] = kData;
    CHECK(m.exec(kCode, encode(kLdapr64, 31, 11)));
    CHECK(m.regs.sp == keep);
    CHECK(m.regs.pc == kCode + 4);
}

/* 3. Replay of the bring-up instruction: it must decode and execute, not stop. */
void test_boot_replay()
{
    Machine m;
    m.put64(kData, 0x0123456789abcdefULL);
    m.regs.x[9] = kData;
    m.regs.x[8] = 0;
    CHECK(m.exec(kCode, kLdaprX8X9));
    CHECK(m.regs.x[8] == 0x0123456789abcdefULL);
    CHECK(m.regs.pc == kCode + 4);
}

/* 4. JIT parity: translated block loads the same values as the interpreter. */
void test_jit_parity()
{
    static const uint32_t code[] = {
        encode(kLdapr64, 1, 0), // ldapr x1, [x0]
        encode(kLdaprb, 2, 3),  // ldaprb w2, [x3]
        encode(kLdaprh, 4, 5),  // ldaprh w4, [x5]
        encode(kLdapr32, 6, 7), // ldapr w6, [x7]
        0xd65f03c0u,            // ret
    };

    auto *ram = static_cast<uint8_t *>(std::aligned_alloc(4096, kRamSize));
    CHECK(ram != nullptr);
    if (ram == nullptr)
        return;
    std::memset(ram, 0, kRamSize);
    std::memcpy(ram + (kCode - kRamBase), code, sizeof(code));
    const uint64_t data_off = kData - kRamBase;
    *reinterpret_cast<uint64_t *>(ram + data_off) = 0x1122334455667788ULL;
    ram[data_off + 8] = 0xaa;
    ram[data_off + 10] = 0xcc;
    ram[data_off + 11] = 0xbb;
    *reinterpret_cast<uint32_t *>(ram + data_off + 16) = 0xdeadfaceu;

    Jit jit;
    std::string error;
    CHECK(jit.init(&error));
    CHECK(error.empty());
    uint64_t translated = 0;
    BlockFn fn = jit.get(kCode, ram, kRamBase, kRamSize, &translated, &error);
    CHECK(fn != nullptr);
    if (fn == nullptr) {
        std::fprintf(stderr, "jit get: %s\n", error.c_str());
        std::free(ram);
        return;
    }

    CpuRegs regs = {};
    regs.x[0] = kData;
    regs.x[3] = kData + 8;
    regs.x[5] = kData + 10;
    regs.x[7] = kData + 16;
    fn(&regs, regs.sp, regs.x[0], regs.x[1], regs.x[2], regs.x[3]);

    CHECK(regs.x[1] == 0x1122334455667788ULL);
    CHECK(regs.x[2] == 0xaaULL);
    CHECK(regs.x[4] == 0xbbccULL);
    CHECK(regs.x[6] == 0x00000000deadfaceULL);

    /* Same state through the interpreter. */
    CpuRegs iregs = {};
    iregs.x[0] = kData;
    iregs.x[3] = kData + 8;
    iregs.x[5] = kData + 10;
    iregs.x[7] = kData + 16;
    HostOps ops = {};
    ops.ram = ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.semihost = semihost;
    ops.fatal = fatal;
    P2Engine engine(&ops, &iregs);
    engine.set_slice_mode(true);
    for (unsigned i = 0; i < sizeof(code) / sizeof(code[0]); ++i) {
        iregs.pc = kCode + 4ull * i;
        std::string err;
        if (engine.step_one(&err) != 0) {
            std::fprintf(stderr, "interpreter step %u failed: %s\n", i, err.c_str());
            ++g_failures;
            break;
        }
    }
    CHECK(iregs.x[1] == regs.x[1]);
    CHECK(iregs.x[2] == regs.x[2]);
    CHECK(iregs.x[4] == regs.x[4]);
    CHECK(iregs.x[6] == regs.x[6]);
    std::free(ram);
}

} // namespace

int main()
{
    test_decode();
    test_execute();
    test_boot_replay();
    test_jit_parity();
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_ldapr_test: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_ldapr_test: %d checks passed\n", g_checks);
    return 0;
}
