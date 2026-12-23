// SPDX-License-Identifier: MIT
/* minijit.cpp — stack-slot x86-64 emitter for the integer subset of lift.cpp IR. */
#include "minijit.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Type.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace xlt
{
namespace
{
using namespace llvm;

enum Reg : int { RAX = 0, RCX = 1, RDX = 2, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, RBP = 5 };

void *alloc_exec(size_t n, size_t align);

int tyBits(Type *t)
{
    if (t->isPointerTy())
        return 64;
    if (!t->isIntegerTy())
        return 0;
    const unsigned b = t->getIntegerBitWidth();
    if (b == 1 || b == 8 || b == 16 || b == 32 || b == 64)
        return static_cast<int>(b);
    return 0;
}

int tyBytes(Type *t)
{
    const int b = tyBits(t);
    return b == 1 ? 1 : b / 8;
}

class MiniCompiler
{
  public:
    Module &M;
    Function *F;
    const DataLayout &DL;
    const std::function<bool(const std::string &, uint64_t *)> &resolve;
    std::vector<uint8_t> code;
    bool failed = false;
    std::string reason;
    unsigned dis = 0;
    enum
    {
        D_GEP = 1,
        D_ICMP = 2,
        D_SELECT = 4,
        D_SEXT = 8,
        D_I32 = 16,
        D_I8 = 32,
        D_CALL = 64,
        D_TAIL = 128,
        D_ATOMIC = 256,
        D_SHIFT = 512,
        D_MULDIV = 1024,
        D_SIGNED = 2048,
        D_LOAD8 = 4096,
        D_STORE8 = 8192,
        D_ICMP8 = 16384,
        D_BIN8 = 32768,
        D_CAST8 = 65536,
        D_CALL8 = 131072,
        D_SEL8 = 262144,
        D_PHI8 = 524288,
        D_ZEXT8 = 1048576,
        D_SEXT8 = 2097152,
        D_TRUNC8 = 4194304,
    };

    void parse_disable()
    {
        const char *e = std::getenv("XLT_MINIJIT_DISABLE");
        if (e == nullptr)
            return;
        std::string s(e);
        size_t p = 0;
        while (p <= s.size())
        {
            const size_t c = s.find(',', p);
            const std::string tok = s.substr(p, c == std::string::npos ? std::string::npos : c - p);
            if (tok == "gep") dis |= D_GEP;
            else if (tok == "icmp") dis |= D_ICMP;
            else if (tok == "select") dis |= D_SELECT;
            else if (tok == "sext") dis |= D_SEXT;
            else if (tok == "i32") dis |= D_I32;
            else if (tok == "i8") dis |= D_I8;
            else if (tok == "call") dis |= D_CALL;
            else if (tok == "tail") dis |= D_TAIL;
            else if (tok == "atomic") dis |= D_ATOMIC;
            else if (tok == "shift") dis |= D_SHIFT;
            else if (tok == "muldiv") dis |= D_MULDIV;
            else if (tok == "signed") dis |= D_SIGNED;
            else if (tok == "load8") dis |= D_LOAD8;
            else if (tok == "store8") dis |= D_STORE8;
            else if (tok == "icmp8") dis |= D_ICMP8;
            else if (tok == "bin8") dis |= D_BIN8;
            else if (tok == "cast8") dis |= D_CAST8;
            else if (tok == "call8") dis |= D_CALL8;
            else if (tok == "sel8") dis |= D_SEL8;
            else if (tok == "phi8") dis |= D_PHI8;
            else if (tok == "zext8") dis |= D_ZEXT8;
            else if (tok == "sext8") dis |= D_SEXT8;
            else if (tok == "trunc8") dis |= D_TRUNC8;
            if (c == std::string::npos)
                break;
            p = c + 1;
        }
    }

    MiniCompiler(Module &m, Function *f, const DataLayout &dl,
                 const std::function<bool(const std::string &, uint64_t *)> &res)
        : M(m), F(f), DL(dl), resolve(res)
    {
        parse_disable();
    }

    void fail(const std::string &r)
    {
        if (!failed) {
            failed = true;
            reason = r;
        }
    }
    void fail(const char *r) { fail(std::string(r)); }
    std::string describe(const Value *v) const
    {
        std::string s;
        llvm::raw_string_ostream os(s);
        v->print(os);
        os.flush();
        for (char &ch : s)
            if (ch == '\n' || ch == '\r')
                ch = ' ';
        if (s.size() > 160) {
            s.resize(160);
            s += "...";
        }
        return s;
    }

    /* ---- low level bytes ---- */
    void b8(uint8_t v) { code.push_back(v); }
    void b32(uint32_t v)
    {
        b8(static_cast<uint8_t>(v));
        b8(static_cast<uint8_t>(v >> 8));
        b8(static_cast<uint8_t>(v >> 16));
        b8(static_cast<uint8_t>(v >> 24));
    }
    void b64(uint64_t v)
    {
        for (int i = 0; i < 8; i++)
            b8(static_cast<uint8_t>(v >> (8 * i)));
    }
    uint8_t rex(bool w, int regf, int rmf) const
    {
        return static_cast<uint8_t>(0x40 | (w ? 8u : 0u) | (((regf >> 3) & 1) << 2) | ((rmf >> 3) & 1));
    }
    void patch32(size_t pos, size_t target)
    {
        const int64_t off = static_cast<int64_t>(target) - static_cast<int64_t>(pos + 4);
        const uint32_t o = static_cast<uint32_t>(static_cast<int32_t>(off));
        code[pos] = static_cast<uint8_t>(o);
        code[pos + 1] = static_cast<uint8_t>(o >> 8);
        code[pos + 2] = static_cast<uint8_t>(o >> 16);
        code[pos + 3] = static_cast<uint8_t>(o >> 24);
    }

    /* ---- encoders ---- */
    void mov_imm(int reg, uint64_t v)
    {
        b8(static_cast<uint8_t>(0x48 | ((reg >> 3) & 1)));
        b8(static_cast<uint8_t>(0xB8 | (reg & 7)));
        b64(v);
    }
    void mov_rr64(int dst, int src)
    {
        b8(rex(true, src, dst));
        b8(0x89);
        b8(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
    }
    void load_slot_reg(int reg, int32_t disp)
    {
        b8(rex(true, reg, RBP));
        b8(0x8B);
        b8(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 5));
        b32(static_cast<uint32_t>(disp));
    }
    void store_slot_reg(int32_t disp, int reg)
    {
        b8(rex(true, reg, RBP));
        b8(0x89);
        b8(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 5));
        b32(static_cast<uint32_t>(disp));
    }
    void lea_rax_rbp(int32_t disp) { b8(0x48); b8(0x8D); b8(0x85); b32(static_cast<uint32_t>(disp)); }
    void alu_rcx(uint8_t op32, uint8_t op8, int bytes)
    {
        if (bytes == 8) { b8(0x48); b8(op32); b8(0xC8); }
        else if (bytes == 4) { b8(op32); b8(0xC8); }
        else if (bytes == 1) { b8(op8); b8(0xC8); }
        else if (bytes == 2) { b8(0x66); b8(op32); b8(0xC8); }
        else fail("alu width");
    }
    void imul_rcx(int bytes)
    {
        if (bytes == 8) b8(0x48);
        else if (bytes == 2) b8(0x66);
        b8(0x0F); b8(0xAF); b8(0xC1);
    }
    void shift_rcx(int op, int bytes)
    {
        if (bytes == 8) { b8(0x48); b8(0xD3); }
        else if (bytes == 4) { b8(0xD3); }
        else if (bytes == 1) { b8(0xD2); }
        else if (bytes == 2) { b8(0x66); b8(0xD3); }
        else { fail("shift width"); return; }
        b8(static_cast<uint8_t>(0xC0 | (op << 3)));
    }
    void test_rax() { b8(0x48); b8(0x85); b8(0xC0); }
    void setcc_al(int cc) { b8(0x0F); b8(static_cast<uint8_t>(0x90 + cc)); b8(0xC0); }
    size_t jcc(int cc)
    {
        b8(0x0F);
        b8(static_cast<uint8_t>(0x80 + cc));
        const size_t pos = code.size();
        b32(0);
        return pos;
    }
    size_t jmp_rel()
    {
        b8(0xE9);
        const size_t pos = code.size();
        b32(0);
        return pos;
    }
    void call_r11() { b8(0x41); b8(0xFF); b8(0xD3); }
    void jmp_r11() { b8(0x41); b8(0xFF); b8(0xE3); }
    void push_rax() { b8(0x50); }
    void sub_rsp_imm8(uint8_t v) { b8(0x48); b8(0x83); b8(0xEC); b8(v); }
    void add_rsp_imm32(uint32_t v) { b8(0x48); b8(0x81); b8(0xC4); b32(v); }
    void mfence() { b8(0x0F); b8(0xAE); b8(0xF0); }
    void ud2() { b8(0x0F); b8(0x0B); }
    void leave_ret() { b8(0xC9); b8(0xC3); }
    void and_eax1() { b8(0x25); b32(1); }
    void movzx_eax_al() { b8(0x0F); b8(0xB6); b8(0xC0); }
    void movzx_eax_ax() { b8(0x0F); b8(0xB7); b8(0xC0); }
    void mov_eax_eax() { b8(0x89); b8(0xC0); }
    void shift_rax_imm8(int op, int bytes, uint8_t imm)
    {
        if (op < 4 || op > 7) { fail("shift imm op"); return; }
        if (bytes == 8) b8(0x48);
        else if (bytes == 4) {
        } else if (bytes == 2) b8(0x66);
        else { fail("shift imm width"); return; }
        b8(0xC1);
        b8(static_cast<uint8_t>(0xC0 | (op << 3)));
        b8(imm);
    }
    void bsr_rcx_rax(int bytes)
    {
        if (bytes == 8) b8(0x48);
        b8(0x0F); b8(0xBD); b8(0xC8);
    }
    void shrd_rax_rdx_cl(int bytes)
    {
        if (bytes == 8) b8(0x48);
        b8(0x0F); b8(0xAD); b8(0xD0);
    }
    void bswap_rax(int bytes)
    {
        if (bytes == 8) b8(0x48);
        b8(0x0F); b8(0xC8);
    }
    void load_ptr(int bytes, bool sext)
    {
        if (sext) {
            if (bytes == 8) { b8(0x48); b8(0x8B); b8(0x00); }
            else if (bytes == 4) { b8(0x48); b8(0x63); b8(0x00); }
            else if (bytes == 2) { b8(0x48); b8(0x0F); b8(0xBF); b8(0x00); }
            else { b8(0x48); b8(0x0F); b8(0xBE); b8(0x00); }
        } else {
            if (bytes == 8) { b8(0x48); b8(0x8B); b8(0x00); }
            else if (bytes == 4) { b8(0x8B); b8(0x00); }
            else if (bytes == 2) { b8(0x0F); b8(0xB7); b8(0x00); }
            else { b8(0x0F); b8(0xB6); b8(0x00); }
        }
    }
    void store_ptr_rcx(int bytes)
    {
        if (bytes == 8) { b8(0x48); b8(0x89); b8(0x08); }
        else if (bytes == 4) { b8(0x89); b8(0x08); }
        else if (bytes == 2) { b8(0x66); b8(0x89); b8(0x08); }
        else { b8(0x88); b8(0x08); }
    }
    void sign_ext_rax_bits(int bits)
    {
        if (bits == 8) { b8(0x48); b8(0x0F); b8(0xBE); b8(0xC0); }
        else if (bits == 16) { b8(0x48); b8(0x0F); b8(0xBF); b8(0xC0); }
        else if (bits == 32) { b8(0x48); b8(0x63); b8(0xC0); }
    }
    void canonicalize(Type *t)
    {
        if (t->isIntegerTy(1)) and_eax1();
        else if (t->isIntegerTy(8)) movzx_eax_al();
        else if (t->isIntegerTy(16)) movzx_eax_ax();
        else if (t->isIntegerTy(32)) mov_eax_eax();
    }

    /* ---- layout ---- */
    std::unordered_map<const Value *, int> slotIdx;
    std::unordered_map<const GlobalValue *, uint64_t> globalAddrs;
    std::unordered_map<const AllocaInst *, int32_t> allocaDisp;
    int nextSlot = 0;
    int maxPhi = 0;
    int maxArgs = 6;
    int64_t frame = 0;
    std::vector<BasicBlock *> blocks;
    std::unordered_map<const BasicBlock *, int> bbId;
    std::vector<size_t> bbStart;
    struct Fix { size_t pos; int bb; };
    std::vector<Fix> fixups;

    int32_t slotDispFor(int idx) const { return -static_cast<int32_t>(8 * (idx + 1)); }
    int32_t slotDisp(const Value *v)
    {
        auto it = slotIdx.find(v);
        if (it == slotIdx.end()) { fail("no slot"); return 0; }
        return slotDispFor(it->second);
    }
    int32_t scratchDisp(int k) const { return -static_cast<int32_t>(8 * (nextSlot + k + 1)); }
    int32_t tmpDisp(int k) const { return -static_cast<int32_t>(8 * (nextSlot + maxPhi + 1 + k)); }
    int32_t argDisp(int k) const { return tmpDisp(2 + k); }
    void storeTmp(int k) { store_slot_reg(tmpDisp(k), RAX); }
    void storeTmpReg(int k, int reg) { store_slot_reg(tmpDisp(k), reg); }
    void loadTmp(int k, int reg) { load_slot_reg(reg, tmpDisp(k)); }

    bool prep()
    {
        if (F->isDeclaration()) return false;
        if (!allocGlobals()) return false;
        if (F->arg_size() > 6) { fail("too many args"); return false; }
        for (Argument &A : F->args()) {
            if (tyBits(A.getType()) == 0) { fail("arg type"); return false; }
            slotIdx[&A] = nextSlot++;
        }
        for (BasicBlock &BB : *F) {
            bbId[&BB] = static_cast<int>(blocks.size());
            blocks.push_back(&BB);
            bbStart.push_back(0);
            int nphi = 0;
            for (Instruction &I : BB) {
                if (isa<PHINode>(&I)) nphi++;
                if (I.getType()->isVoidTy()) continue;
                if (tyBits(I.getType()) == 0) { fail("value type: " + describe(&I)); return false; }
                slotIdx[&I] = nextSlot++;
            }
            if (nphi > maxPhi) maxPhi = nphi;
            for (Instruction &I : BB) {
                if (auto *cb = dyn_cast<CallBase>(&I)) {
                    if (static_cast<int>(cb->arg_size()) > maxArgs)
                        maxArgs = static_cast<int>(cb->arg_size());
                }
            }
        }
        /* 2 temp slots + maxArgs arg spill slots live after the phi-edge scratch area. */
        const int64_t baseAlloc =
            (static_cast<int64_t>(8) * (nextSlot + maxPhi + 2 + maxArgs) + 15) & ~static_cast<int64_t>(15);
        int64_t cur = 0;
        for (BasicBlock &BB : *F) {
            for (Instruction &I : BB) {
                auto *AI = dyn_cast<AllocaInst>(&I);
                if (AI == nullptr) continue;
                Type *at = AI->getAllocatedType();
                if (!at->isSized() || DL.getTypeAllocSize(at).isScalable()) {
                    fail("alloca type: " + describe(&I));
                    return false;
                }
                uint64_t n = 1;
                if (auto *ci = dyn_cast<ConstantInt>(AI->getArraySize()))
                    n = ci->getZExtValue();
                else { fail("dynamic alloca"); return false; }
                int64_t size = static_cast<int64_t>(DL.getTypeAllocSize(at).getFixedValue()) * static_cast<int64_t>(n);
                if (size <= 0) size = 1;
                unsigned al = AI->getAlign().value();
                if (al > 16) al = 16;
                if (al < 1) al = 1;
                cur = (cur + static_cast<int64_t>(al) - 1) & ~static_cast<int64_t>(al - 1);
                const int64_t sizeA = (size + static_cast<int64_t>(al) - 1) & ~static_cast<int64_t>(al - 1);
                allocaDisp[AI] = -static_cast<int32_t>(baseAlloc + cur + sizeA);
                cur += sizeA;
            }
        }
        frame = (baseAlloc + cur + 15) & ~static_cast<int64_t>(15);
        if (frame <= 0) frame = 16;
        if (frame > 0x7fff0000LL) { fail("frame too large"); return false; }
        return true;
    }

    /* ---- value helpers ---- */
    bool constToInt(const Value *v, uint64_t *out)
    {
        if (auto *ci = dyn_cast<ConstantInt>(v)) {
            uint64_t x = ci->getBitWidth() >= 64 ? ci->getZExtValue() : ci->getZExtValue();
            if (ci->getBitWidth() == 1) x &= 1;
            *out = x;
            return true;
        }
        if (isa<ConstantPointerNull>(v)) { *out = 0; return true; }
        if (auto *gv = dyn_cast<GlobalValue>(v)) {
            auto it = globalAddrs.find(gv);
            if (it != globalAddrs.end()) { *out = it->second; return true; }
            return resolve(gv->getName().str(), out);
        }
        if (auto *ce = dyn_cast<ConstantExpr>(v)) {
            switch (ce->getOpcode()) {
                case Instruction::IntToPtr:
                case Instruction::PtrToInt:
                case Instruction::BitCast:
                    return constToInt(ce->getOperand(0), out);
                case Instruction::GetElementPtr: {
                    if ((dis & D_GEP) != 0)
                        return false;
                    uint64_t base = 0;
                    if (!constToInt(ce->getOperand(0), &base)) return false;
                    APInt off(64, 0, true);
                    if (!cast<GEPOperator>(ce)->accumulateConstantOffset(DL, off)) return false;
                    *out = base + static_cast<uint64_t>(off.getSExtValue());
                    return true;
                }
                case Instruction::Add: {
                    uint64_t a = 0, b = 0;
                    if (!constToInt(ce->getOperand(0), &a) || !constToInt(ce->getOperand(1), &b)) return false;
                    *out = a + b;
                    return true;
                }
                case Instruction::Sub: {
                    uint64_t a = 0, b = 0;
                    if (!constToInt(ce->getOperand(0), &a) || !constToInt(ce->getOperand(1), &b)) return false;
                    *out = a - b;
                    return true;
                }
                default: return false;
            }
        }
        return false;
    }

    bool writeInit(Constant *C, uint8_t *dst, uint64_t size)
    {
        if (size == 0) return true;
        if (auto *ci = dyn_cast<ConstantInt>(C)) {
            const uint64_t x = ci->getZExtValue();
            std::memcpy(dst, &x, static_cast<size_t>(size < 8 ? size : 8));
            return true;
        }
        if (isa<ConstantPointerNull>(C) || isa<ConstantAggregateZero>(C) || isa<UndefValue>(C))
            return true;
        if (auto *gv = dyn_cast<GlobalValue>(C)) {
            uint64_t a = 0;
            if (!constToInt(gv, &a)) return false;
            std::memcpy(dst, &a, 8);
            return true;
        }
        if (auto *cs = dyn_cast<ConstantStruct>(C)) {
            const StructLayout *sl = DL.getStructLayout(cs->getType());
            for (unsigned i = 0; i < cs->getNumOperands(); i++) {
                const uint64_t sz = DL.getTypeAllocSize(cs->getOperand(i)->getType()).getFixedValue();
                if (!writeInit(cs->getOperand(i), dst + sl->getElementOffset(i), sz)) return false;
            }
            return true;
        }
        if (auto *ca = dyn_cast<ConstantArray>(C)) {
            const uint64_t esz = DL.getTypeAllocSize(ca->getType()->getElementType()).getFixedValue();
            for (unsigned i = 0; i < ca->getNumOperands(); i++)
                if (!writeInit(ca->getOperand(i), dst + esz * i, esz)) return false;
            return true;
        }
        if (auto *cv = dyn_cast<ConstantVector>(C)) {
            const uint64_t esz = DL.getTypeAllocSize(cv->getType()->getElementType()).getFixedValue();
            for (unsigned i = 0; i < cv->getNumOperands(); i++)
                if (!writeInit(cv->getOperand(i), dst + esz * i, esz)) return false;
            return true;
        }
        if (auto *cda = dyn_cast<ConstantDataArray>(C)) {
            const StringRef r = cda->getRawDataValues();
            const uint64_t n = size < r.size() ? size : r.size();
            std::memcpy(dst, r.data(), static_cast<size_t>(n));
            return true;
        }
        if (auto *ce = dyn_cast<ConstantExpr>(C)) {
            uint64_t a = 0;
            if (!constToInt(ce, &a)) return false;
            std::memcpy(dst, &a, static_cast<size_t>(size < 8 ? size : 8));
            return true;
        }
        return false;
    }

    bool allocGlobals()
    {
        std::vector<GlobalVariable *> defs;
        for (GlobalVariable &gv : M.globals())
            if (!gv.isDeclaration()) defs.push_back(&gv);
        for (GlobalVariable *gv : defs) {
            Type *vt = gv->getValueType();
            if (!vt->isSized() || DL.getTypeAllocSize(vt).isScalable()) {
                fail("global type: " + gv->getName().str());
                return false;
            }
            uint64_t size = DL.getTypeAllocSize(vt).getFixedValue();
            if (size == 0) size = 1;
            if (size > (1u << 20)) { fail("global too large: " + gv->getName().str()); return false; }
            uint64_t al = gv->getAlign().valueOrOne().value();
            if (al < 1) al = 1;
            if (al > 64) al = 64;
            size = (size + al - 1) & ~(al - 1);
            uint8_t *p = static_cast<uint8_t *>(alloc_exec(static_cast<size_t>(size), static_cast<size_t>(al)));
            if (p == nullptr) { fail("global alloc failed"); return false; }
            std::memset(p, 0, static_cast<size_t>(size));
            globalAddrs[gv] = reinterpret_cast<uint64_t>(p);
        }
        for (GlobalVariable *gv : defs) {
            Constant *init = gv->getInitializer();
            if (init == nullptr) continue;
            uint64_t size = DL.getTypeAllocSize(gv->getValueType()).getFixedValue();
            if (size == 0) size = 1;
            uint8_t *p = reinterpret_cast<uint8_t *>(globalAddrs[gv]);
            if (!writeInit(init, p, size)) {
                fail("global initializer: " + gv->getName().str());
                return false;
            }
        }
        return true;
    }

    bool emitValue(const Value *v)
    {
        if (failed) return false;
        if (auto *ci = dyn_cast<ConstantInt>(v)) {
            uint64_t x = ci->getZExtValue();
            if (ci->getBitWidth() == 1) x &= 1;
            mov_imm(RAX, x);
            return true;
        }
        if (isa<ConstantPointerNull>(v)) { mov_imm(RAX, 0); return true; }
        if (isa<ConstantExpr>(v) || isa<GlobalValue>(v)) {
            uint64_t x = 0;
            if (!constToInt(v, &x)) { fail("unresolved constant: " + describe(v)); return false; }
            mov_imm(RAX, x);
            return true;
        }
        if (isa<Argument>(v) || isa<Instruction>(v)) {
            auto it = slotIdx.find(v);
            if (it == slotIdx.end()) { fail("unsupported value"); return false; }
            load_slot_reg(RAX, slotDispFor(it->second));
            return true;
        }
        fail("unsupported value kind: " + describe(v));
        return false;
    }

    bool emitSigned(const Value *v, int bits)
    {
        if (bits <= 1) return emitValue(v);
        if (auto *ci = dyn_cast<ConstantInt>(v)) {
            mov_imm(RAX, static_cast<uint64_t>(ci->getSExtValue()));
            return true;
        }
        if (!emitValue(v)) return false;
        sign_ext_rax_bits(bits);
        return true;
    }

    void storeSlot(const Value *v)
    {
        auto it = slotIdx.find(v);
        if (it == slotIdx.end()) { fail("no dest slot"); return; }
        store_slot_reg(slotDispFor(it->second), RAX);
    }
    void loadScratch(int k) { load_slot_reg(RAX, scratchDisp(k)); }
    void storeScratch(int k) { store_slot_reg(scratchDisp(k), RAX); }

    void emitEdgeCopies(BasicBlock *from, BasicBlock *to)
    {
        if (failed) return;
        if (to->phis().empty()) return;
        int k = 0;
        for (PHINode &phi : to->phis()) {
            Value *val = nullptr;
            int count = 0;
            for (unsigned i = 0; i < phi.getNumIncomingValues(); ++i) {
                if (phi.getIncomingBlock(i) == from) {
                    count++;
                    val = phi.getIncomingValue(i);
                }
            }
            if (count != 1 || val == nullptr) { fail("phi edge ambiguity"); return; }
            if (!emitValue(val)) return;
            storeScratch(k);
            k++;
        }
        k = 0;
        for (PHINode &phi : to->phis()) {
            loadScratch(k);
            storeSlot(&phi);
            k++;
        }
    }

    void addScaledIndex(const Value *idx, int ibits, uint64_t scale)
    {
        if (failed) return;
        if (auto *ci = dyn_cast<ConstantInt>(idx)) {
            const int64_t v = ci->getSExtValue() * static_cast<int64_t>(scale);
            if (v != 0) {
                mov_imm(RAX, static_cast<uint64_t>(v));
                b8(0x48); b8(0x01); b8(0xC1); /* add rcx, rax */
            }
            return;
        }
        if (!emitSigned(idx, ibits)) return;
        if (scale != 1) {
            b8(0x48); b8(0x69); b8(0xC0); b32(static_cast<uint32_t>(scale)); /* imul rax, rax, imm32 */
        }
        b8(0x48); b8(0x01); b8(0xC1); /* add rcx, rax */
    }

    void emitGEP(GetElementPtrInst &G)
    {
        APInt off(64, 0, true);
        if (G.accumulateConstantOffset(DL, off)) {
            const int64_t o = off.getSExtValue();
            if (!emitValue(G.getPointerOperand())) return;
            if (o != 0) {
                mov_imm(RCX, static_cast<uint64_t>(o));
                alu_rcx(0x01, 0x00, 8);
            }
            storeSlot(&G);
            return;
        }
        if (!emitValue(G.getPointerOperand())) return;
        mov_rr64(RDX, RAX);
        b8(0x31); b8(0xC9); /* xor ecx, ecx */
        Type *cur = G.getSourceElementType();
        for (unsigned j = 0; j < G.getNumIndices(); ++j) {
            Value *idx = G.getOperand(1 + j);
            const int ibits = tyBits(idx->getType());
            if (ibits == 0) { fail("gep index type"); return; }
            if (j == 0) {
                addScaledIndex(idx, ibits, DL.getTypeAllocSize(cur).getFixedValue());
            } else if (auto *st = dyn_cast<StructType>(cur)) {
                auto *ci = dyn_cast<ConstantInt>(idx);
                if (ci == nullptr) { fail("gep dynamic struct index"); return; }
                const unsigned field = static_cast<unsigned>(ci->getZExtValue());
                const uint64_t foff = DL.getStructLayout(st)->getElementOffset(field);
                if (foff != 0) {
                    mov_imm(RAX, foff);
                    b8(0x48); b8(0x01); b8(0xC1);
                }
                cur = st->getElementType(field);
            } else if (auto *at = dyn_cast<ArrayType>(cur)) {
                addScaledIndex(idx, ibits, DL.getTypeAllocSize(at->getElementType()).getFixedValue());
                cur = at->getElementType();
            } else if (auto *vt = dyn_cast<VectorType>(cur)) {
                Type *et = vt->getElementType();
                addScaledIndex(idx, ibits, DL.getTypeAllocSize(et).getFixedValue());
                cur = et;
            } else {
                fail("gep element type");
                return;
            }
            if (failed) return;
        }
        b8(0x48); b8(0x01); b8(0xCA); /* add rdx, rcx */
        mov_rr64(RAX, RDX);
        storeSlot(&G);
    }

    void loadCallArgs(CallInst &C)
    {
        static const int argReg[6] = {RDI, RSI, RDX, RCX, R8, R9};
        unsigned i = 0;
        for (Value *a : C.args()) {
            if (!emitValue(a)) return;
            store_slot_reg(argDisp(static_cast<int>(i)), RAX);
            i++;
        }
        const unsigned nreg = i < 6 ? i : 6;
        for (unsigned k = 0; k < nreg; k++) {
            load_slot_reg(argReg[k], argDisp(static_cast<int>(k)));
        }
    }

    void emitIntrinsic(CallInst &C, Function *callee)
    {
        const std::string name = callee->getName().str();
        Type *ret = C.getType();
        if (name == "llvm.bswap.i64" || name == "llvm.bswap.i32") {
            const bool w64 = name == "llvm.bswap.i64";
            if (C.arg_size() != 1) { fail("intrinsic args: " + name); return; }
            if (!emitValue(C.getArgOperand(0))) return;
            bswap_rax(w64 ? 8 : 4);
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        if (name == "llvm.ctlz.i64" || name == "llvm.ctlz.i32") {
            const bool w64 = name == "llvm.ctlz.i64";
            if (C.arg_size() != 2) { fail("intrinsic args: " + name); return; }
            if (!emitValue(C.getArgOperand(0))) return;
            test_rax();
            const size_t jz = jcc(4);
            bsr_rcx_rax(w64 ? 8 : 4);
            storeTmpReg(0, RCX);
            mov_imm(RAX, w64 ? 63 : 31);
            loadTmp(0, RCX);
            alu_rcx(0x29, 0x28, 8); /* sub rax, rcx */
            const size_t jend = jmp_rel();
            patch32(jz, code.size());
            mov_imm(RAX, w64 ? 64 : 32);
            patch32(jend, code.size());
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        if (name == "llvm.bitreverse.i64" || name == "llvm.bitreverse.i32") {
            const bool w64 = name == "llvm.bitreverse.i64";
            const int bytes = w64 ? 8 : 4;
            if (C.arg_size() != 1) { fail("intrinsic args: " + name); return; }
            if (!emitValue(C.getArgOperand(0))) return;
            static const uint64_t m64[3] = {0x5555555555555555ULL, 0x3333333333333333ULL,
                                            0x0F0F0F0F0F0F0F0FULL};
            static const uint64_t m32[3] = {0x55555555ULL, 0x33333333ULL, 0x0F0F0F0FULL};
            for (int k = 0; k < 3; k++) {
                const uint64_t mask = w64 ? m64[k] : m32[k];
                const uint8_t sh = static_cast<uint8_t>(1u << k);
                storeTmp(0);
                shift_rax_imm8(5, bytes, sh); /* x >>= sh */
                mov_imm(RCX, mask);
                alu_rcx(0x21, 0x20, bytes); /* and x, mask */
                storeTmp(1);
                loadTmp(0, RAX);
                mov_imm(RCX, mask);
                alu_rcx(0x21, 0x20, bytes);
                shift_rax_imm8(4, bytes, sh); /* (x & mask) << sh */
                loadTmp(1, RCX);
                alu_rcx(0x09, 0x08, bytes); /* or */
            }
            bswap_rax(bytes);
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        if (name == "llvm.fshr.i64" || name == "llvm.fshr.i32") {
            const bool w64 = name == "llvm.fshr.i64";
            if (C.arg_size() != 3) { fail("intrinsic args: " + name); return; }
            if (!emitValue(C.getArgOperand(0))) return;
            storeTmp(0);
            if (!emitValue(C.getArgOperand(1))) return;
            storeTmp(1);
            if (!emitValue(C.getArgOperand(2))) return;
            storeTmp(2);
            loadTmp(2, RCX);
            loadTmp(0, RDX);
            loadTmp(1, RAX);
            shrd_rax_rdx_cl(w64 ? 8 : 4);
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        fail("intrinsic call: " + name);
    }

    void emitCall(CallInst &C)
    {
        Function *callee = C.getCalledFunction();
        FunctionType *ft = C.getFunctionType();
        if (ft->isVarArg()) { fail("vararg call"); return; }
        if (callee != nullptr) {
            if (callee->isIntrinsic()) { emitIntrinsic(C, callee); return; }
            if (!callee->isDeclaration()) { fail("call to defined function"); return; }
        }
        Type *ret = C.getType();
        if (!ret->isVoidTy() && tyBits(ret) == 0) { fail("call return type"); return; }
        if (C.arg_size() > 24) {
            fail("call arg count=" + std::to_string(C.arg_size()) +
                 " fn=" + (callee != nullptr ? callee->getName().str() : std::string("indirect")));
            return;
        }
        for (Value *a : C.args()) {
            if (tyBits(a->getType()) == 0) { fail("call arg type"); return; }
        }
        const bool tail = C.isTailCall() && ft == F->getFunctionType();
        if (C.isMustTailCall() && !tail) { fail("musttail signature"); return; }
        if (tail) {
            if (C.arg_size() > 6) { fail("tail call args"); return; }
            if (callee != nullptr) {
                uint64_t addr = 0;
                if (!resolve(callee->getName().str(), &addr)) { fail("unresolved callee"); return; }
                mov_imm(RAX, addr);
            } else {
                if (!emitValue(C.getCalledOperand())) return;
            }
            storeTmp(1);
            loadCallArgs(C);
            if (failed) return;
            loadTmp(1, R11);
            b8(0x48); b8(0x89); b8(0xEC); /* mov rsp, rbp */
            b8(0x5D); /* pop rbp */
            jmp_r11();
            return;
        }
        if (callee != nullptr) {
            uint64_t addr = 0;
            if (!resolve(callee->getName().str(), &addr)) { fail("unresolved callee"); return; }
            mov_imm(RAX, addr);
        } else {
            if (!emitValue(C.getCalledOperand())) return;
        }
        storeTmp(1);
        loadCallArgs(C);
        if (failed) return;
        const unsigned argc = C.arg_size();
        const unsigned nstack = argc > 6 ? argc - 6 : 0;
        if (nstack != 0) {
            if ((nstack & 1u) != 0) sub_rsp_imm8(8);
            for (int i = static_cast<int>(argc) - 1; i >= 6; i--) {
                load_slot_reg(RAX, argDisp(i));
                push_rax();
            }
        }
        loadTmp(1, R11);
        call_r11();
        if (nstack != 0) add_rsp_imm32(8u * (nstack + (nstack & 1u)));
        if (!ret->isVoidTy()) {
            if (ret->isIntegerTy(1)) and_eax1();
            else if (ret->isIntegerTy(8)) movzx_eax_al();
            else if (ret->isIntegerTy(16)) movzx_eax_ax();
            else if (ret->isIntegerTy(32)) mov_eax_eax();
            storeSlot(&C);
        }
    }

    void emitLoad(LoadInst &L)
    {
        Type *T = L.getType();
        const int bytes = tyBytes(T);
        if (!emitValue(L.getPointerOperand())) return;
        load_ptr(bytes, false);
        canonicalize(T);
        if (L.isAtomic() && L.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
        storeSlot(&L);
    }

    void emitStore(StoreInst &S)
    {
        Type *T = S.getValueOperand()->getType();
        const int vbits = tyBits(T);
        if (vbits == 0) { fail("store value type"); return; }
        const int bytes = tyBytes(T);
        if (!emitValue(S.getValueOperand())) return;
        storeTmp(0);
        if (!emitValue(S.getPointerOperand())) return;
        loadTmp(0, RCX);
        if (S.isAtomic() && S.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
        store_ptr_rcx(bytes);
        if (S.isAtomic() && S.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
    }

    void emitBinary(BinaryOperator &I)
    {
        Type *T = I.getType();
        const int bits = tyBits(T);
        if (bits == 0) { fail("binary type"); return; }
        const int bytes = bits == 1 ? 1 : bits / 8;
        const unsigned op = I.getOpcode();
        Value *L = I.getOperand(0), *R = I.getOperand(1);
        if ((op == Instruction::SDiv || op == Instruction::UDiv || op == Instruction::SRem ||
             op == Instruction::URem || op == Instruction::Shl || op == Instruction::LShr ||
             op == Instruction::AShr) && bits == 1) {
            fail("i1 div/shift");
            return;
        }
        switch (op) {
            case Instruction::Add: case Instruction::Sub: case Instruction::And:
            case Instruction::Or: case Instruction::Xor: {
                if (!emitValue(R)) return;
                storeTmp(0);
                if (!emitValue(L)) return;
                loadTmp(0, RCX);
                uint8_t op32 = 0, op8 = 0;
                if (op == Instruction::Add) { op32 = 0x01; op8 = 0x00; }
                else if (op == Instruction::Sub) { op32 = 0x29; op8 = 0x28; }
                else if (op == Instruction::And) { op32 = 0x21; op8 = 0x20; }
                else if (op == Instruction::Or) { op32 = 0x09; op8 = 0x08; }
                else { op32 = 0x31; op8 = 0x30; }
                alu_rcx(op32, op8, bytes);
                break;
            }
            case Instruction::Mul: {
                if (!emitValue(R)) return;
                storeTmp(0);
                if (!emitValue(L)) return;
                loadTmp(0, RCX);
                imul_rcx(bytes);
                break;
            }
            case Instruction::Shl: case Instruction::LShr: case Instruction::AShr: {
                if (!emitValue(R)) return;
                storeTmp(0);
                if (!emitValue(L)) return;
                loadTmp(0, RCX);
                const int sop = op == Instruction::Shl ? 4 : (op == Instruction::LShr ? 5 : 7);
                shift_rcx(sop, bytes);
                break;
            }
            case Instruction::UDiv: case Instruction::URem: {
                if (!emitValue(R)) return;
                storeTmp(0);
                if (!emitValue(L)) return;
                loadTmp(0, RCX);
                b8(0x31); b8(0xD2); /* xor edx, edx */
                b8(0x48); b8(0xF7); b8(0xF1); /* div rcx */
                if (op == Instruction::URem) { b8(0x48); b8(0x89); b8(0xD0); } /* mov rax, rdx */
                break;
            }
            case Instruction::SDiv: case Instruction::SRem: {
                if (!emitSigned(R, bits)) return;
                storeTmp(0);
                if (!emitSigned(L, bits)) return;
                loadTmp(0, RCX);
                b8(0x48); b8(0x99); /* cqo */
                b8(0x48); b8(0xF7); b8(0xF9); /* idiv rcx */
                if (op == Instruction::SRem) { b8(0x48); b8(0x89); b8(0xD0); }
                break;
            }
            default:
            fail("binary opcode " + std::to_string(I.getOpcode()) + ": " + describe(&I));
            return;
        }
        canonicalize(T);
        storeSlot(&I);
    }

    void emitICmp(ICmpInst &I)
    {
        Type *T = I.getOperand(0)->getType();
        const int bits = tyBits(T);
        if (bits == 0) { fail("icmp type"); return; }
        const ICmpInst::Predicate p = I.getPredicate();
        const bool sign = ICmpInst::isSigned(p);
        if (sign) {
            if (!emitSigned(I.getOperand(1), bits)) return;
            storeTmp(0);
            if (!emitSigned(I.getOperand(0), bits)) return;
        } else {
            if (!emitValue(I.getOperand(1))) return;
            storeTmp(0);
            if (!emitValue(I.getOperand(0))) return;
        }
        loadTmp(0, RCX);
        b8(0x48); b8(0x39); b8(0xC8); /* cmp rax, rcx */
        int cc = 4;
        switch (p) {
            case ICmpInst::ICMP_EQ: cc = 4; break;
            case ICmpInst::ICMP_NE: cc = 5; break;
            case ICmpInst::ICMP_UGT: cc = 7; break;
            case ICmpInst::ICMP_UGE: cc = 3; break;
            case ICmpInst::ICMP_ULT: cc = 2; break;
            case ICmpInst::ICMP_ULE: cc = 6; break;
            case ICmpInst::ICMP_SGT: cc = 15; break;
            case ICmpInst::ICMP_SGE: cc = 13; break;
            case ICmpInst::ICMP_SLT: cc = 12; break;
            case ICmpInst::ICMP_SLE: cc = 14; break;
            default: fail("icmp predicate: " + describe(&I)); return;
        }
        setcc_al(cc);
        movzx_eax_al();
        storeSlot(&I);
    }

    void emitSelect(SelectInst &S)
    {
        if (!emitValue(S.getCondition())) return;
        test_rax();
        const size_t j_else = jcc(4); /* je */
        if (!emitValue(S.getTrueValue())) return;
        canonicalize(S.getType());
        storeSlot(&S);
        const size_t j_end = jmp_rel();
        patch32(j_else, code.size());
        if (!emitValue(S.getFalseValue())) return;
        canonicalize(S.getType());
        storeSlot(&S);
        patch32(j_end, code.size());
    }

    void fixupJmp(BasicBlock *T)
    {
        auto it = bbId.find(T);
        if (it == bbId.end()) { fail("unknown block"); return; }
        const size_t pos = jmp_rel();
        fixups.push_back(Fix{pos, it->second});
    }

    void emitBranch(BranchInst &B)
    {
        if (B.isUnconditional()) {
            BasicBlock *T = B.getSuccessor(0);
            emitEdgeCopies(B.getParent(), T);
            fixupJmp(T);
            return;
        }
        BasicBlock *T = B.getSuccessor(0);
        BasicBlock *Fb = B.getSuccessor(1);
        if (!emitValue(B.getCondition())) return;
        test_rax();
        const size_t j_else = jcc(4); /* je -> false edge */
        emitEdgeCopies(B.getParent(), T);
        fixupJmp(T);
        patch32(j_else, code.size());
        emitEdgeCopies(B.getParent(), Fb);
        fixupJmp(Fb);
    }

    void emitRet(ReturnInst &R)
    {
        if (Value *rv = R.getReturnValue()) {
            if (tyBits(rv->getType()) == 0) { fail("ret type"); return; }
            if (!emitValue(rv)) return;
            canonicalize(rv->getType());
        }
        leave_ret();
    }

    void emitInst(Instruction &I)
    {
        if (failed) return;
        if (dis != 0)
        {
            const unsigned op = I.getOpcode();
            if ((dis & D_GEP) != 0 && op == Instruction::GetElementPtr) { fail("disabled gep"); return; }
            if ((dis & D_ICMP) != 0 && op == Instruction::ICmp) { fail("disabled icmp"); return; }
            if ((dis & D_SELECT) != 0 && op == Instruction::Select) { fail("disabled select"); return; }
            if ((dis & D_SEXT) != 0 && op == Instruction::SExt) { fail("disabled sext"); return; }
            if ((dis & D_SHIFT) != 0 && (op == Instruction::Shl || op == Instruction::LShr || op == Instruction::AShr)) { fail("disabled shift"); return; }
            if ((dis & D_MULDIV) != 0 && (op == Instruction::Mul || op == Instruction::SDiv || op == Instruction::UDiv || op == Instruction::SRem || op == Instruction::URem)) { fail("disabled muldiv"); return; }
            if ((dis & D_ATOMIC) != 0 && ((op == Instruction::Load && cast<LoadInst>(&I)->isAtomic()) || (op == Instruction::Store && cast<StoreInst>(&I)->isAtomic()) || op == Instruction::Fence)) { fail("disabled atomic"); return; }
            if ((dis & D_TAIL) != 0 && op == Instruction::Call && cast<CallInst>(&I)->isTailCall()) { fail("disabled tail"); return; }
            if ((dis & D_CALL) != 0 && op == Instruction::Call) { fail("disabled call"); return; }
            if ((dis & D_SIGNED) != 0 && ((op == Instruction::ICmp && ICmpInst::isSigned(cast<ICmpInst>(&I)->getPredicate())) || op == Instruction::SExt)) { fail("disabled signed"); return; }
            if ((dis & D_LOAD8) != 0 && ((op == Instruction::Load && I.getType()->isIntegerTy(8)) || (op == Instruction::Store && I.getOperand(0)->getType()->isIntegerTy(8)))) { fail("disabled load8"); return; }
            if ((dis & D_STORE8) != 0 && op == Instruction::Store && I.getOperand(0)->getType()->isIntegerTy(8)) { fail("disabled store8"); return; }
            if ((dis & D_ICMP8) != 0 && op == Instruction::ICmp && I.getOperand(0)->getType()->isIntegerTy(8)) { fail("disabled icmp8"); return; }
            if ((dis & D_BIN8) != 0 && I.isBinaryOp() && I.getType()->isIntegerTy(8)) { fail("disabled bin8"); return; }
            if ((dis & D_CAST8) != 0 && (op == Instruction::ZExt || op == Instruction::SExt || op == Instruction::Trunc) && (I.getType()->isIntegerTy(8) || I.getOperand(0)->getType()->isIntegerTy(8))) { fail("disabled cast8"); return; }
            if ((dis & D_CALL8) != 0 && op == Instruction::Call)
            {
                bool m = I.getType()->isIntegerTy(8);
                for (Value *v : cast<CallInst>(&I)->args())
                    if (v->getType()->isIntegerTy(8)) m = true;
                if (m) { fail("disabled call8"); return; }
            }
            if ((dis & D_SEL8) != 0 && op == Instruction::Select && I.getType()->isIntegerTy(8)) { fail("disabled sel8"); return; }
            if ((dis & D_PHI8) != 0 && op == Instruction::PHI && I.getType()->isIntegerTy(8)) { fail("disabled phi8"); return; }
            if ((dis & D_ZEXT8) != 0 && op == Instruction::ZExt && I.getOperand(0)->getType()->isIntegerTy(8)) { fail("disabled zext8"); return; }
            if ((dis & D_SEXT8) != 0 && op == Instruction::SExt && I.getOperand(0)->getType()->isIntegerTy(8)) { fail("disabled sext8"); return; }
            if ((dis & D_TRUNC8) != 0 && op == Instruction::Trunc && I.getType()->isIntegerTy(8)) { fail("disabled trunc8"); return; }
            if ((dis & (D_I32 | D_I8)) != 0)
            {
                bool m32 = I.getType()->isIntegerTy(32), m8 = I.getType()->isIntegerTy(8);
                for (Value *v : I.operands())
                {
                    if (v->getType()->isIntegerTy(32)) m32 = true;
                    if (v->getType()->isIntegerTy(8)) m8 = true;
                }
                if ((dis & D_I32) != 0 && m32) { fail("disabled i32"); return; }
                if ((dis & D_I8) != 0 && m8) { fail("disabled i8"); return; }
            }
        }
        switch (I.getOpcode()) {
            case Instruction::PHI:
                return;
            case Instruction::Ret:
                emitRet(cast<ReturnInst>(I));
                return;
            case Instruction::Br:
                emitBranch(cast<BranchInst>(I));
                return;
            case Instruction::Unreachable:
                ud2();
                return;
            case Instruction::Add: case Instruction::Sub: case Instruction::And:
            case Instruction::Or: case Instruction::Xor: case Instruction::Mul:
            case Instruction::SDiv: case Instruction::UDiv: case Instruction::SRem:
            case Instruction::URem: case Instruction::Shl: case Instruction::LShr:
            case Instruction::AShr:
                emitBinary(cast<BinaryOperator>(I));
                return;
            case Instruction::ICmp:
                emitICmp(cast<ICmpInst>(I));
                return;
            case Instruction::ZExt:
            case Instruction::SExt:
            case Instruction::Trunc:
            case Instruction::IntToPtr:
            case Instruction::PtrToInt:
            case Instruction::BitCast:
            case Instruction::Freeze: {
                if (I.getNumOperands() != 1) { fail("cast operands"); return; }
                Type *srcT = I.getOperand(0)->getType();
                Type *dstT = I.getType();
                if (tyBits(srcT) == 0 || tyBits(dstT) == 0) { fail("cast type"); return; }
                if ((I.getOpcode() == Instruction::SExt) && tyBits(srcT) > 1)
                    emitSigned(I.getOperand(0), tyBits(srcT));
                else if (I.getOpcode() == Instruction::SExt && tyBits(srcT) == 1) {
                    /* sext i1 true is -1, not 1. */
                    if (!emitValue(I.getOperand(0)))
                        return;
                    b8(0x48); b8(0xF7); b8(0xD8); /* neg rax */
                } else if (!emitValue(I.getOperand(0)))
                    return;
                canonicalize(dstT);
                storeSlot(&I);
                return;
            }
            case Instruction::Select:
                emitSelect(cast<SelectInst>(I));
                return;
            case Instruction::Alloca: {
                auto it = allocaDisp.find(cast<AllocaInst>(&I));
                if (it == allocaDisp.end()) { fail("alloca missing"); return; }
                lea_rax_rbp(it->second);
                storeSlot(&I);
                return;
            }
            case Instruction::Load:
                emitLoad(cast<LoadInst>(I));
                return;
            case Instruction::Store:
                emitStore(cast<StoreInst>(I));
                return;
            case Instruction::Fence:
                mfence();
                return;
            case Instruction::GetElementPtr:
                emitGEP(cast<GetElementPtrInst>(I));
                return;
            case Instruction::Call:
                emitCall(cast<CallInst>(I));
                return;
            default:
                fail("unsupported opcode");
                return;
        }
    }

    bool emit()
    {
        if (!prep()) return false;
        if (failed) return false;
        /* prologue */
        b8(0x55); /* push rbp */
        b8(0x48); b8(0x89); b8(0xE5); /* mov rbp, rsp */
        b8(0x48); b8(0x81); b8(0xEC); b32(static_cast<uint32_t>(frame)); /* sub rsp, frame */
        static const int argReg[6] = {RDI, RSI, RDX, RCX, R8, R9};
        unsigned ai = 0;
        for (Argument &A : F->args()) {
            store_slot_reg(slotDisp(&A), argReg[ai]);
            ai++;
        }
        for (size_t bi = 0; bi < blocks.size(); bi++) {
            bbStart[bi] = code.size();
            for (Instruction &I : *blocks[bi]) {
                emitInst(I);
                if (failed) return false;
            }
        }
        leave_ret(); /* fallthrough guard */
        for (const Fix &fx : fixups)
            patch32(fx.pos, bbStart[fx.bb]);
        return !failed;
    }
};

struct Arena {
    uint8_t *cur = nullptr;
    size_t left = 0;
};
Arena g_arena;
std::mutex g_arena_mu;
std::mutex g_stats_mu;
MiniStats g_stats;
thread_local std::string g_reason_buf;

void *alloc_exec(size_t n, size_t align)
{
    std::lock_guard<std::mutex> lk(g_arena_mu);
    n = (n + 15) & ~static_cast<size_t>(15);
    if (align < 16) align = 16;
    const uintptr_t cur = reinterpret_cast<uintptr_t>(g_arena.cur);
    size_t pad = g_arena.cur != nullptr ? (align - (cur & (align - 1))) & (align - 1) : 0;
    if (g_arena.cur == nullptr || pad + n > g_arena.left) {
        const size_t page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
        size_t chunk = 1u << 20;
        if (pad + n > chunk) chunk = (pad + n + page - 1) & ~(page - 1);
        void *p = ::mmap(nullptr, chunk, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return nullptr;
        g_arena.cur = static_cast<uint8_t *>(p);
        g_arena.left = chunk;
        pad = 0;
    }
    g_arena.cur += pad;
    g_arena.left -= pad;
    void *r = g_arena.cur;
    g_arena.cur += n;
    g_arena.left -= n;
    return r;
}

} // namespace

bool mini_compile(Module &module, Function *entry,
                  const std::function<bool(const std::string &, uint64_t *)> &resolve,
                  void **code, std::string *error, const char **unsupported_reason)
{
    if (entry == nullptr || entry->isDeclaration()) {
        if (unsupported_reason) *unsupported_reason = "no entry";
        return false;
    }
    if (entry->getParent() != &module) {
        if (unsupported_reason) *unsupported_reason = "entry module mismatch";
        return false;
    }
    MiniCompiler mc(module, entry, module.getDataLayout(), resolve);
    const bool ok = mc.emit();
    if (!ok) {
        {
            std::lock_guard<std::mutex> lk(g_stats_mu);
            g_stats.failed++;
        }
        g_reason_buf = mc.reason.empty() ? std::string("emit failed") : mc.reason;
        if (unsupported_reason) *unsupported_reason = g_reason_buf.c_str();
        if (error) *error = std::string("minijit: ") + g_reason_buf;
        return false;
    }
    void *mem = alloc_exec(mc.code.size(), 16);
    if (mem == nullptr) {
        if (unsupported_reason) *unsupported_reason = "mmap failed";
        if (error) *error = "minijit: mmap failed";
        return false;
    }
    std::memcpy(mem, mc.code.data(), mc.code.size());
    *code = mem;
    {
        std::lock_guard<std::mutex> lk(g_stats_mu);
        g_stats.compiled++;
        g_stats.bytes += mc.code.size();
    }
    return true;
}

MiniStats mini_stats()
{
    std::lock_guard<std::mutex> lk(g_stats_mu);
    return g_stats;
}

} // namespace xlt
