// SPDX-License-Identifier: MIT
#include "decode.h"

#include <cstdio>
#include <cstring>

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

Insn at(uint32_t word, uint64_t pc = 0x1000)
{
    return decode(pc, word);
}

void reg(const Operand &op, Gpr gpr, uint8_t width)
{
    CHECK(op.kind == OperandKind::kReg);
    CHECK(op.kind == OperandKind::kReg && op.reg.gpr == gpr);
    CHECK(op.kind == OperandKind::kReg && op.reg.width == width);
}

void imm(const Operand &op, uint64_t value)
{
    CHECK(op.kind == OperandKind::kImm);
    CHECK(op.kind == OperandKind::kImm && op.imm == value);
}

void mem(const Operand &op, Gpr base, int64_t disp)
{
    CHECK(op.kind == OperandKind::kMem);
    CHECK(op.kind == OperandKind::kMem && op.base.gpr == base);
    CHECK(op.kind == OperandKind::kMem && op.base.width == 64);
    CHECK(op.kind == OperandKind::kMem && op.disp == disp);
}

void cond(const Operand &op, Cond value)
{
    CHECK(op.kind == OperandKind::kCond);
    CHECK(op.kind == OperandKind::kCond && op.cond == value);
}

void sysreg(const Operand &op, uint32_t value)
{
    CHECK(op.kind == OperandKind::kSysReg);
    CHECK(op.kind == OperandKind::kSysReg && op.sysreg == value);
}

void test_arithmetic()
{
    Insn i = at(0x8b020020u);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kAdd);
    CHECK(i.mnemonic != nullptr && std::strcmp(i.mnemonic, "add") == 0);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);
    reg(i.operands[2], Gpr::k2, 64);
    CHECK(!i.sets_flags);
    CHECK(!i.is_branch);

    i = at(0x8b020c20u);
    CHECK(i.opcode == Opcode::kAdd);
    reg(i.operands[2], Gpr::k2, 64);
    CHECK(i.operands[2].shift == ShiftType::kLsl);
    CHECK(i.operands[2].shift_amount == 3);
    CHECK(i.operands[2].extend == ExtendType::kNone);

    i = at(0x91048c20u);
    CHECK(i.opcode == Opcode::kAdd);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);
    imm(i.operands[2], 0x123);

    i = at(0xcb050083u);
    CHECK(i.opcode == Opcode::kSub);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k3, 64);
    reg(i.operands[1], Gpr::k4, 64);
    reg(i.operands[2], Gpr::k5, 64);

    i = at(0xf100041fu);
    CHECK(i.opcode == Opcode::kCmp);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    imm(i.operands[1], 1);
    CHECK(i.sets_flags);

    i = at(0x8b224c20u);
    CHECK(i.opcode == Opcode::kAdd);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);
    reg(i.operands[2], Gpr::k2, 32);
    CHECK(i.operands[2].extend == ExtendType::kUxtw);
    CHECK(i.operands[2].extend_amount == 3);
    CHECK(i.operands[2].shift == ShiftType::kNone);

    i = at(0x910043e0u);
    CHECK(i.opcode == Opcode::kAdd);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::kSp, 64);
    imm(i.operands[2], 16);

    i = at(0xab020020u);
    CHECK(i.opcode == Opcode::kAdd);
    CHECK(i.sets_flags);
    reg(i.operands[0], Gpr::k0, 64);

    i = at(0xaa0103e0u);
    CHECK(i.opcode == Opcode::kMov);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);

    i = at(0xaa1f03e0u);
    CHECK(i.opcode == Opcode::kMov);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::kZr, 64);
}

void test_logical()
{
    Insn i = at(0xf24001ffu);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kTst);
    CHECK(i.mnemonic != nullptr && std::strcmp(i.mnemonic, "tst") == 0);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k15, 64);
    imm(i.operands[1], 1);
    CHECK(i.sets_flags);
    CHECK(!i.writeback);

    i = at(0x6a01001fu);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kTst);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 32);
    reg(i.operands[1], Gpr::k1, 32);
    CHECK(i.sets_flags);
}

void test_moves_and_shifts()
{
    Insn i = at(0xd2824680u);
    CHECK(i.opcode == Opcode::kMovz);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    imm(i.operands[1], 0x1234);
    CHECK(i.operands[1].shift == ShiftType::kNone);

    i = at(0x52a24680u);
    CHECK(i.opcode == Opcode::kMovz);
    reg(i.operands[0], Gpr::k0, 32);
    imm(i.operands[1], 0x1234);
    CHECK(i.operands[1].shift == ShiftType::kLsl);
    CHECK(i.operands[1].shift_amount == 16);

    i = at(0xf2cacf00u);
    CHECK(i.opcode == Opcode::kMovk);
    reg(i.operands[0], Gpr::k0, 64);
    imm(i.operands[1], 0x5678);
    CHECK(i.operands[1].shift == ShiftType::kLsl);
    CHECK(i.operands[1].shift_amount == 32);

    i = at(0xd37cec20u);
    CHECK(i.opcode == Opcode::kLsl);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);
    imm(i.operands[2], 4);
}

void test_conditions()
{
    Insn i = at(0x9a820020u);
    CHECK(i.opcode == Opcode::kCsel);
    CHECK(i.operand_count == 4);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);
    reg(i.operands[2], Gpr::k2, 64);
    cond(i.operands[3], Cond::kEq);
    CHECK(i.cond == Cond::kEq);
    CHECK(i.reads_flags);
    CHECK(!i.sets_flags);

    i = at(0xfa410000u);
    CHECK(i.opcode == Opcode::kCcmp);
    CHECK(i.operand_count == 4);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);
    imm(i.operands[2], 0);
    cond(i.operands[3], Cond::kEq);
    CHECK(i.cond == Cond::kEq);
    CHECK(i.reads_flags);
    CHECK(i.sets_flags);
}

void test_branches()
{
    Insn i = at(0x54000060u);
    CHECK(i.opcode == Opcode::kBCond);
    CHECK(i.operand_count == 2);
    imm(i.operands[0], 0x100c);
    cond(i.operands[1], Cond::kEq);
    CHECK(i.cond == Cond::kEq);
    CHECK(i.is_branch);
    CHECK(i.has_target);
    CHECK(i.target == 0x100c);
    CHECK(!i.is_call);
    CHECK(i.reads_flags);

    i = at(0x34000060u);
    CHECK(i.opcode == Opcode::kCbz);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 32);
    imm(i.operands[1], 0x100c);
    CHECK(i.target == 0x100c);
    CHECK(i.is_branch);
    CHECK(i.has_target);

    i = at(0x36180061u);
    CHECK(i.opcode == Opcode::kTbz);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k1, 32);
    imm(i.operands[1], 3);
    imm(i.operands[2], 0x100c);
    CHECK(i.target == 0x100c);
    CHECK(i.is_branch);
    CHECK(i.has_target);

    i = at(0x10000060u);
    CHECK(i.opcode == Opcode::kAdr);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    imm(i.operands[1], 0x100c);
    CHECK(!i.is_branch);
    CHECK(!i.has_target);

    i = at(0xd0000000u);
    CHECK(i.opcode == Opcode::kAdrp);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    imm(i.operands[1], 0x3000);
    CHECK(!i.is_branch);

    i = at(0x14000003u);
    CHECK(i.opcode == Opcode::kB);
    CHECK(i.operand_count == 1);
    imm(i.operands[0], 0x100c);
    CHECK(i.target == 0x100c);
    CHECK(i.is_branch);
    CHECK(i.has_target);
    CHECK(!i.is_call);

    i = at(0x94000003u);
    CHECK(i.opcode == Opcode::kBl);
    CHECK(i.operand_count == 1);
    imm(i.operands[0], 0x100c);
    CHECK(i.target == 0x100c);
    CHECK(i.is_branch);
    CHECK(i.is_call);

    i = at(0xd61f0000u);
    CHECK(i.opcode == Opcode::kBr);
    CHECK(i.operand_count == 1);
    reg(i.operands[0], Gpr::k0, 64);
    CHECK(i.is_branch);
    CHECK(!i.has_target);
    CHECK(!i.is_call);

    i = at(0xd63f0020u);
    CHECK(i.opcode == Opcode::kBlr);
    CHECK(i.operand_count == 1);
    reg(i.operands[0], Gpr::k1, 64);
    CHECK(i.is_branch);
    CHECK(i.is_call);
    CHECK(!i.has_target);

    i = at(0xd65f03c0u);
    CHECK(i.opcode == Opcode::kRet);
    CHECK(i.operand_count == 0);
    CHECK(i.is_branch);
    CHECK(i.is_return);
    CHECK(!i.has_target);
}

void test_memory()
{
    Insn i = at(0xf9400020u);
    CHECK(i.opcode == Opcode::kLdr);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    mem(i.operands[1], Gpr::k1, 0);
    CHECK(i.access_width == 8);
    CHECK(i.access_count == 1);
    CHECK(!i.writeback);
    CHECK(!i.post_index);

    i = at(0xb9000862u);
    CHECK(i.opcode == Opcode::kStr);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k2, 32);
    mem(i.operands[1], Gpr::k3, 8);
    CHECK(i.access_width == 4);
    CHECK(i.access_count == 1);

    i = at(0xf8410c20u);
    CHECK(i.opcode == Opcode::kLdr);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    mem(i.operands[1], Gpr::k1, 16);
    CHECK(i.writeback);
    CHECK(!i.post_index);
    CHECK(i.writeback_disp == 16);
    CHECK(i.access_width == 8);

    i = at(0xf8408420u);
    CHECK(i.opcode == Opcode::kLdr);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k0, 64);
    mem(i.operands[1], Gpr::k1, 0);
    imm(i.operands[2], 8);
    CHECK(i.writeback);
    CHECK(i.post_index);
    CHECK(i.writeback_disp == 8);

    i = at(0xf8626820u);
    CHECK(i.opcode == Opcode::kLdr);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    mem(i.operands[1], Gpr::k1, 0);
    CHECK(i.operands[1].kind == OperandKind::kMem);
    CHECK(i.operands[1].index.gpr == Gpr::k2);
    CHECK(i.operands[1].index.width == 64);
    CHECK(i.operands[1].shift == ShiftType::kNone);
    CHECK(i.operands[1].extend == ExtendType::kNone);

    i = at(0xf8627820u);
    CHECK(i.opcode == Opcode::kLdr);
    mem(i.operands[1], Gpr::k1, 0);
    CHECK(i.operands[1].kind == OperandKind::kMem);
    CHECK(i.operands[1].index.gpr == Gpr::k2);
    CHECK(i.operands[1].index.width == 64);
    CHECK(i.operands[1].shift == ShiftType::kLsl);
    CHECK(i.operands[1].shift_amount == 3);
    CHECK(i.operands[1].extend == ExtendType::kNone);
    CHECK(i.access_width == 8);

    i = at(0xf8625820u);
    CHECK(i.opcode == Opcode::kLdr);
    mem(i.operands[1], Gpr::k1, 0);
    CHECK(i.operands[1].kind == OperandKind::kMem);
    CHECK(i.operands[1].index.gpr == Gpr::k2);
    CHECK(i.operands[1].index.width == 32);
    CHECK(i.operands[1].extend == ExtendType::kUxtw);
    CHECK(i.operands[1].extend_amount == 3);
    CHECK(i.operands[1].shift == ShiftType::kNone);
    CHECK(i.access_width == 8);

    i = at(0x18000060u);
    CHECK(i.opcode == Opcode::kLdr);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 32);
    imm(i.operands[1], 0x100c);
    CHECK(i.access_width == 4);
    CHECK(i.access_count == 1);
    CHECK(!i.writeback);

    i = at(0xa9410440u);
    CHECK(i.opcode == Opcode::kLdp);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);
    mem(i.operands[2], Gpr::k2, 16);
    CHECK(i.access_width == 8);
    CHECK(i.access_count == 2);

    i = at(0xa9bf0440u);
    CHECK(i.opcode == Opcode::kStp);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::k1, 64);
    mem(i.operands[2], Gpr::k2, -16);
    CHECK(i.writeback);
    CHECK(!i.post_index);
    CHECK(i.writeback_disp == -16);
    CHECK(i.access_width == 8);
    CHECK(i.access_count == 2);

    i = at(0xa8002408u);
    CHECK(i.opcode == Opcode::kStp);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k8, 64);
    reg(i.operands[1], Gpr::k9, 64);
    mem(i.operands[2], Gpr::k0, 0);
    CHECK(!i.writeback);
    CHECK(i.access_width == 8);
    CHECK(i.access_count == 2);

    i = at(0xa8402c0au);
    CHECK(i.opcode == Opcode::kLdp);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k10, 64);
    reg(i.operands[1], Gpr::k11, 64);
    mem(i.operands[2], Gpr::k0, 0);
    CHECK(!i.writeback);
    CHECK(i.access_width == 8);
    CHECK(i.access_count == 2);

    i = at(0xac000440u);
    CHECK(i.opcode == Opcode::kVecSt);
    CHECK(i.operand_count == 3);
    CHECK(i.access_width == 16);
    CHECK(i.access_count == 2);
    CHECK(!i.writeback);

    i = at(0xac400c82u);
    CHECK(i.opcode == Opcode::kVecLd);
    CHECK(i.operand_count == 3);
    CHECK(i.access_width == 16);
    CHECK(i.access_count == 2);
    CHECK(!i.writeback);

    i = at(0x39400420u);
    CHECK(i.opcode == Opcode::kLdrb);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 32);
    mem(i.operands[1], Gpr::k1, 1);
    CHECK(i.access_width == 1);

    i = at(0x79400420u);
    CHECK(i.opcode == Opcode::kLdrh);
    reg(i.operands[0], Gpr::k0, 32);
    mem(i.operands[1], Gpr::k1, 2);
    CHECK(i.access_width == 2);

    i = at(0x39800020u);
    CHECK(i.opcode == Opcode::kLdrsb);
    reg(i.operands[0], Gpr::k0, 64);
    mem(i.operands[1], Gpr::k1, 0);
    CHECK(i.access_width == 1);

    i = at(0xb9800420u);
    CHECK(i.opcode == Opcode::kLdrsw);
    reg(i.operands[0], Gpr::k0, 64);
    mem(i.operands[1], Gpr::k1, 4);
    CHECK(i.access_width == 4);

    i = at(0xf94007e0u);
    CHECK(i.opcode == Opcode::kLdr);
    reg(i.operands[0], Gpr::k0, 64);
    mem(i.operands[1], Gpr::kSp, 8);
    CHECK(i.access_width == 8);

    i = at(0xf90007ffu);
    CHECK(i.opcode == Opcode::kStr);
    reg(i.operands[0], Gpr::kZr, 64);
    mem(i.operands[1], Gpr::kSp, 8);
}

void test_system()
{
    Insn i = at(0xd53b4200u);
    CHECK(i.opcode == Opcode::kMrs);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    sysreg(i.operands[1], 0xda10);
    CHECK(!i.unsupported);

    i = at(0xd51b4200u);
    CHECK(i.opcode == Opcode::kMsr);
    CHECK(i.operand_count == 2);
    sysreg(i.operands[0], 0xda10);
    reg(i.operands[1], Gpr::k0, 64);

    i = at(0xd4400000u);
    CHECK(i.opcode == Opcode::kHlt);
    CHECK(i.operand_count == 1);
    imm(i.operands[0], 0);
    CHECK(i.trap);
    CHECK(!i.unsupported);

    i = at(0xd503205fu);
    CHECK(i.opcode == Opcode::kWfe);
    CHECK(i.operand_count == 0);
    CHECK(!i.unsupported);
}

void test_exclusive_and_barriers()
{
    Insn i = at(0xc85f7c20u); // ldxr x0, [x1]
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kLdxr);
    CHECK(i.operand_count == 2);
    reg(i.operands[0], Gpr::k0, 64);
    mem(i.operands[1], Gpr::k1, 0);
    CHECK(i.access_width == 8);
    CHECK(!i.trap);

    i = at(0x085f7ca4u); // ldxrb w4, [x5]
    CHECK(i.opcode == Opcode::kLdxr);
    CHECK(i.access_width == 1);

    i = at(0xc8087d49u); // stxr w8, x9, [x10]
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kStxr);
    CHECK(i.operand_count == 3);
    reg(i.operands[0], Gpr::k8, 32);
    reg(i.operands[1], Gpr::k9, 64);
    mem(i.operands[2], Gpr::k10, 0);
    CHECK(i.access_width == 8);

    i = at(0x080e7e0fu); // stxrb w14, w15, [x16]
    CHECK(i.opcode == Opcode::kStxr);
    CHECK(i.access_width == 1);

    i = at(0xc87f56d4u); // ldxp x20, x21, [x22]
    CHECK(i.opcode == Opcode::kLdxp);
    CHECK(i.operand_count == 3);
    CHECK(i.access_width == 8);
    CHECK(i.access_count == 2);

    i = at(0xc83a73bbu); // stxp w26, x27, x28, [x29]
    CHECK(i.opcode == Opcode::kStxp);
    CHECK(i.operand_count == 4);
    CHECK(i.access_width == 8);
    CHECK(i.access_count == 2);

    i = at(0xc8dffca4u); // ldar x4, [x5]
    CHECK(i.opcode == Opcode::kLdar);
    CHECK(i.access_width == 8);

    i = at(0xc89ffd6au); // stlr x10, [x11]
    CHECK(i.opcode == Opcode::kStlr);
    CHECK(i.access_width == 8);

    i = at(0xd5033f5fu); // clrex
    CHECK(i.opcode == Opcode::kClrex);
    CHECK(i.operand_count == 0);
    CHECK(!i.trap);

    i = at(0xb8200041u); // ldadd w0, w1, [x2] (LSE, now decoded natively)
    CHECK(i.opcode == Opcode::kLseAt);
    CHECK(!i.trap && !i.unsupported);
    CHECK(i.operands[0].reg.gpr == Gpr::k0 && i.operands[2].reg.gpr == Gpr::k1);
    CHECK(i.operands[1].kind == OperandKind::kMem && i.operands[1].base.gpr == Gpr::k2);
}

void test_unsupported()
{
    Insn i = at(0x00000000u);
    CHECK(i.unsupported);
    CHECK(i.opcode == Opcode::kUnsupported);
    CHECK(i.operand_count == 0);
    CHECK(i.pc == 0x1000);
    CHECK(i.raw == 0);

    i = at(0x69000440u); /* stgp x0,x1,[x2]: MTE, Capstone 4.0.2 cannot decode */
    CHECK(i.unsupported);
}

void test_bitfield_aliases()
{
    Insn i = at(0x937d7e73u);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kSbfm);
    CHECK(i.bitfield_insert);
    CHECK(i.operand_count == 4);
    reg(i.operands[0], Gpr::k19, 64);
    reg(i.operands[1], Gpr::k19, 64);
    imm(i.operands[2], 3);
    imm(i.operands[3], 32);

    i = at(0x53181c00u);
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kUbfm);
    CHECK(i.bitfield_insert);
    CHECK(i.operand_count == 4);
    reg(i.operands[0], Gpr::k0, 32);
    reg(i.operands[1], Gpr::k0, 32);
    imm(i.operands[2], 8);
    imm(i.operands[3], 8);

    i = at(0x93407c21u);
    CHECK(i.opcode == Opcode::kSbfm);
    CHECK(i.bitfield_insert);
    reg(i.operands[0], Gpr::k1, 64);
    reg(i.operands[1], Gpr::k1, 32);

    i = at(0xd3432800u);
    CHECK(i.opcode == Opcode::kUbfx || i.opcode == Opcode::kUbfm);
    CHECK(!i.bitfield_insert);

    /* UXTB/UXTH are UBFM with immr==0; must emit all 4 operands (Rd,Rn,0,8/16),
     * not Capstone's 2-operand alias (which leaves width=0 and evaluates to 0). */
    i = at(0x53001c84u); // uxtb w4, w4
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kUbfm);
    CHECK(i.bitfield_insert);
    CHECK(i.operand_count == 4);
    reg(i.operands[0], Gpr::k4, 32);
    reg(i.operands[1], Gpr::k4, 32);
    imm(i.operands[2], 0);
    imm(i.operands[3], 8);

    i = at(0x53003c84u); // uxth w4, w4
    CHECK(!i.unsupported);
    CHECK(i.opcode == Opcode::kUbfm);
    CHECK(i.bitfield_insert);
    CHECK(i.operand_count == 4);
    reg(i.operands[0], Gpr::k4, 32);
    reg(i.operands[1], Gpr::k4, 32);
    imm(i.operands[2], 0);
    imm(i.operands[3], 16);

    /* Register 31 in bitfield aliases is WZR/XZR (kZr), never SP (kSp). */
    i = at(0x53001fe0u); // uxtb w0, wzr
    CHECK(!i.unsupported && i.opcode == Opcode::kUbfm && i.operand_count == 4);
    reg(i.operands[0], Gpr::k0, 32);
    reg(i.operands[1], Gpr::kZr, 32);
    imm(i.operands[2], 0);
    imm(i.operands[3], 8);

    i = at(0x93401fe0u); // sxtb x0, wzr
    CHECK(!i.unsupported && i.opcode == Opcode::kSbfm && i.operand_count == 4);
    reg(i.operands[0], Gpr::k0, 64);
    reg(i.operands[1], Gpr::kZr, 64);
    imm(i.operands[2], 0);
    imm(i.operands[3], 8);

    i = at(0x13001c3fu); // sxtb wzr, w1
    CHECK(!i.unsupported && i.opcode == Opcode::kSbfm && i.operand_count == 4);
    reg(i.operands[0], Gpr::kZr, 32);
    reg(i.operands[1], Gpr::k1, 32);

    /* Unallocated bitfield encoding with sf != N must stay unsupported. */
    i = at(0x53401c84u);
    CHECK(i.unsupported);
}

void test_vector_memory()
{
    const Insn st = decode(0x1000, 0x3d800000u); // str q0, [x0]
    CHECK(st.opcode == Opcode::kVecSt);
    CHECK(!st.unsupported);
    CHECK(st.operand_count == 2);
    CHECK(st.operands[0].kind == OperandKind::kVec);
    CHECK(st.operands[0].vec == 0);
    CHECK(st.operands[1].kind == OperandKind::kMem);
    CHECK(st.access_width == 16);
    CHECK(st.access_count == 1);

    const Insn ld = decode(0x1000, 0x3dc00000u); // ldr q0, [x0]
    CHECK(ld.opcode == Opcode::kVecLd);
    CHECK(ld.operand_count == 2);
    CHECK(ld.operands[0].kind == OperandKind::kVec);
    CHECK(ld.operands[1].kind == OperandKind::kMem);
    CHECK(ld.access_width == 16);

    const Insn stp = decode(0x1000, 0xadbf07e0u); // stp q0, q1, [sp, #-32]!
    CHECK(stp.opcode == Opcode::kVecSt);
    CHECK(stp.operand_count == 3);
    CHECK(stp.operands[0].kind == OperandKind::kVec && stp.operands[0].vec == 0);
    CHECK(stp.operands[1].kind == OperandKind::kVec && stp.operands[1].vec == 1);
    CHECK(stp.operands[2].kind == OperandKind::kMem);
    CHECK(stp.operands[2].disp == -32);
    CHECK(stp.writeback);
    CHECK(stp.access_width == 16 && stp.access_count == 2);

    const Insn ldp = decode(0x1000, 0xacc10fe2u); // ldp q2, q3, [sp], #32
    CHECK(ldp.opcode == Opcode::kVecLd);
    CHECK(ldp.operand_count == 4);
    CHECK(ldp.operands[0].kind == OperandKind::kVec && ldp.operands[0].vec == 2);
    CHECK(ldp.operands[1].kind == OperandKind::kVec && ldp.operands[1].vec == 3);
    CHECK(ldp.writeback && ldp.post_index);
    CHECK(ldp.writeback_disp == 32);
    CHECK(ldp.access_width == 16 && ldp.access_count == 2);

    const Insn str16 = decode(0x1000, 0x3d8007e2u); // str q2, [sp, #16]
    CHECK(str16.opcode == Opcode::kVecSt);
    CHECK(str16.operands[0].vec == 2);
    CHECK(str16.operands[1].kind == OperandKind::kMem);
    CHECK(str16.operands[1].disp == 16);

    const Insn ldr16 = decode(0x1000, 0x3dc007e4u); // ldr q4, [sp, #16]
    CHECK(ldr16.opcode == Opcode::kVecLd);
    CHECK(ldr16.operands[0].vec == 4);

    const Insn stur = decode(0x1000, 0x3c800025u); // stur q5, [x1]
    CHECK(stur.opcode == Opcode::kVecSt);
    CHECK(stur.operands[0].vec == 5);
    CHECK(stur.access_width == 16);

    const Insn ldur = decode(0x1000, 0x3cc00026u); // ldur q6, [x1]
    CHECK(ldur.opcode == Opcode::kVecLd);
    CHECK(ldur.operands[0].vec == 6);

    const Insn stpd = decode(0x1000, 0x6d06a408u); // stp d8, d9, [x0, #0x68]
    CHECK(stpd.opcode == Opcode::kVecSt);
    CHECK(!stpd.unsupported);
    CHECK(stpd.operand_count == 3);
    CHECK(stpd.operands[0].kind == OperandKind::kVec && stpd.operands[0].vec == 8);
    CHECK(stpd.operands[1].kind == OperandKind::kVec && stpd.operands[1].vec == 9);
    CHECK(stpd.operands[2].kind == OperandKind::kMem && stpd.operands[2].disp == 0x68);
    CHECK(stpd.access_width == 8 && stpd.access_count == 2);

    const Insn lpdd = decode(0x1000, 0x6d46ac0au); // ldp d10, d11, [x0, #0x68]
    CHECK(lpdd.opcode == Opcode::kVecLd);
    CHECK(lpdd.operands[0].kind == OperandKind::kVec && lpdd.operands[0].vec == 10);
    CHECK(lpdd.operands[1].kind == OperandKind::kVec && lpdd.operands[1].vec == 11);
    CHECK(lpdd.access_width == 8 && lpdd.access_count == 2);

    const Insn strd = decode(0x1000, 0xfd000000u); // str d0, [x0]
    CHECK(strd.opcode == Opcode::kVecSt && strd.access_width == 8 && strd.access_count == 1);
    const Insn ldrd = decode(0x1000, 0xfd400001u); // ldr d1, [x0]
    CHECK(ldrd.opcode == Opcode::kVecLd && ldrd.operands[0].vec == 1 && ldrd.access_width == 8);
    const Insn strs = decode(0x1000, 0xbd000004u); // str s4, [x0]
    CHECK(strs.opcode == Opcode::kVecSt && strs.operands[0].vec == 4 && strs.access_width == 4);
    const Insn ldrs = decode(0x1000, 0xbd400005u); // ldr s5, [x0]
    CHECK(ldrs.opcode == Opcode::kVecLd && ldrs.operands[0].vec == 5 && ldrs.access_width == 4);
    const Insn strh = decode(0x1000, 0x7d000006u); // str h6, [x0]
    CHECK(strh.opcode == Opcode::kVecSt && strh.operands[0].vec == 6 && strh.access_width == 2);
    const Insn ldrh = decode(0x1000, 0x7d400007u); // ldr h7, [x0]
    CHECK(ldrh.opcode == Opcode::kVecLd && ldrh.operands[0].vec == 7 && ldrh.access_width == 2);
    const Insn strb = decode(0x1000, 0x3d000008u); // str b8, [x0]
    CHECK(strb.opcode == Opcode::kVecSt && strb.operands[0].vec == 8 && strb.access_width == 1);
    const Insn ldrb = decode(0x1000, 0x3d400009u); // ldr b9, [x0]
    CHECK(ldrb.opcode == Opcode::kVecLd && ldrb.operands[0].vec == 9 && ldrb.access_width == 1);
    const Insn ldurd = decode(0x1000, 0xfc400002u); // ldur d2, [x0]
    CHECK(ldurd.opcode == Opcode::kVecLd && ldurd.access_width == 8);
    const Insn sturdd = decode(0x1000, 0xfc000003u); // stur d3, [x0]
    CHECK(sturdd.opcode == Opcode::kVecSt && sturdd.access_width == 8);

    const Insn movi = decode(0x1000, 0x4f00e400u); // movi v0.16b, #0
    CHECK(!movi.unsupported);
    CHECK(movi.opcode == Opcode::kVecMovi);
    CHECK(movi.operands[0].kind == OperandKind::kVec && movi.operands[0].vec == 0);
    CHECK(movi.operands[1].kind == OperandKind::kImm && movi.operands[1].imm == 0);
    CHECK(movi.access_width == 1 && movi.access_count == 16);

    const Insn movi8 = decode(0x1000, 0x0f00e400u); // movi v0.8b, #0
    CHECK(movi8.opcode == Opcode::kVecMovi && movi8.access_count == 8);

    const Insn dup = decode(0x1000, 0x4e010c40u); // dup v0.16b, w2
    CHECK(dup.opcode == Opcode::kDup);
    CHECK(!dup.unsupported);
    CHECK(dup.operand_count == 2);
    CHECK(dup.operands[0].kind == OperandKind::kVec && dup.operands[0].vec == 0);
    CHECK(dup.operands[1].kind == OperandKind::kReg);
    CHECK(dup.access_width == 1 && dup.access_count == 16);

    const Insn dup8 = decode(0x1000, 0x0e010c40u); // dup v0.8b, w2
    CHECK(dup8.opcode == Opcode::kDup && dup8.access_width == 1 && dup8.access_count == 8);

    const Insn dup4s = decode(0x1000, 0x4e040c80u); // dup v0.4s, w4
    CHECK(dup4s.opcode == Opcode::kDup && dup4s.access_width == 4 && dup4s.access_count == 4);

    const Insn dup2d = decode(0x1000, 0x4e080cc0u); // dup v0.2d, x6
    CHECK(dup2d.opcode == Opcode::kDup && dup2d.access_width == 8 && dup2d.access_count == 2);

    const Insn vmov = decode(0x1000, 0x4e083c02u); // mov x2, v0.d[0]
    CHECK(vmov.opcode == Opcode::kVecMov);
    CHECK(!vmov.unsupported);
    CHECK(vmov.operand_count == 2);
    CHECK(vmov.operands[0].kind == OperandKind::kReg && vmov.operands[0].reg.width == 64);
    CHECK(vmov.operands[1].kind == OperandKind::kVec && vmov.operands[1].vec == 0);
    CHECK(vmov.access_width == 8);

    const Insn vmov32 = decode(0x1000, 0x0e043c02u); // mov w2, v0.s[0]
    CHECK(vmov32.opcode == Opcode::kVecMov && vmov32.access_width == 4);

    const Insn prfm = decode(0x1000, 0xf9800020u); // prfm pldl1keep, [x1]
    CHECK(prfm.opcode == Opcode::kNop);
    CHECK(!prfm.unsupported);
    const Insn literal = decode(0x1000, 0x58000220u); // ldr x0, literal
    CHECK(literal.opcode == Opcode::kLdr);
    CHECK(!literal.unsupported);
}

} // namespace

void test_vector_batch()
{
    struct Case { uint32_t word; Opcode op; };
    const Case cases[] = {
        {0x4e221c20u, Opcode::kVecAnd}, {0x4ea51c83u, Opcode::kVecOrr},
        {0x6e281ce6u, Opcode::kVecEor}, {0x4e6b1d49u, Opcode::kVecBic},
        {0x4eee1dacu, Opcode::kVecOrn}, {0x4f041414u, Opcode::kVecOrrImm},
        {0x4f00e658u, Opcode::kVecMovi}, {0x6f0005fbu, Opcode::kVecMvni},
        {0x4e228420u, Opcode::kVecAdd}, {0x6e6b8549u, Opcode::kVecSub},
        {0x6e20b9acu, Opcode::kVecNeg}, {0x4ea0b9eeu, Opcode::kVecAbs},
        {0x4e209a30u, Opcode::kVecCmp}, {0x6e608ad5u, Opcode::kVecCmp},
        {0x6e651c83u, Opcode::kVecBsl}, {0x6ea81ce6u, Opcode::kVecBit},
        {0x6eeb1d49u, Opcode::kVecBif}, {0x6e0e41acu, Opcode::kVecExt},
        {0x4ea71ce0u, Opcode::kVecCopy},
    };
    for (const auto &c : cases) {
        Insn i = at(c.word);
        CHECK(i.opcode == c.op);
        CHECK(i.unsupported == false);
    }
    Insn add = at(0x4e228420u);
    CHECK(add.access_width == 1 && add.access_count == 16);
    Insn orri = at(0x4f041414u);
    CHECK(orri.access_width == 4 && orri.access_count == 4);
    Insn cmeq = at(0x4e209a30u);
    CHECK(cmeq.operands[2].kind == OperandKind::kImm);
    Insn ext = at(0x6e0e41acu);
    CHECK(ext.access_width == 16);
}

void test_fp_scalar()
{
    Insn i = at(0x9e670020u); // fmov d0, x1
    CHECK(!i.unsupported && i.opcode == Opcode::kFmov);
    CHECK(i.operand_count == 2 && i.operands[0].vec_width == 8);
    i = at(0x9e660062u); // fmov x2, d3
    CHECK(i.opcode == Opcode::kFmov && i.operand_count == 2);
    i = at(0x1e2700a4u); // fmov s4, w5
    CHECK(i.opcode == Opcode::kFmov && i.operands[0].vec_width == 4);
    i = at(0x1e2600e6u); // fmov w6, s7
    CHECK(i.opcode == Opcode::kFmov && i.operand_count == 2);
    i = at(0x1e6e1008u); // fmov d8, #1.0
    CHECK(i.opcode == Opcode::kFmov && i.operand_count == 2);
    i = at(0x9e620149u); // scvtf d9, x10
    CHECK(i.opcode == Opcode::kScvtf && i.operands[0].vec_width == 8);
    i = at(0x1e23018bu); // ucvtf s11, w12
    CHECK(i.opcode == Opcode::kUcvtf && i.operands[0].vec_width == 4);
    i = at(0x9e7801cdu); // fcvtzs x13, d14
    CHECK(i.opcode == Opcode::kFcvtzs && i.operands[0].kind == OperandKind::kReg);
    i = at(0x1e39020fu); // fcvtzu w15, s16
    CHECK(i.opcode == Opcode::kFcvtzu && i.operands[0].kind == OperandKind::kReg);
    i = at(0x1e624251u); // fcvt s17, d18
    CHECK(i.opcode == Opcode::kFcvt && i.operands[0].vec_width == 4 &&
          i.operands[1].vec_width == 8);
    i = at(0x1e22c293u); // fcvt d19, s20
    CHECK(i.opcode == Opcode::kFcvt && i.operands[0].vec_width == 8 &&
          i.operands[1].vec_width == 4);
    i = at(0x1e772ad5u); // fadd d21, d22, d23
    CHECK(i.opcode == Opcode::kFadd && i.operand_count == 3);
    i = at(0x1e3a3b38u); // fsub s24, s25, s26
    CHECK(i.opcode == Opcode::kFsub && i.operand_count == 3);
    i = at(0x1e7d0b9bu); // fmul d27, d28, d29
    CHECK(i.opcode == Opcode::kFmul);
    i = at(0x1e201bfeu); // fdiv s30, s31, s0
    CHECK(i.opcode == Opcode::kFdiv);
    i = at(0x1e60c041u); // fabs d1, d2
    CHECK(i.opcode == Opcode::kFabs && i.operand_count == 2);
    i = at(0x1e214083u); // fneg s3, s4
    CHECK(i.opcode == Opcode::kFneg);
    i = at(0x1e61c0c5u); // fsqrt d5, d6
    CHECK(i.opcode == Opcode::kFsqrt);
    i = at(0x1e6820e0u); // fcmp d7, d8
    CHECK(i.opcode == Opcode::kFcmp && i.sets_flags);
    i = at(0x1e2a2130u); // fcmpe s9, s10
    CHECK(i.opcode == Opcode::kFcmpe && i.sets_flags);
    i = at(0x6e180440u); // ins v0.d[1], v2.d[0]
    CHECK(i.opcode == Opcode::kIns && i.operand_count == 2);
    CHECK(i.operands[0].vec_width == 8 && i.operands[0].vec_index == 1);
    i = at(0x4e0f1cc5u); // ins v5.b[7], w6
    CHECK(i.opcode == Opcode::kIns && i.operands[1].kind == OperandKind::kReg);
    i = at(0x0e143d07u); // umov w7, v8.s[2]
    CHECK(i.opcode == Opcode::kUmov && i.operands[1].vec_index == 2);
    i = at(0x4e072d49u); // smov x9, v10.b[3]
    CHECK(i.opcode == Opcode::kSmov && i.operands[1].vec_width == 1);
    i = at(0x1e664020u); // frinta d0, d1
    CHECK(i.opcode == Opcode::kFrinta);
    i = at(0x1e644020u); // frintn d0, d1
    CHECK(i.opcode == Opcode::kFrintn);
    i = at(0x1e64c020u); // frintp d0, d1
    CHECK(i.opcode == Opcode::kFrintp);
    i = at(0x1e654020u); // frintm d0, d1
    CHECK(i.opcode == Opcode::kFrintm);
    i = at(0x1e65c020u); // frintz d0, d1
    CHECK(i.opcode == Opcode::kFrintz);
    i = at(0x1e674020u); // frintx d0, d1
    CHECK(i.opcode == Opcode::kFrintx);
}



void test_vector_mla()
{
    /* mla/mls (vector, three same): vec_op 1/2, element size in access_width,
     * lane count in access_count; Q=0 forms keep 8 lanes. */
    Insn mla8 = at(0x0e219402u); // mla v2.8b, v0.8b, v1.8b
    CHECK(mla8.opcode == Opcode::kVecMul && mla8.vec_op == 1);
    CHECK(mla8.access_width == 1 && mla8.access_count == 8);
    Insn mla16 = at(0x4e219402u); // mla v2.16b, v0.16b, v1.16b
    CHECK(mla16.opcode == Opcode::kVecMul && mla16.vec_op == 1);
    CHECK(mla16.access_width == 1 && mla16.access_count == 16);
    Insn mla4h = at(0x0e619402u); // mla v2.4h, v0.4h, v1.4h
    CHECK(mla4h.opcode == Opcode::kVecMul && mla4h.vec_op == 1);
    CHECK(mla4h.access_width == 2 && mla4h.access_count == 4);
    Insn mla8h = at(0x4e619402u); // mla v2.8h, v0.8h, v1.8h
    CHECK(mla8h.opcode == Opcode::kVecMul && mla8h.vec_op == 1);
    CHECK(mla8h.access_width == 2 && mla8h.access_count == 8);
    Insn mls4s = at(0x6ea09402u); // mls v2.4s, v0.4s, v1.4s
    CHECK(mls4s.opcode == Opcode::kVecMul && mls4s.vec_op == 2);
    CHECK(mls4s.access_width == 4 && mls4s.access_count == 4);
    Insn mls2s = at(0x2ea09402u); // mls v2.2s, v0.2s, v1.2s
    CHECK(mls2s.opcode == Opcode::kVecMul && mls2s.vec_op == 2);
    CHECK(mls2s.access_width == 4 && mls2s.access_count == 2);
    Insn mul = at(0x4e219c02u); // mul v2.16b, v0.16b, v1.16b (vec_op stays 0)
    CHECK(mul.opcode == Opcode::kVecMul && mul.vec_op == 0);
}

void test_vector_batch3()
{
    /* tbl/tbx: Vd, 1-4 table registers, Vm index. */
    Insn tbl = at(0x4e020020u); // tbl v0.16b, {v1.16b}, v2.16b
    CHECK(tbl.opcode == Opcode::kVecTbl);
    CHECK(tbl.vec_op == 0);
    CHECK(tbl.access_width == 16);
    CHECK(tbl.operand_count == 3);
    CHECK(tbl.operands[0].kind == OperandKind::kVec && tbl.operands[0].vec == 0);
    CHECK(tbl.operands[1].kind == OperandKind::kVec && tbl.operands[1].vec == 1);
    CHECK(tbl.operands[2].kind == OperandKind::kVec && tbl.operands[2].vec == 2);
    Insn tbx = at(0x4e035020u); // tbx v0.16b, {v1.16b, v2.16b, v3.16b}, v3.16b
    CHECK(tbx.opcode == Opcode::kVecTbl && tbx.vec_op == 1 && tbx.operand_count == 5);
    Insn tbl8 = at(0x0e032020u); // tbl v0.8b, {v1.16b, v2.16b}, v2.8b
    CHECK(tbl8.opcode == Opcode::kVecTbl && tbl8.access_width == 8);

    /* zip/uzp/trn keep the element size in access_width and the lane count in
     * access_count. */
    Insn zip = at(0x4e023820u); // zip1 v0.16b, v1.16b, v2.16b
    CHECK(zip.opcode == Opcode::kVecZip && zip.vec_op == 0);
    CHECK(zip.access_width == 1 && zip.access_count == 16);
    Insn zip4s = at(0x4e823820u); // zip1 v0.4s, v1.4s, v2.4s
    CHECK(zip4s.opcode == Opcode::kVecZip && zip4s.access_width == 4 && zip4s.access_count == 4);
    Insn uzp2 = at(0x4e825820u); // uzp2 v0.4s, v1.4s, v2.4s
    CHECK(uzp2.opcode == Opcode::kVecZip && uzp2.vec_op == 3);
    Insn trn2 = at(0x0e826820u); // trn2 v0.2s, v1.2s, v2.2s
    CHECK(trn2.opcode == Opcode::kVecZip && trn2.vec_op == 5 && trn2.access_width == 4);

    /* rev16/32/64 carry the source element size. */
    Insn rev16 = at(0x4e201820u); // rev16 v0.16b, v1.16b
    CHECK(rev16.opcode == Opcode::kVecRev && rev16.vec_op == 0);
    CHECK(rev16.access_width == 1 && rev16.access_count == 16);
    Insn rev32 = at(0x6e600820u); // rev32 v0.8h, v1.8h
    CHECK(rev32.opcode == Opcode::kVecRev && rev32.vec_op == 1 && rev32.access_width == 2);
    Insn rev64 = at(0x4ea00820u); // rev64 v0.4s, v1.4s
    CHECK(rev64.opcode == Opcode::kVecRev && rev64.vec_op == 2);
    CHECK(rev64.access_width == 4 && rev64.access_count == 4);

    /* Structured SIMD loads/stores: register count from the ld/st form, lane
     * forms carry the lane index in the final vector operand. */
    Insn ld1 = at(0x4c407020u); // ld1 {v0.16b}, [x1]
    CHECK(ld1.opcode == Opcode::kVecLdStruct && ld1.vec_op == 1);
    CHECK(ld1.access_width == 1 && ld1.access_count == 16);
    CHECK(ld1.operand_count == 2 && !ld1.vec_replicate && ld1.operands[0].vec_index == -1);
    Insn ld1x2 = at(0x4c40a020u); // ld1 {v0.16b, v1.16b}, [x1]
    CHECK(ld1x2.opcode == Opcode::kVecLdStruct && ld1x2.vec_op == 1 && ld1x2.operand_count == 3);
    Insn ld2 = at(0x4c408020u); // ld2 {v0.16b, v1.16b}, [x1]
    CHECK(ld2.opcode == Opcode::kVecLdStruct && ld2.vec_op == 2);
    Insn ld3 = at(0x4c404420u); // ld3 {v0.8h, v1.8h, v2.8h}, [x1]
    CHECK(ld3.opcode == Opcode::kVecLdStruct && ld3.vec_op == 3);
    CHECK(ld3.access_width == 2 && ld3.access_count == 8);
    Insn ld4 = at(0x4c400020u); // ld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x1]
    CHECK(ld4.opcode == Opcode::kVecLdStruct && ld4.vec_op == 4 && ld4.operand_count == 5);
    Insn ld2post = at(0x4cdf8020u); // ld2 {v0.16b, v1.16b}, [x1], #32
    CHECK(ld2post.opcode == Opcode::kVecLdStruct && ld2post.writeback && ld2post.post_index);
    CHECK(ld2post.writeback_disp == 32);
    Insn ld1lane = at(0x0d400c20u); // ld1 {v0.b}[3], [x1]
    CHECK(ld1lane.opcode == Opcode::kVecLdStruct && ld1lane.operand_count == 2);
    CHECK(ld1lane.access_width == 1 && ld1lane.operands[0].vec_index == 3);
    Insn ld2lane = at(0x0d605820u); // ld2 {v0.h, v1.h}[3], [x1]
    CHECK(ld2lane.opcode == Opcode::kVecLdStruct && ld2lane.vec_op == 2);
    CHECK(ld2lane.access_width == 2 && ld2lane.operands[1].vec_index == 3);
    Insn ld3lane = at(0x0d40b020u); // ld3 {v0.s, v1.s, v2.s}[1], [x1]
    CHECK(ld3lane.opcode == Opcode::kVecLdStruct && ld3lane.vec_op == 3);
    CHECK(ld3lane.access_width == 4 && ld3lane.operands[2].vec_index == 1);
    Insn ld4lane = at(0x4d603c20u); // ld4 {v0.b, v1.b, v2.b, v3.b}[15], [x1]
    CHECK(ld4lane.opcode == Opcode::kVecLdStruct && ld4lane.vec_op == 4);
    CHECK(ld4lane.operands[3].vec_index == 15);
    Insn ld1r = at(0x4d40c020u); // ld1r {v0.16b}, [x1]
    CHECK(ld1r.opcode == Opcode::kVecLdStruct && ld1r.vec_replicate);
    CHECK(ld1r.access_count == 16);

    /* Reductions write a scalar vector element. */
    Insn addv = at(0x4e31b820u); // addv b0, v1.16b
    CHECK(addv.opcode == Opcode::kVecReduce && addv.vec_op == 0);
    CHECK(addv.access_width == 1 && addv.access_count == 16);
    Insn uminv = at(0x6e31a820u); // uminv b0, v1.16b
    CHECK(uminv.opcode == Opcode::kVecReduce && uminv.vec_op == 4);
    Insn saddlv = at(0x0e303820u); // saddlv h0, v1.8b
    CHECK(saddlv.opcode == Opcode::kVecReduce && saddlv.vec_op == 5);
    CHECK(saddlv.operands[0].vec_width == 2);
    Insn uaddlv = at(0x2e703820u); // uaddlv s0, v1.4h
    CHECK(uaddlv.opcode == Opcode::kVecReduce && uaddlv.vec_op == 6 && uaddlv.access_width == 2);

    /* sli/sri immediate shifts. */
    Insn sli = at(0x2f0a5420u); // sli v0.8b, v1.8b, #2
    CHECK(sli.opcode == Opcode::kVecShiftImm && sli.vec_op == 10 && sli.operands[2].imm == 2);
    Insn sri = at(0x6f1d4420u); // sri v0.8h, v1.8h, #3
    CHECK(sri.opcode == Opcode::kVecShiftImm && sri.vec_op == 11 && sri.operands[2].imm == 3);
}

static void test_aliases()
{
    // mneg x11, x1, x3 is MSUB x11, x1, x3, XZR: capstone reports MNEG (id 417) and
    // omits the accumulator, the decoder must synthesise the XZR operand.
    Insn a = at(0x9b03fc2bu);
    CHECK(a.opcode == Opcode::kMsub && !a.unsupported && a.operand_count == 4);
    CHECK(a.operands[0].kind == OperandKind::kReg && a.operands[0].reg.gpr == Gpr::k11);
    CHECK(a.operands[1].reg.gpr == Gpr::k1 && a.operands[2].reg.gpr == Gpr::k3);
    CHECK(a.operands[3].kind == OperandKind::kReg && a.operands[3].reg.gpr == Gpr::kZr);
    CHECK(a.operands[3].reg.width == 64 && a.operands[3].reg.is_zero());
    // The explicit msub x0, x1, x2, xzr spelling decodes to the identical shape.
    Insn b = at(0x9b02fc20u);
    CHECK(b.opcode == Opcode::kMsub && b.operand_count == 4 &&
          b.operands[3].reg.gpr == Gpr::kZr);
    // 32-bit MNEG carries the 32-bit XZR width.
    Insn bw = at(0x1b03fc2bu);
    CHECK(bw.opcode == Opcode::kMsub && bw.operand_count == 4 &&
          bw.operands[3].reg.gpr == Gpr::kZr && bw.operands[3].reg.width == 32);

    // ngc/ngcs are SBC/SBCS with Rn = XZR; NGC leaves NZCV alone, NGCS updates it.
    Insn c = at(0xda0103e0u);
    CHECK(c.opcode == Opcode::kSbc && !c.unsupported && c.operand_count == 3);
    CHECK(c.operands[0].kind == OperandKind::kReg && c.operands[0].reg.gpr == Gpr::k0);
    CHECK(c.operands[1].kind == OperandKind::kReg && c.operands[1].reg.gpr == Gpr::kZr);
    CHECK(c.operands[2].kind == OperandKind::kReg && c.operands[2].reg.gpr == Gpr::k1);
    CHECK(!c.sets_flags);
    Insn d = at(0xfa0103e0u);
    CHECK(d.opcode == Opcode::kSbc && d.operand_count == 3 &&
          d.operands[1].reg.gpr == Gpr::kZr && d.operands[1].reg.width == 64);
    CHECK(d.sets_flags);

    // Plain SBC/SBCS/ADC keep their register operands and flag behaviour.
    Insn e = at(0xda020020u);
    CHECK(e.opcode == Opcode::kSbc && e.operand_count == 3 &&
          e.operands[1].reg.gpr == Gpr::k1 && !e.sets_flags);
    Insn f = at(0xfa020020u);
    CHECK(f.opcode == Opcode::kSbc && f.operand_count == 3 && f.sets_flags);
    Insn g = at(0x9a020020u);
    CHECK(g.opcode == Opcode::kAdc && g.operand_count == 3 && !g.sets_flags);
    // MUL/MADD/MSUB/NEG still decode with their historical operand counts.
    Insn h = at(0x9b027c20u);
    CHECK(h.opcode == Opcode::kMul && h.operand_count == 3);
    Insn i = at(0xcb0103e0u);
    CHECK(i.opcode == Opcode::kNeg && i.operand_count == 2);
}

void test_fp_minmax_nm()
{
    /* ARMv8.1 fused min/max: scalar S/D and Advanced SIMD 2S/4S/2D. */
    const Insn s = at(0x1e257883u); /* fminnm s3, s4, s5 */
    CHECK(s.opcode == Opcode::kFminnm);
    CHECK(!s.unsupported && !s.trap);
    CHECK(s.operand_count == 3);
    CHECK(s.access_width == 4);
    CHECK(s.operands[0].kind == OperandKind::kVec && s.operands[0].vec == 3);

    const Insn d = at(0x1e656883u); /* fmaxnm d3, d4, d5 */
    CHECK(d.opcode == Opcode::kFmaxnm);
    CHECK(!d.unsupported);
    CHECK(d.access_width == 8);

    const Insn v4s = at(0x4ea8c4e6u); /* fminnm v6.4s, v7.4s, v8.4s */
    CHECK(v4s.opcode == Opcode::kVecFpMinMax);
    CHECK(!v4s.unsupported);
    CHECK(v4s.vec_op == 2);
    CHECK(v4s.access_width == 4 && v4s.access_count == 4);

    const Insn v2d = at(0x4e65c483u); /* fmaxnm v3.2d, v4.2d, v5.2d */
    CHECK(v2d.opcode == Opcode::kVecFpMinMax);
    CHECK(v2d.vec_op == 3);
    CHECK(v2d.access_width == 8 && v2d.access_count == 2);

    const Insn v2s = at(0x0ea8c4e6u); /* fminnm v6.2s, v7.2s, v8.2s */
    CHECK(v2s.opcode == Opcode::kVecFpMinMax);
    CHECK(v2s.vec_op == 2);
    CHECK(v2s.access_width == 4 && v2s.access_count == 2);

    const Insn plain = at(0x1e225820u); /* fmin s0, s1, s2 stays scalar */
    CHECK(plain.opcode == Opcode::kFmin);
    CHECK(plain.access_width == 4);
}

void test_lse()
{
    /* ARMv8.1 LSE atomics: capstone 4.0.2 cannot decode them, so decode_lse()
     * parses the word directly. LDADD family: size in 31-30, A in 23, R in 22,
     * opc in 15-12, Rn in 9-5, Rt in 4-0. */
    Insn add = at(0xb8280028u); // ldadd w8, w8, [x1]
    CHECK(add.opcode == Opcode::kLseAt);
    CHECK(add.access_width == 4 && add.access_count == 1 && add.lse_op == 0);
    CHECK(add.lse_order == 0);
    CHECK(add.operand_count == 3);
    CHECK(add.operands[0].kind == OperandKind::kReg && add.operands[0].reg.width == 32);
    CHECK(add.operands[1].kind == OperandKind::kMem && add.operands[1].base.gpr == Gpr::k1);
    CHECK(add.operands[2].kind == OperandKind::kReg && add.operands[2].reg.gpr == Gpr::k8);
    CHECK(std::strcmp(add.mnemonic, "ldadd") == 0);
    CHECK(at(0xb8a80028u).lse_order == 1); // ldadda
    CHECK(at(0xb8680028u).lse_order == 2); // ldaddl
    CHECK(at(0xb8e80028u).lse_order == 3); // ldaddal
    CHECK(at(0x38280028u).access_width == 1); // ldaddb
    CHECK(at(0x78280028u).access_width == 2); // ldaddh
    const Insn x = at(0xf8280028u); // ldadd x8, x8, [x1]
    CHECK(x.access_width == 8 && x.operands[0].reg.width == 64);
    const Insn st = at(0xb828003fu); // stadd w8, [x1]
    CHECK(st.opcode == Opcode::kLseAt && st.operands[2].reg.is_zero());
    CHECK(std::strcmp(st.mnemonic, "stadd") == 0);
    CHECK(at(0xb8221083u).lse_op == 1); // ldclr
    CHECK(at(0xb8222083u).lse_op == 2); // ldeor
    CHECK(at(0xb8223083u).lse_op == 3); // ldset
    CHECK(at(0xb8224083u).lse_op == 4); // ldsmax
    CHECK(at(0xb8225083u).lse_op == 5); // ldsmin
    CHECK(at(0xb8226083u).lse_op == 6); // ldumax
    CHECK(at(0xb8227083u).lse_op == 7); // ldumin
    CHECK(at(0xb8228083u).lse_op == 8); // swp

    /* CAS family: size in 31-30, A in 22, Rs in 20-16, L in 15, Rn in 9-5,
     * Rt in 4-0; bit 23 is set (the CASP class has it clear). */
    const Insn cas = at(0x88a27c83u); // cas w2, w3, [x4]
    CHECK(cas.opcode == Opcode::kLseCas && cas.access_width == 4 && cas.lse_order == 0);
    CHECK(cas.operand_count == 3);
    CHECK(cas.operands[0].reg.gpr == Gpr::k2 && cas.operands[1].reg.gpr == Gpr::k3);
    CHECK(cas.operands[2].kind == OperandKind::kMem && cas.operands[2].base.gpr == Gpr::k4);
    CHECK(at(0x88e27c83u).lse_order == 1); // casa
    CHECK(at(0x88a2fc83u).lse_order == 2); // casl
    CHECK(at(0x88e2fc83u).lse_order == 3); // casal
    CHECK(at(0x08a27c83u).access_width == 1); // casb
    CHECK(at(0x48a27c83u).access_width == 2); // cash
    CHECK(at(0xc8a27c83u).access_width == 8); // cas x
    CHECK(std::strcmp(at(0x08e2fc83u).mnemonic, "casalb") == 0);

    /* CASP and the RCpc loads are not part of this class. */
    CHECK(at(0x08227cc4u).opcode != Opcode::kLseAt);
    CHECK(at(0x08227cc4u).opcode != Opcode::kLseCas);
    CHECK(at(0xb8bfc082u).opcode != Opcode::kLseAt);
    CHECK(at(0xb8bfc082u).opcode != Opcode::kLseCas);
}

void test_fp_scalar2()
{
    /* t217: fmov vD.d[1], xN (0x9eaf0000) is a lane insert, not a full 128-bit
     * move: it becomes kIns with a 64-bit element at index 1. */
    Insn lane = at(0x9eaf0000u);
    CHECK(lane.opcode == Opcode::kIns);
    CHECK(lane.operand_count == 2);
    CHECK(lane.operands[0].kind == OperandKind::kVec && lane.operands[0].vec == 0);
    CHECK(lane.operands[0].vec_width == 8 && lane.operands[0].vec_index == 1);
    CHECK(lane.operands[1].kind == OperandKind::kReg);
    CHECK(lane.access_width == 8 && lane.access_count == 1);
    Insn lane5 = at(0x9eaf00a3u); // fmov v3.d[1], x5
    CHECK(lane5.opcode == Opcode::kIns && lane5.operands[0].vec == 3 &&
          lane5.operands[0].vec_index == 1 && (int)lane5.operands[1].reg.gpr == 5);

    /* t233: the read direction fmov xN, vD.d[1] (0x9eae0000): a 64-bit lane-1
     * extract.  The vector operand must carry vec_width 8 / vec_index 1 so both
     * engines read the high half instead of lane 0. */
    Insn read1 = at(0x9eae0009u); // fmov x9, v0.d[1]
    CHECK(read1.opcode == Opcode::kFmov && read1.operand_count == 2);
    CHECK(read1.operands[0].kind == OperandKind::kReg && read1.operands[0].reg.width == 64 &&
          (int)read1.operands[0].reg.gpr == 9);
    CHECK(read1.operands[1].kind == OperandKind::kVec && read1.operands[1].vec == 0 &&
          read1.operands[1].vec_index == 1 && read1.operands[1].vec_width == 8);
    CHECK(read1.access_width == 8 && read1.access_count == 1);

    /* Scalar fmov dN, xN keeps the full scalar move semantics. */
    Insn scalar = at(0x9e670000u);
    CHECK(scalar.opcode == Opcode::kFmov);
    CHECK(scalar.operands[0].vec_width == 8);

    /* AdvSIMD scalar integer add/sub (0x5ee2/0x7ee2 class) are integer, not
     * FP: kVecAdd/kVecSub with a 64-bit single element. */
    Insn add = at(0x5ee28400u); // add d0, d0, d2
    CHECK(add.opcode == Opcode::kVecAdd);
    CHECK(add.operands[0].vec_width == 8 && add.operands[2].vec == 2);
    CHECK(add.access_width == 8 && add.access_count == 1);
    Insn sub = at(0x7ee28400u); // sub d0, d0, d2
    CHECK(sub.opcode == Opcode::kVecSub);
    CHECK(sub.access_width == 8 && sub.access_count == 1);
    Insn add3 = at(0x5ee38441u); // add d1, d2, d3
    CHECK(add3.opcode == Opcode::kVecAdd);
    CHECK(add3.operands[0].vec == 1 && add3.operands[1].vec == 2 &&
          add3.operands[2].vec == 3);
}

void test_vector_literal()
{
    /* ldr <s|d|q>n, <label>: SIMD&FP PC-relative literal load. The target is
     * the instruction address plus the sign-extended imm19 * 4, resolved by
     * the decoder into an absolute address operand. */
    Insn q = at(0x9cfff7c1u, 0x40080000u); // ldr q1, target (target = pc - 0x108)
    CHECK(q.opcode == Opcode::kVecLdrLit);
    CHECK(q.access_width == 16 && q.access_count == 1);
    CHECK(q.operand_count == 2);
    CHECK(q.operands[0].kind == OperandKind::kVec && q.operands[0].vec == 1);
    CHECK(q.operands[1].kind == OperandKind::kImm && q.operands[1].imm == 0x4007fef8u);
    Insn s = at(0x1c000020u, 0x40080000u); // ldr s0, target (pc + 4)
    CHECK(s.opcode == Opcode::kVecLdrLit && s.access_width == 4);
    CHECK(s.operands[1].kind == OperandKind::kImm && s.operands[1].imm == 0x40080004u);
    Insn d = at(0x5c000020u, 0x40080000u); // ldr d0, target (pc + 4)
    CHECK(d.opcode == Opcode::kVecLdrLit && d.access_width == 8);
    /* Scalar literal loads keep the scalar load path. */
    Insn x = at(0x58000040u, 0x40080000u); // ldr x0, target (pc + 8)
    CHECK(x.opcode == Opcode::kLdr && x.access_width == 8);
    CHECK(x.operands[1].kind == OperandKind::kImm && x.operands[1].imm == 0x40080008u);
    Insn w = at(0x18000020u, 0x40080000u); // ldr w0, target (pc + 4)
    CHECK(w.opcode == Opcode::kLdr && w.access_width == 4);
    Insn prfm = at(0xdc000020u, 0x40080000u); // prfm literal stays unsupported
    CHECK(prfm.opcode == Opcode::kUnsupported && prfm.unsupported);
}


static void test_at()
{
    // AT uses the SYS encoding with CRn=7/CRm=8; the op1/op2 fields select the regime and
    // PAR_EL1 reports the result.  GPRs are untouched and faults are PAR-only.
    Insn a = decode(0x40080000, 0xd5087800);
    CHECK(a.opcode == Opcode::kAt && !a.unsupported && !a.trap);
    CHECK(a.at_op == 0 && std::strcmp(a.mnemonic, "at s1e1r") == 0);
    CHECK(a.operand_count == 2 && a.operands[1].kind == OperandKind::kReg);
    Insn b = decode(0x40080000, 0xd5087820);
    CHECK(b.opcode == Opcode::kAt && b.at_op == 1);
    Insn c = decode(0x40080000, 0xd5087840);
    CHECK(c.opcode == Opcode::kAt && c.at_op == 2);
    Insn d = decode(0x40080000, 0xd5087860);
    CHECK(d.opcode == Opcode::kAt && d.at_op == 3);
    // S12E1* is a stage-1 walk with stage 2 disabled in this engine.
    Insn e = decode(0x40080000, 0xd50c7880);
    CHECK(e.opcode == Opcode::kAt && e.at_op == 6);
    Insn f = decode(0x40080000, 0xd50c78a0);
    CHECK(f.opcode == Opcode::kAt && f.at_op == 7);
    // S1E2* / S12E0* need EL2 tables or a stage-2 walker: explicit traps.
    Insn g = decode(0x40080000, 0xd50c7800);
    CHECK(g.opcode == Opcode::kAt && g.unsupported);
    Insn h = decode(0x40080000, 0xd50c78c0);
    CHECK(h.opcode == Opcode::kAt && h.unsupported);
    // AT S1E1RP/WP and unknown CRm keep the generic trap.
    Insn i = decode(0x40080000, 0xd5087c00);
    CHECK(i.opcode == Opcode::kUnsupported || i.unsupported);
    Insn j = decode(0x40080000, 0xd5087000); // CRm=0, not an AT
    CHECK(j.opcode == Opcode::kUnsupported || j.unsupported);
    // PAR_EL1 is readable/writable via MRS/MSR (sysreg encoding 3,0,7,8,0 = 0xc3a0).
    Insn k = decode(0x40080000, 0xd5387401);
    CHECK(k.opcode == Opcode::kMrs && k.operands[1].kind == OperandKind::kSysReg);
    CHECK(k.operands[1].sysreg == 0xc3a0);
    Insn l = decode(0x40080000, 0xd5187402);
    CHECK(l.opcode == Opcode::kMsr && l.operands[0].kind == OperandKind::kSysReg);
    CHECK(l.operands[0].sysreg == 0xc3a0);
}

static void test_pan()
{
    // MSR PAN, #imm uses the PSTATE encoding (capstone pstate code 4) and writes
    // PSTATE.PAN; MRS/MSR PAN, Xt use the system-register encoding 3,0,4,2,0.
    Insn a = decode(0x40080000, 0xd500419f); // msr pan, #1
    CHECK(a.opcode == Opcode::kMsr && !a.unsupported && !a.trap);
    CHECK(a.operand_count == 2);
    CHECK(a.operands[0].kind == OperandKind::kPstate);
    CHECK(a.operands[0].pstate == 4);
    CHECK(a.operands[1].kind == OperandKind::kImm && a.operands[1].imm == 1);

    Insn b = decode(0x40080000, 0xd5384268); // mrs x8, pan
    CHECK(b.opcode == Opcode::kMrs && !b.unsupported);
    CHECK(b.operand_count == 2);
    CHECK(b.operands[0].kind == OperandKind::kReg && b.operands[0].reg.width == 64);
    CHECK(b.operands[1].kind == OperandKind::kSysReg && b.operands[1].sysreg == 0xc213);

    Insn c = decode(0x40080000, 0xd51b4268); // msr pan, x8
    CHECK(c.opcode == Opcode::kMsr && !c.unsupported);
    CHECK(c.operand_count == 2);
    CHECK(c.operands[0].kind == OperandKind::kSysReg && c.operands[0].sysreg == 0xda13);
    CHECK(c.operands[1].kind == OperandKind::kReg && c.operands[1].reg.width == 64);
}

static void test_twomisc()
{
    // cnt v0.8b/v2.16b: access_width 1, access_count Q-driven (8/16).
    Insn a = decode(0x40080000, 0x0e205820);
    CHECK(a.opcode == Opcode::kVecCnt && !a.unsupported);
    CHECK(a.access_width == 1 && a.access_count == 8);
    Insn b = decode(0x40080000, 0x4e205862);
    CHECK(b.opcode == Opcode::kVecCnt && b.access_count == 16);
    // rbit vector (scalar rbit stays kRbit when operands are GPRs).
    Insn c = decode(0x40080000, 0x6e605820);
    CHECK(c.opcode == Opcode::kVecRbit && c.access_count == 16);
    Insn d = decode(0x40080000, 0x2e605862);
    CHECK(d.opcode == Opcode::kVecRbit && d.access_count == 8);
    // compare with #0: cmeq/cmgt/cmge/|cmle/cmlt.
    Insn e = decode(0x40080000, 0x4ea09820);
    CHECK(e.opcode == Opcode::kVecCmp && e.vec_op == 0 && e.access_width == 4);
    CHECK(e.operands[2].kind == OperandKind::kImm && e.operands[2].imm == 0);
    Insn f = decode(0x40080000, 0x4e608820);
    CHECK(f.opcode == Opcode::kVecCmp && f.vec_op == 2 && f.access_count == 8);
    Insn g = decode(0x40080000, 0x6ee08820);
    CHECK(g.opcode == Opcode::kVecCmp && g.vec_op == 1 && g.access_count == 2);
    Insn h = decode(0x40080000, 0x6ea09820);
    CHECK(h.opcode == Opcode::kVecCmp && h.vec_op == 6);
    Insn i = decode(0x40080000, 0x4ea0a820);
    CHECK(i.opcode == Opcode::kVecCmp && i.vec_op == 7);
    // sqabs/sqneg.
    Insn j = decode(0x40080000, 0x4ea07820);
    CHECK(j.opcode == Opcode::kVecSqUnary && j.vec_op == 0 && j.access_width == 4);
    Insn k = decode(0x40080000, 0x6e207820);
    CHECK(k.opcode == Opcode::kVecSqUnary && k.vec_op == 1 && k.access_width == 1);
    // sabd/uabd/saba/uaba.
    Insn l = decode(0x40080000, 0x4ea27420);
    CHECK(l.opcode == Opcode::kVecAbdAba && l.vec_op == 0);
    Insn m = decode(0x40080000, 0x6e627420);
    CHECK(m.opcode == Opcode::kVecAbdAba && m.vec_op == 1 && m.access_width == 2);
    Insn n = decode(0x40080000, 0x4ea27c20);
    CHECK(n.opcode == Opcode::kVecAbdAba && n.vec_op == 2);
    Insn o = decode(0x40080000, 0x6e227c20);
    CHECK(o.opcode == Opcode::kVecAbdAba && o.vec_op == 3);
    // addp vector and scalar.
    Insn p = decode(0x40080000, 0x4ea2bc20);
    CHECK(p.opcode == Opcode::kVecAddp && p.vec_op == 0 && p.access_count == 4);
    Insn q = decode(0x40080000, 0x4ee2bc20);
    CHECK(q.opcode == Opcode::kVecAddp && q.vec_op == 0 && q.access_width == 8 && q.access_count == 2);
    Insn r = decode(0x40080000, 0x5ef1b820);
    CHECK(r.opcode == Opcode::kVecAddp && r.vec_op == 1 && r.access_width == 8 && r.access_count == 2);
    // shll/shll2 -> widen shift signed with shift 8; shll2 uses the upper half.
    Insn s = decode(0x40080000, 0x2e213820);
    CHECK(s.opcode == Opcode::kVecWidenShift && s.vec_op == 0 && !s.vec_upper);
    CHECK(s.access_width == 2 && s.operands[2].imm == 8);
    Insn t = decode(0x40080000, 0x6e213820);
    CHECK(t.opcode == Opcode::kVecWidenShift && t.vec_upper);
    // saturating narrow shifts.
    Insn u = decode(0x40080000, 0x0f089420);
    CHECK(u.opcode == Opcode::kVecShiftImm && u.vec_op == 12 && u.access_width == 1);
    Insn v = decode(0x40080000, 0x2f189420);
    CHECK(v.opcode == Opcode::kVecShiftImm && v.vec_op == 13 && v.access_width == 2);
    // rev kept working for the intra-8-byte form.
    Insn w = decode(0x40080000, 0x4e201820);
    CHECK(w.opcode == Opcode::kVecRev && w.vec_op == 0);
}

static void test_undefined_encoding()
{
    // Architecturally undefined encodings are flagged so P2 can deliver EC 0x00
    // to the guest vector; valid-but-unimplemented instructions stay host traps.
    Insn a = decode(0x40080000, 0xe7ffdeffu); // Apple invalid-instruction sentinel
    CHECK(a.unsupported);
    CHECK(a.undefined_encoding);
    Insn b = decode(0x40080000, 0x00001234u); // UDF #0x1234
    CHECK(b.unsupported);
    CHECK(b.undefined_encoding);
    Insn c = decode(0x40080000, 0xdeadbeefu); // unallocated
    CHECK(c.unsupported);
    CHECK(c.undefined_encoding);
    // LDAPR (FEAT_LRCPC) is implemented from the encoding (capstone 4.0.2
    // predates it, so it must still not be reported as an undefined
    // instruction).  (CASP used to be in this spot and is now kLseCasP.)
    Insn d = decode(0x40080000, 0xb8bfc082u); // ldapr w2, [x4]
    CHECK(!d.unsupported);
    CHECK(d.opcode == Opcode::kLdapr);
    CHECK(!d.undefined_encoding);
    // PRFM (literal) is a prefetch hint: already a kNop, never "undefined".
    Insn e = decode(0x40080000, 0xd8000040u);
    CHECK(e.opcode == Opcode::kNop);
    CHECK(!e.undefined_encoding);
    // An ordinary implemented instruction must never carry the flag.
    Insn f = decode(0x40080000, 0xd503201fu);
    CHECK(!f.unsupported && !f.undefined_encoding);
}

static void test_hint()
{
    // The whole HINT space decodes as a no-op; allocated low values keep their
    // dedicated opcodes (nop/yield/wfe/wfi/sev/sevl), everything from imm7 up is
    // the unallocated HINT class the Darwin kernel executes (e.g. #0x45).
    static const Opcode low[] = {Opcode::kNop,  Opcode::kYield, Opcode::kWfe,
                                 Opcode::kWfi,  Opcode::kSev,   Opcode::kSevl};
    for (unsigned imm = 0; imm < 128; ++imm) {
        const uint32_t word = 0xd503201fu | (imm << 5);
        Insn i = decode(0x40080000, word);
        CHECK(!i.unsupported);
        if (imm < 6)
            CHECK(i.opcode == low[imm]);
        else if (imm == 6)
            CHECK(i.opcode == Opcode::kWfe); // WFIT timeout variant of WFE
        else if (imm == 7)
            CHECK(i.opcode == Opcode::kNop); // XPACLRI is a no-op without keys
        else {
            CHECK(i.opcode == Opcode::kNop);
            CHECK(i.operand_count == 0);
        }
    }
    Insn k = decode(0x40080000, 0xd50328bfu); // hint #0x45 (kernel +0x2CC208)
    CHECK(k.opcode == Opcode::kNop && !k.unsupported);
    Insn b = decode(0x40080000, 0xd503245fu); // bti c
    CHECK(b.opcode == Opcode::kNop && !b.unsupported);
    Insn e = decode(0x40080000, 0xd503221fu); // esb
    CHECK(e.opcode == Opcode::kNop && !e.unsupported);
    Insn c = decode(0x40080000, 0xd503229fu); // csdb
    CHECK(c.opcode == Opcode::kNop && !c.unsupported);
    // WFIT keeps the bounded WFE yield; XPACLRI must NOT park the vCPU.
    Insn w6 = decode(0x40080000, 0xd50320dfu);
    CHECK(w6.opcode == Opcode::kWfe);
    Insn w7 = decode(0x40080000, 0xd50320ffu);
    CHECK(w7.opcode == Opcode::kNop && !w7.unsupported);
    CHECK(std::strcmp(w7.mnemonic, "xpaclri") == 0);
}

static void test_pauth()
{
    // Modifier forms (auth_op 0..7): Xd = PACIA(Xd, Xn) under identity signing/auth,
    // i.e. Xd is unchanged; Xn is only the modifier and must never be the source.
    struct {
        uint32_t raw;
        const char *mnemonic;
        unsigned rd;
        unsigned rn;
    } const movs[] = {
        {0xdac10020u, "pacia", 0, 1}, // pacia x0, x1
        {0xdac10420u, "pacib", 0, 1}, // pacib x0, x1
        {0xdac10820u, "pacda", 0, 1}, // pacda x0, x1
        {0xdac10c20u, "pacdb", 0, 1}, // pacdb x0, x1
        {0xdac11041u, "autia", 1, 2}, // autia x1, x2
        {0xdac11441u, "autib", 1, 2}, // autib x1, x2
        {0xdac11841u, "autda", 1, 2}, // autda x1, x2
        {0xdac11c41u, "autdb", 1, 2}, // autdb x1, x2
    };
    for (const auto &entry : movs) {
        Insn i = decode(0x40080000, entry.raw);
        CHECK(!i.unsupported);
        CHECK(i.opcode == Opcode::kMov);
        CHECK(i.operand_count == 2);
        CHECK(std::strcmp(i.mnemonic, entry.mnemonic) == 0);
        CHECK(i.operands[0].kind == OperandKind::kReg);
        CHECK(i.operands[1].kind == OperandKind::kReg);
        CHECK(i.operands[0].reg.width == 64 && i.operands[1].reg.width == 64);
        CHECK(static_cast<unsigned>(i.operands[0].reg.gpr) == entry.rd);
        CHECK(static_cast<unsigned>(i.operands[1].reg.gpr) == entry.rd);
    }
    // Z forms (auth_op 8..15) keep Xd: identity signing/authentication is a no-op.
    struct {
        uint32_t raw;
        const char *mnemonic;
    } const nops[] = {
        {0xdac123e0u, "paciza"},  // paciza x0  (AVPBooter +0x156298)
        {0xdac127ffu, "pacizb"},  // pacizb x31
        {0xdac12be0u, "pacdza"},  // pacdza x0
        {0xdac12fffu, "pacdzb"},  // pacdzb x31
        {0xdac133f1u, "autiza"},  // autiza x17 (AVPBooter +0x155220)
        {0xdac137ffu, "autizb"},  // autizb x31
        {0xdac13be0u, "autdza"},  // autdza x0
        {0xdac13fffu, "autdzb"},  // autdzb x31
        {0xdac143e0u, "xpaci"},   // xpaci x0
        {0xdac147ffu, "xpacd"},   // xpacd x31
    };
    for (const auto &entry : nops) {
        Insn i = decode(0x40080000, entry.raw);
        CHECK(!i.unsupported);
        CHECK(i.opcode == Opcode::kNop);
        CHECK(i.operand_count == 0);
        CHECK(std::strcmp(i.mnemonic, entry.mnemonic) == 0);
    }
    // The Z and XPAC forms carry no modifier register: Rn must be 11111.
    Insn bad_z = decode(0x40080000, 0xdac12201u); // PACIZA form with Rn = 1
    CHECK(bad_z.unsupported || bad_z.opcode != Opcode::kNop);
    Insn bad_x = decode(0x40080000, 0xdac14001u); // XPACI form with Rn = 0
    CHECK(bad_x.unsupported || bad_x.opcode != Opcode::kNop);
    // auth_op 18..63 is not PAuth at all.
    Insn other = decode(0x40080000, 0xdac14800u); // auth_op 18
    CHECK(other.unsupported || other.opcode != Opcode::kMov);

    // Authenticated branches degrade to the plain branch under identity auth.
    Insn retaa = decode(0x40080000, 0xd65f0bffu);
    CHECK(!retaa.unsupported && retaa.opcode == Opcode::kRet);
    Insn retab = decode(0x40080000, 0xd65f0fffu);
    CHECK(!retab.unsupported && retab.opcode == Opcode::kRet);
    Insn eretaa = decode(0x40080000, 0xd69f0bffu);
    CHECK(!eretaa.unsupported && eretaa.opcode == Opcode::kEret);
    Insn eretab = decode(0x40080000, 0xd69f0fffu);
    CHECK(!eretab.unsupported && eretab.opcode == Opcode::kEret);

    /* Pointer-authenticated branches (FEAT_PAuth): under identity auth BRAA/BLRAA and
     * their Z forms are plain BR/BLR of the target register.  iBoot's memset caller
     * (`blraaz x24` at 0x700a8808) took an Undefined Instruction exception before the
     * class was decoded, which halted the boot right after the bootROM SVC #3. */
    struct {
        uint32_t raw;
        Opcode opcode;
        const char *mnemonic;
        unsigned reg;
    } const auth_branches[] = {
        {0xd63f0b1fu, Opcode::kBlr, "blraaz", 24}, // blraaz x24 (Z form, key A)
        {0xd61f0b1fu, Opcode::kBr, "braaz", 24},   // braaz x24
        {0xd63f0f1fu, Opcode::kBlr, "blrabz", 24}, // blrabz x24 (key B)
        {0xd73f09eeu, Opcode::kBlr, "blraa", 15},  // blraa x15, x14
        {0xd71f0befu, Opcode::kBr, "braa", 31},    // braa xzr, x15
        {0xd63f0fffu, Opcode::kBlr, "blrabz", 31}, // blrabz xzr (key B, Z form)
        {0xd73f0c22u, Opcode::kBlr, "blrab", 1},   // blrab x1, x2
        {0xd71f0822u, Opcode::kBr, "braa", 1},     // braa x1, x2
    };
    for (const auto &entry : auth_branches) {
        Insn i = decode(0x40080000, entry.raw);
        CHECK(!i.unsupported);
        CHECK(i.opcode == entry.opcode);
        CHECK(std::strcmp(i.mnemonic, entry.mnemonic) == 0);
        CHECK(i.operand_count == 1);
        CHECK(i.operands[0].kind == OperandKind::kReg);
        if (i.operands[0].kind == OperandKind::kReg && entry.reg != 31)
            CHECK(static_cast<unsigned>(i.operands[0].reg.gpr) == entry.reg);
    }
}

static void test_vecdup()
{
    // DUP (element): 4S/2S/16B/8B/2D/4H with source lane index from imm5.
    Insn a = decode(0x40080000, 0x4e0c0401u); // dup v1.4s, v0.s[1]
    CHECK(a.opcode == Opcode::kDup && !a.unsupported && a.vec_op == 1);
    CHECK(a.access_width == 4 && a.access_count == 4);
    CHECK(a.operands[1].vec_index == 1);
    Insn b = decode(0x40080000, 0x0e0c0401u); // dup v1.2s, v0.s[1]
    CHECK(b.opcode == Opcode::kDup && b.vec_op == 1);
    CHECK(b.access_width == 4 && b.access_count == 2);
    Insn c = decode(0x40080000, 0x4e1f0401u); // dup v1.16b, v0.b[15]
    CHECK(c.opcode == Opcode::kDup && c.vec_op == 1);
    CHECK(c.access_width == 1 && c.access_count == 16);
    CHECK(c.operands[1].vec_index == 15);
    Insn d = decode(0x40080000, 0x0e070401u); // dup v1.8b, v0.b[3]
    CHECK(d.access_width == 1 && d.access_count == 8);
    CHECK(d.operands[1].vec_index == 3);
    Insn e = decode(0x40080000, 0x4e180401u); // dup v1.2d, v0.d[1]
    CHECK(e.opcode == Opcode::kDup && e.vec_op == 1);
    CHECK(e.access_width == 8 && e.access_count == 2);
    CHECK(e.operands[1].vec_index == 1);
    Insn f = decode(0x40080000, 0x0e0a0401u); // dup v1.4h, v0.h[2]
    CHECK(f.access_width == 2 && f.access_count == 4);
    CHECK(f.operands[1].vec_index == 2);

    // DUP (general) must keep vec_op 0.
    Insn g = decode(0x40080000, 0x4e040c20u); // dup v0.4s, w1
    CHECK(g.opcode == Opcode::kDup && g.vec_op == 0);
    CHECK(g.access_width == 4 && g.access_count == 4);
    Insn h = decode(0x40080000, 0x4e080c00u); // dup v0.2d, x0
    CHECK(h.vec_op == 0 && h.access_width == 8 && h.access_count == 2);
    Insn i = decode(0x40080000, 0x4e010c40u); // dup v0.16b, w2
    CHECK(i.vec_op == 0 && i.access_width == 1 && i.access_count == 16);

    // INS (element) and INS (general), byte element mov aliases.
    Insn j = decode(0x40080000, 0x6e0c4420u); // ins v0.s[1], v1.s[2]
    CHECK(j.opcode == Opcode::kIns && !j.unsupported);
    CHECK(j.operands[0].vec_width == 4 && j.operands[0].vec_index == 1);
    CHECK(j.operands[1].kind == OperandKind::kVec);
    CHECK(j.operands[1].vec_index == 2);
    Insn k = decode(0x40080000, 0x4e061c40u); // ins v0.h[1], w2
    CHECK(k.opcode == Opcode::kIns && k.operands[0].vec_index == 1);
    CHECK(k.operands[0].vec_width == 2 && k.operands[1].kind == OperandKind::kReg);
    Insn l = decode(0x40080000, 0x4e071c20u); // mov v0.b[3], w1
    CHECK(l.opcode == Opcode::kIns && l.operands[0].vec_width == 1);
    CHECK(l.operands[0].vec_index == 3);
    Insn m = decode(0x40080000, 0x0e073c01u); // umov w1, v0.b[3]
    CHECK(m.opcode == Opcode::kUmov && m.operands[0].kind == OperandKind::kReg);
    CHECK(m.operands[1].vec_width == 1 && m.operands[1].vec_index == 3);
}

static void test_adalp()
{
    Insn a = decode(0x1000, 0x4e206820u); /* sadalp v0.8h, v1.16b */
    CHECK(a.opcode == Opcode::kVecAdalp);
    CHECK(!a.unsupported);
    CHECK(a.vec_op == 0);
    CHECK(a.access_width == 1);
    CHECK(a.access_count == 16);

    Insn b = decode(0x1000, 0x6e606820u); /* uadalp v0.4s, v1.8h */
    CHECK(b.opcode == Opcode::kVecAdalp);
    CHECK(b.vec_op == 1);
    CHECK(b.access_width == 2);
    CHECK(b.access_count == 8);

    Insn c = decode(0x1000, 0x6ea06880u); /* uadalp v0.2d, v4.4s (kernel stop word) */
    CHECK(c.opcode == Opcode::kVecAdalp);
    CHECK(c.vec_op == 1);
    CHECK(c.access_width == 4);
    CHECK(c.access_count == 4);

    Insn d = decode(0x1000, 0x0ea06820u); /* sadalp v0.1d, v1.2s */
    CHECK(d.opcode == Opcode::kVecAdalp);
    CHECK(d.access_width == 4);
    CHECK(d.access_count == 2);

    Insn e = decode(0x1000, 0x0e606820u); /* sadalp v0.2s, v1.4h */
    CHECK(e.opcode == Opcode::kVecAdalp);
    CHECK(e.access_width == 2);
    CHECK(e.access_count == 4);
}

static void test_pair_addl()
{
    /* uaddlp/saddlp: same shape as adalp, op bit 1 = plain pairwise add long. */
    Insn a = decode(0x1000, 0x6e202820u); /* uaddlp v0.8h, v1.16b */
    CHECK(a.opcode == Opcode::kVecAdalp && !a.unsupported);
    CHECK(a.vec_op == 3);
    CHECK(a.access_width == 1 && a.access_count == 16);
    CHECK(std::strcmp(a.mnemonic, "uaddlp") == 0);

    Insn b = decode(0x1000, 0x4e202820u); /* saddlp v0.8h, v1.16b */
    CHECK(b.opcode == Opcode::kVecAdalp && b.vec_op == 2);
    CHECK(b.access_width == 1 && b.access_count == 16);
    CHECK(std::strcmp(b.mnemonic, "saddlp") == 0);

    Insn c = decode(0x1000, 0x6e602820u); /* uaddlp v0.4s, v1.8h */
    CHECK(c.opcode == Opcode::kVecAdalp && c.vec_op == 3);
    CHECK(c.access_width == 2 && c.access_count == 8);

    Insn d = decode(0x1000, 0x6ea02820u); /* uaddlp v0.2d, v1.4s */
    CHECK(d.opcode == Opcode::kVecAdalp && d.vec_op == 3);
    CHECK(d.access_width == 4 && d.access_count == 4);

    Insn e = decode(0x1000, 0x2e202820u); /* uaddlp v0.4h, v1.8b (Q=0) */
    CHECK(e.opcode == Opcode::kVecAdalp && e.vec_op == 3);
    CHECK(e.access_width == 1 && e.access_count == 8);

    Insn f = decode(0x1000, 0x2e602820u); /* uaddlp v0.2s, v1.4h (Q=0) */
    CHECK(f.opcode == Opcode::kVecAdalp && f.vec_op == 3);
    CHECK(f.access_width == 2 && f.access_count == 4);

    Insn g = decode(0x1000, 0x2ea02820u); /* uaddlp v0.1d, v1.2s (Q=0) */
    CHECK(g.opcode == Opcode::kVecAdalp && g.vec_op == 3);
    CHECK(g.access_width == 4 && g.access_count == 2);

    /* The kernel stop word from the 7G -smp 1 hunt: uaddlp v12.8h, v9.16b. */
    Insn h = decode(0xffffff00759aeacull, 0x6e20292cu);
    CHECK(h.opcode == Opcode::kVecAdalp && h.vec_op == 3);
    CHECK(h.operands[0].vec == 12 && h.operands[1].vec == 9);
    CHECK(h.access_width == 1 && h.access_count == 16);
}

static void test_vecmax()
{
    // smax/umax/smin/umin: 16B, 8B, 8H, 4H, 4S, 2S.
    Insn a = decode(0x40080000, 0x4e226420u); // smax v0.16b, v1.16b, v2.16b
    CHECK(a.opcode == Opcode::kVecMinMax && !a.unsupported);
    CHECK(a.vec_op == 0 && a.access_width == 1 && a.access_count == 16);
    Insn b = decode(0x40080000, 0x2e226420u); // umax v0.8b
    CHECK(b.opcode == Opcode::kVecMinMax && b.vec_op == 1);
    CHECK(b.access_width == 1 && b.access_count == 8);
    Insn c = decode(0x40080000, 0x4e626c20u); // smin v0.8h
    CHECK(c.opcode == Opcode::kVecMinMax && c.vec_op == 2);
    CHECK(c.access_width == 2 && c.access_count == 8);
    Insn d = decode(0x40080000, 0x6e626420u); // umax v0.8h
    CHECK(d.opcode == Opcode::kVecMinMax && d.vec_op == 1);
    Insn e = decode(0x40080000, 0x4ea26c20u); // smin v0.4s
    CHECK(e.opcode == Opcode::kVecMinMax && e.vec_op == 2);
    CHECK(e.access_width == 4 && e.access_count == 4);
    Insn f = decode(0x40080000, 0x2ea26420u); // umax v0.2s
    CHECK(f.opcode == Opcode::kVecMinMax && f.vec_op == 1);
    CHECK(f.access_width == 4 && f.access_count == 2);
    // UMIN (vec_op 3) byte and 16-bit forms.
    Insn g = decode(0x40080000, 0x2e226c20u); // umin v0.8b
    CHECK(g.opcode == Opcode::kVecMinMax && g.vec_op == 3 && g.access_count == 8);
    Insn h = decode(0x40080000, 0x6e626c20u); // umin v0.8h
    CHECK(h.opcode == Opcode::kVecMinMax && h.vec_op == 3 && h.access_width == 2);

    // Pairwise forms.
    Insn p = decode(0x40080000, 0x4e22a420u); // smaxp v0.16b
    CHECK(p.opcode == Opcode::kVecMinMaxP && p.vec_op == 0);
    CHECK(p.access_width == 1 && p.access_count == 16);
    Insn q = decode(0x40080000, 0x2e22ac20u); // uminp v0.8b
    CHECK(q.opcode == Opcode::kVecMinMaxP && q.vec_op == 3 && q.access_count == 8);
    Insn r = decode(0x40080000, 0x6e22a420u); // umaxp v0.16b
    CHECK(r.opcode == Opcode::kVecMinMaxP && r.vec_op == 1);
    Insn t = decode(0x40080000, 0x4ea2ac20u); // sminp v0.4s
    CHECK(t.opcode == Opcode::kVecMinMaxP && t.vec_op == 2);
    CHECK(t.access_width == 4 && t.access_count == 4);

    // The 2D forms do not exist; the closest encodings must not decode as min/max.
    Insn u = decode(0x40080000, 0x4ee26420u);
    CHECK(u.opcode != Opcode::kVecMinMax || u.unsupported);
}

static void test_vecimm()
{
    // MOVI 16B/8B (cmode 1110, op=0): byte replicated pattern.
    Insn a = decode(0x40080000, 0x4f00e640u); // movi v0.16b, #0x12
    CHECK(a.opcode == Opcode::kVecMovi && !a.unsupported);
    CHECK(a.access_width == 1 && a.access_count == 16);
    CHECK(a.operands[1].kind == OperandKind::kImm && a.operands[1].imm == 0x12121212ull);
    Insn b = decode(0x40080000, 0x0f00e640u); // movi v0.8b, #0x12
    CHECK(b.opcode == Opcode::kVecMovi && b.access_count == 8);
    // MOVI 8H lsl #0/#8 (cmode 1000/1010).
    Insn c = decode(0x40080000, 0x4f008640u);
    CHECK(c.opcode == Opcode::kVecMovi && c.access_width == 2 && c.access_count == 8);
    CHECK(c.operands[1].imm == 0x00120012ull);
    Insn d = decode(0x40080000, 0x4f00a640u);
    CHECK(d.access_width == 2 && d.operands[1].imm == 0x12001200ull);
    // MOVI 4S all LSL amounts and the MSL forms.
    Insn e = decode(0x40080000, 0x4f006640u); // lsl #24
    CHECK(e.opcode == Opcode::kVecMovi && e.access_width == 4 && e.access_count == 4);
    CHECK(e.operands[1].imm == 0x12000000ull);
    Insn f = decode(0x40080000, 0x4f00c640u); // msl #8 -> 0x12ff
    CHECK(f.access_width == 4 && f.operands[1].imm == 0x12ffull);
    Insn g = decode(0x40080000, 0x4f00d640u); // msl #16 -> 0x12ffff
    CHECK(g.operands[1].imm == 0x12ffffull);
    // MVNI (op=1): inverted pattern, including MSL.
    Insn h = decode(0x40080000, 0x6f000640u);
    CHECK(h.opcode == Opcode::kVecMvni && h.operands[1].imm == 0xffffffedull);
    Insn i = decode(0x40080000, 0x6f00c640u);
    CHECK(i.opcode == Opcode::kVecMvni && i.operands[1].imm == 0xffffed00ull);
    // 64-bit: byte-replicated (op=0) and expanded (op=1), D and 2D forms.
    Insn j = decode(0x40080000, 0x6f00e420u); // movi v0.2d, #0xff
    CHECK(j.opcode == Opcode::kVecMovi && j.access_width == 8 && j.access_count == 2);
    CHECK(j.operands[1].imm == 0xffull);
    Insn k = decode(0x40080000, 0x2f00e5e0u); // movi d0, #0x000000ffffffff
    CHECK(k.opcode == Opcode::kVecMovi && k.access_count == 1);
    CHECK(k.operands[1].imm == 0xffffffffull);
    Insn l = decode(0x40080000, 0x6f01e7e0u); // movi v0.2d, #0x00ffffffffffff
    CHECK(l.operands[1].imm == 0x00ffffffffffffull);
    // ORR/BIC (vector, immediate): two operands, destination is also the source.
    Insn m = decode(0x40080000, 0x4f0717e0u); // orr v0.4s, #0xff
    CHECK(m.opcode == Opcode::kVecOrrImm && m.access_width == 4 && m.access_count == 4);
    CHECK(m.operands[1].imm == 0xff && m.operands[1].shift_amount == 0);
    Insn n = decode(0x40080000, 0x4f07b7e0u); // orr v0.8h, #0xff, lsl #8
    CHECK(n.opcode == Opcode::kVecOrrImm && n.access_width == 2 && n.access_count == 8);
    CHECK(n.operands[1].shift_amount == 8);
    Insn o = decode(0x40080000, 0x6f0717e0u); // bic v0.4s, #0xff
    CHECK(o.opcode == Opcode::kVecBicImm && o.access_width == 4 && o.operands[1].imm == 0xff);
    // FMOV (vector, immediate): single, double and half precision.
    Insn p = decode(0x40080000, 0x4f03f600u); // fmov v0.4s, #1.0
    CHECK(p.opcode == Opcode::kVecFmovImm && p.access_width == 4 && p.access_count == 4);
    CHECK(p.operands[1].imm == 0x3f800000ull);
    Insn q = decode(0x40080000, 0x6f03f600u); // fmov v0.2d, #1.0
    CHECK(q.opcode == Opcode::kVecFmovImm && q.access_width == 8 && q.access_count == 2);
    CHECK(q.operands[1].imm == 0x3ff0000000000000ull);
    Insn r = decode(0x40080000, 0x4f03fe00u); // fmov v0.8h, #1.0
    CHECK(r.opcode == Opcode::kVecFmovImm && r.access_width == 2 && r.access_count == 8);
    CHECK(r.operands[1].imm == 0x3c00ull);
    // The scalar FMOV (immediate) encodings stay on the FP path.
    Insn t = decode(0x40080000, 0x1e2e1000u); // fmov s0, #1.0
    CHECK(t.opcode == Opcode::kFmov && t.access_width == 4);
    // MVNI with 16-bit lanes is architectural (assembles as mvni v0.8h, #0x12);
    // only FMOV half with op=1 is unallocated.
    Insn u = decode(0x40080000, 0x6f008640u);
    CHECK(u.opcode == Opcode::kVecMvni);
    CHECK(u.access_width == 2 && u.access_count == 8);
    CHECK(u.operands[1].imm == (0xffedull | (0xffedull << 16)));
    Insn v = decode(0x40080000, 0x6f03fe00u); // fmov v0.8h with op=1
    CHECK(v.unsupported);
}

static void test_casp()
{
    /* CASP family: class 001000 with bit 23 clear (the CAS class has it set).
     * Rs (bits 20-16) starts the compare pair, Rt (bits 4-0) the store pair,
     * Rn (bits 9-5) is the base; pairs are even and consecutive. */
    const Insn c = at(0x48207d02u); // casp x0, x1, x2, x3, [x8]
    CHECK(c.opcode == Opcode::kLseCasP);
    CHECK(c.access_width == 8 && c.access_count == 2 && c.lse_order == 0);
    CHECK(c.operand_count == 5);
    CHECK(c.operands[0].reg.gpr == Gpr::k0 && c.operands[0].reg.width == 64);
    CHECK(c.operands[1].reg.gpr == Gpr::k1);
    CHECK(c.operands[2].reg.gpr == Gpr::k2 && c.operands[3].reg.gpr == Gpr::k3);
    CHECK(c.operands[4].kind == OperandKind::kMem && c.operands[4].base.gpr == Gpr::k8);
    CHECK(std::strcmp(c.mnemonic, "casp") == 0);
    CHECK(at(0x48607d02u).lse_order == 1); // caspa
    CHECK(at(0x4820fd02u).lse_order == 2); // caspl
    CHECK(at(0x4860fd02u).lse_order == 3); // caspal
    const Insn w = at(0x08207d02u); // casp w0, w1, w2, w3, [x8]
    CHECK(w.opcode == Opcode::kLseCasP && w.access_width == 4);
    CHECK(w.operands[0].reg.width == 32 && w.operands[2].reg.width == 32);
    /* Odd pair starts are unallocated (QEMU trans_CASP rejects them). */
    const Insn odd_cmp = at(0x48217d02u); // Rs = 1
    CHECK(odd_cmp.unsupported && odd_cmp.undefined_encoding);
    const Insn odd_store = at(0x48207d03u); // Rt = 3
    CHECK(odd_store.unsupported && odd_store.undefined_encoding);
}

int main()
{
    test_arithmetic();
    test_logical();
    test_moves_and_shifts();
    test_conditions();
    test_branches();
    test_memory();
    test_system();
    test_bitfield_aliases();
    test_exclusive_and_barriers();
    test_unsupported();
    test_vector_memory();
    test_vector_batch();
    test_fp_scalar();
    test_vector_batch3();
    test_vector_mla();
    test_fp_scalar2();
    test_vector_literal();
    test_lse();
    test_casp();
    test_twomisc();
    test_at();
    test_pan();
    test_fp_minmax_nm();
    test_aliases();
    test_vecimm();
    test_vecmax();
    test_vecdup();
    test_hint();
    test_pauth();
    test_adalp();
    test_pair_addl();
    test_undefined_encoding();

    if (g_failures != 0) {
        std::fprintf(stderr, "decode_test: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("decode_test: %d checks passed\n", g_checks);
    return 0;
    {
        Insn ldapr = decode(0x1000, 0xb8bfc020u);
        CHECK(ldapr.opcode != Opcode::kLse);
    }
}
