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

    i = at(0xb8200041u); // ldadd w0, w1, [x2] (LSE)
    CHECK(i.opcode == Opcode::kLse);
    CHECK(i.trap);
    CHECK(!i.unsupported);
    CHECK(std::strcmp(i.mnemonic, "lse") == 0);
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
