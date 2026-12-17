// SPDX-License-Identifier: MIT
/*
 * p2_pacia_test.cpp — PACIA/AUTIA modifier form must leave Xd alone (M1.19).
 *
 * iBoot2 signs a code pointer with `movz x17, #0xe4fe; pacia x16, x17` and calls
 * it later through `blraa x22, <salt>`.  The decoder used to model the two-register
 * forms as `Xd = Xn`, i.e. it copied the *modifier* salt into the pointer: x16
 * became 0xe4fe and the indirect branch landed unmapped (nested exception ec=0x21
 * at ELR=0xe4fe), freezing the boot at 2288 bytes of serial output.
 *
 * ARM pseudocode for the modifier forms is X[d] = PACIA(X[d], X[n]) — the signed
 * value is Xd itself and Xn is only the modifier.  xlt runs without QARMA keys and
 * models identity PAC, so signing and authenticating both leave Xd unchanged.
 *
 * Covered here: decoder shape for pacia/autia (operands are Rd twice, never Rn),
 * the Z forms (paciza/pacizb/pacdza/pacdzb/autiza/…) as no-ops, XPACI/XPACD as
 * no-ops, RETAA/ERETAA as plain RET/ERET, and execution through P2Engine proving
 * that a sign/authenticate pair does not move the pointer value.
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace xlt;

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kCode = kRamBase + 0x10000ULL;

/* 0xdac10000 | (auth_op << 10) | (Rn << 5) | Rd */
constexpr uint32_t pac(uint32_t auth_op, unsigned rn, unsigned rd)
{
    return 0xdac10000u | ((auth_op & 0x3fu) << 10) | ((rn & 0x1fu) << 5) | (rd & 0x1fu);
}
constexpr uint32_t kPacia = pac(0, 17, 16);  /* pacia x16, x17 */
constexpr uint32_t kPacib = pac(1, 17, 16);  /* pacib x16, x17 */
constexpr uint32_t kAutia = pac(4, 17, 16);  /* autia x16, x17 */
constexpr uint32_t kAutib = pac(5, 17, 16);  /* autib x16, x17 */
constexpr uint32_t kPaciza = pac(8, 31, 16); /* paciza x16 */
constexpr uint32_t kPacdzb = pac(11, 31, 16);/* pacdzb x16 */
constexpr uint32_t kAutiza = pac(12, 31, 16);/* autiza x16 */
constexpr uint32_t kAutdzb = pac(15, 31, 16);/* autdzb x16 */
constexpr uint32_t kXpaci = pac(16, 31, 16); /* xpaci x16 */
constexpr uint32_t kXpacd = pac(17, 31, 16); /* xpacd x16 */
/* movz x17, #0xe4fe */
constexpr uint32_t kMovz17E4fe = 0xd2800000u | ((0xe4feu & 0xffffu) << 5) | 17u;
constexpr uint32_t kRetaa = 0xd65f0bffu;
constexpr uint32_t kRetab = 0xd65f0fff;
constexpr uint32_t kEretaa = 0xd69f0bffu;
constexpr uint32_t kEretab = 0xd69f0fff;

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_pacia_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    Fixture()
    {
        ops = HostOps{};
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
    }
    void fill_nops()
    {
        for (uint64_t off = 0; off < 0x1000; off += 4)
            put32(kCode + off, 0xd503201fu);
    }
    void put32(uint64_t pa, uint32_t w)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &w, 4);
    }
};

/* ---- decoder shape ---- */

void test_decoder_modifier_form_targets_rd()
{
    const uint32_t words[] = {kPacia, kPacib, kAutia, kAutib};
    for (uint32_t w : words) {
        const Insn in = decode(kCode, w);
        CHECK(!in.unsupported);
        CHECK(in.opcode == Opcode::kMov);
        CHECK(in.operand_count == 2);
        CHECK(in.operands[0].kind == OperandKind::kReg);
        CHECK(in.operands[1].kind == OperandKind::kReg);
        /* Both operands are Xd: the modifier Xn must never appear as the source of
         * the write-back, otherwise the salt lands in the pointer. */
        CHECK(in.operands[0].reg.gpr == Gpr::k16);
        CHECK(in.operands[1].reg.gpr == Gpr::k16);
    }
}

void test_decoder_z_forms_are_noops()
{
    const uint32_t words[] = {kPaciza, kPacdzb, kAutiza, kAutdzb, kXpaci, kXpacd};
    for (uint32_t w : words) {
        const Insn in = decode(kCode, w);
        CHECK(!in.unsupported);
        CHECK(in.opcode == Opcode::kNop);
        CHECK(in.operand_count == 0);
    }
}

void test_decoder_ret_forms()
{
    CHECK(decode(kCode, kRetaa).opcode == Opcode::kRet);
    CHECK(decode(kCode, kRetab).opcode == Opcode::kRet);
    CHECK(decode(kCode, kEretaa).opcode == Opcode::kEret);
    CHECK(decode(kCode, kEretab).opcode == Opcode::kEret);
}

/* ---- execution: the pointer value survives sign/authenticate ---- */

void test_pacia_preserves_pointer()
{
    Fixture f;
    f.fill_nops();
    const uint64_t kPointer = 0xfffffe0012345678ULL;
    const uint64_t kSalt = 0xe4feULL;
    f.put32(kCode + 0x00, kMovz17E4fe);
    f.put32(kCode + 0x04, kPacia);           /* pacia x16, x17 */
    f.put32(kCode + 0x08, 0xd503205fu);      /* wfe: end the slice cleanly */
    CpuRegs regs{};
    regs.pc = kCode;
    regs.x[16] = kPointer;
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t executed = 0;
    const int rc = engine.run(100, &executed, &err);
    if (rc != 0)
        std::fprintf(stderr, "DBG run rc=%d err=%s pc=%llx\n", rc, err.c_str(),
                     (unsigned long long)regs.pc);
    CHECK(rc == 0);
    CHECK(err.empty());
    CHECK(regs.x[17] == kSalt);
    CHECK(regs.x[16] == kPointer); /* unchanged: identity PAC of the pointer itself */
    CHECK(regs.pc == kCode + 12); /* WFE retired: PC past it */
}

void test_autia_preserves_pointer()
{
    Fixture f;
    f.fill_nops();
    const uint64_t kPointer = 0xfffffe00deadbeefULL;
    f.put32(kCode + 0x00, kMovz17E4fe);
    f.put32(kCode + 0x04, kAutia);
    f.put32(kCode + 0x08, 0xd503205fu);
    CpuRegs regs{};
    regs.pc = kCode;
    regs.x[16] = kPointer;
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t executed = 0;
    CHECK(engine.run(100, &executed, &err) == 0);
    CHECK(err.empty());
    CHECK(regs.x[16] == kPointer);
}

void test_z_form_preserves_pointer()
{
    Fixture f;
    f.fill_nops();
    const uint64_t kPointer = 0xfffffe0040001000ULL;
    f.put32(kCode + 0x00, kPaciza);
    f.put32(kCode + 0x04, kAutiza);
    f.put32(kCode + 0x08, 0xd503205fu);
    CpuRegs regs{};
    regs.pc = kCode;
    regs.x[16] = kPointer;
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t executed = 0;
    CHECK(engine.run(100, &executed, &err) == 0);
    CHECK(err.empty());
    CHECK(regs.x[16] == kPointer);
}

} // namespace

int main()
{
    test_decoder_modifier_form_targets_rd();
    test_decoder_z_forms_are_noops();
    test_decoder_ret_forms();
    test_pacia_preserves_pointer();
    test_autia_preserves_pointer();
    test_z_form_preserves_pointer();
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_pacia_test: FAIL (%d checks, %d failures)\n", g_checks,
                     g_failures);
        return 1;
    }
    std::printf("p2_pacia_test: PASS (%d checks)\n", g_checks);
    return 0;
}
