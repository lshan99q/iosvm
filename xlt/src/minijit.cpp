// SPDX-License-Identifier: MIT
/* minijit.cpp — stack-slot x86-64 emitter for the integer subset of lift.cpp IR. */
#include "minijit.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/raw_ostream.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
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

enum Reg : int { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15, RBP = 5 };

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
    void b16(uint16_t v)
    {
        b8(static_cast<uint8_t>(v));
        b8(static_cast<uint8_t>(v >> 8));
    }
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
        const int64_t sv = static_cast<int64_t>(v);
        if (v <= 0xFFFFFFFFull) {
            /* mov r32, imm32 zero-extends to 64 bits (5 bytes) */
            if (reg >= 8) b8(0x41);
            b8(static_cast<uint8_t>(0xB8 | (reg & 7)));
            b32(static_cast<uint32_t>(v));
            return;
        }
        if (sv >= INT32_MIN && sv <= INT32_MAX) {
            /* mov r64, imm32 sign-extended (7 bytes) */
            b8(static_cast<uint8_t>(0x48 | ((reg >> 3) & 1)));
            b8(0xC7);
            b8(static_cast<uint8_t>(0xC0 | (reg & 7)));
            b32(static_cast<uint32_t>(static_cast<int32_t>(sv)));
            return;
        }
        b8(static_cast<uint8_t>(0x48 | ((reg >> 3) & 1)));
        b8(static_cast<uint8_t>(0xB8 | (reg & 7)));
        b64(v);
    }
    void mov_rr64(int dst, int src)
    {
        if (dst == src) return;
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
    /* Narrow stores/loads against the frame (alloca contents kept in cache registers). */
    void store_slot_bytes(int32_t disp, int reg, int bytes)
    {
        if (bytes == 8) { store_slot_reg(disp, reg); return; }
        const uint8_t modrm = static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 5);
        if (bytes == 4) { b8(rex(false, reg, RBP)); b8(0x89); b8(modrm); }
        else if (bytes == 2) { b8(0x66); b8(rex(false, reg, RBP)); b8(0x89); b8(modrm); }
        else { b8(rex(false, reg, RBP)); b8(0x88); b8(modrm); }
        b32(static_cast<uint32_t>(disp));
    }
    void load_slot_bytes(int reg, int32_t disp, int bytes)
    {
        if (bytes == 8) { load_slot_reg(reg, disp); return; }
        const uint8_t modrm = static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 5);
        if (bytes == 4) { b8(rex(false, reg, RBP)); b8(0x8B); b8(modrm); }
        else if (bytes == 2) { b8(rex(false, reg, RBP)); b8(0x0F); b8(0xB7); b8(modrm); }
        else { b8(rex(false, reg, RBP)); b8(0x0F); b8(0xB6); b8(modrm); }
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
    /* ALU r/m, imm with the Group-1 digit (add 0, or 1, and 4, sub 5, xor 6, cmp 7).
       Returns false when the constant needs the RCX register form. */
    bool alu_imm(int digit, int bytes, uint64_t v, int reg = RAX)
    {
        const uint8_t modrm = static_cast<uint8_t>(0xC0 | (digit << 3) | (reg & 7));
        const bool rex_b = reg >= 8;
        if (bytes == 8) {
            const int64_t sv = static_cast<int64_t>(v);
            if (sv >= -128 && sv <= 127) {
                b8(rex_b ? 0x49 : 0x48); b8(0x83); b8(modrm); b8(static_cast<uint8_t>(static_cast<int8_t>(sv)));
                return true;
            }
            if (sv >= INT32_MIN && sv <= INT32_MAX) {
                b8(rex_b ? 0x49 : 0x48); b8(0x81); b8(modrm); b32(static_cast<uint32_t>(static_cast<int32_t>(sv)));
                return true;
            }
            return false;
        }
        if (bytes == 4) {
            const int32_t sv = static_cast<int32_t>(static_cast<uint32_t>(v));
            if (sv >= -128 && sv <= 127) {
                if (rex_b) b8(0x41);
                b8(0x83); b8(modrm); b8(static_cast<uint8_t>(static_cast<int8_t>(sv)));
                return true;
            }
            if (rex_b) b8(0x41);
            b8(0x81); b8(modrm); b32(static_cast<uint32_t>(v));
            return true;
        }
        if (bytes == 2) {
            const int16_t sv = static_cast<int16_t>(static_cast<uint16_t>(v));
            if (sv >= -128 && sv <= 127) {
                b8(0x66); if (rex_b) b8(0x41); b8(0x83); b8(modrm); b8(static_cast<uint8_t>(static_cast<int8_t>(sv)));
                return true;
            }
            b8(0x66); if (rex_b) b8(0x41); b8(0x81); b8(modrm); b16(static_cast<uint16_t>(v));
            return true;
        }
        if (bytes == 1) {
            /* Always carry a REX prefix: without it rm 6/7 name DH/BH instead of SIL/DIL. */
            b8(rex_b ? 0x41 : 0x40);
            b8(0x80); b8(modrm); b8(static_cast<uint8_t>(v));
            return true;
        }
        return false;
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
    void test_reg(int reg)
    {
        b8(rex(true, reg, reg));
        b8(0x85);
        b8(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (reg & 7)));
    }
    /* cmov dst, src */
    void cmov_reg_reg(int cc, int dst, int src)
    {
        b8(rex(true, dst, src));
        b8(0x0F);
        b8(static_cast<uint8_t>(0x40 + (cc & 0xF)));
        b8(static_cast<uint8_t>(0xC0 | ((dst & 7) << 3) | (src & 7)));
    }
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
    void push_reg(int reg) { if (reg >= 8) b8(0x41); b8(static_cast<uint8_t>(0x50 | (reg & 7))); }
    void pop_reg(int reg) { if (reg >= 8) b8(0x41); b8(static_cast<uint8_t>(0x58 | (reg & 7))); }
    void lea_rsp_rbp(int32_t disp) { b8(0x48); b8(0x8D); b8(0xA5); b32(static_cast<uint32_t>(disp)); }
    /* Saved callee-saved registers sit below the slot frame: 8 bytes of padding
       (to keep rsp 16-byte aligned at calls) + rbx, r12, r13, r14, r15. */
    static constexpr int64_t kSaveBytes = 48;
    void restore_saved()
    {
        lea_rsp_rbp(-static_cast<int32_t>(frame + kSaveBytes));
        pop_reg(R15); pop_reg(R14); pop_reg(R13); pop_reg(R12); pop_reg(RBX);
        add_rsp_imm32(static_cast<uint32_t>(frame + 8));
        pop_reg(RBP);
    }
    void epilogue() { restore_saved(); b8(0xC3); }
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
    void shld_rax_rdx_cl(int bytes)
    {
        if (bytes == 8) b8(0x48);
        else if (bytes == 2) b8(0x66);
        b8(0x0F); b8(0xA5); b8(0xD0);
    }
    void bsf_rcx_rax(int bytes)
    {
        if (bytes == 8) b8(0x48);
        b8(0x0F); b8(0xBC); b8(0xC8);
    }
    void cmov_rax_rcx(int cc)
    {
        b8(0x48); b8(0x0F); b8(static_cast<uint8_t>(0x40 + cc)); b8(0xC1);
    }
    void cmov_rax_rdx(int cc)
    {
        b8(0x48); b8(0x0F); b8(static_cast<uint8_t>(0x40 + cc)); b8(0xC2);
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
    void sign_ext_reg_bits(int reg, int bits)
    {
        if (bits != 8 && bits != 16 && bits != 32) return;
        b8(rex(true, reg, reg));
        if (bits == 8) { b8(0x0F); b8(0xBE); }
        else if (bits == 16) { b8(0x0F); b8(0xBF); }
        else b8(0x63);
        b8(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (reg & 7)));
    }
    void canonicalize(Type *t)
    {
        if (t->isIntegerTy(1)) and_eax1();
        else if (t->isIntegerTy(8)) movzx_eax_al();
        else if (t->isIntegerTy(16)) movzx_eax_ax();
        else if (t->isIntegerTy(32)) mov_eax_eax();
    }
    void canonicalize_reg(int reg, int bits)
    {
        const uint8_t m = static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (reg & 7));
        if (bits == 1) {
            b8(static_cast<uint8_t>(0x48 | ((reg >> 3) & 1)));
            b8(0x83); b8(static_cast<uint8_t>(0xE0 | (reg & 7))); b8(1);
        } else if (bits == 8) {
            b8(rex(false, reg, reg)); b8(0x0F); b8(0xB6); b8(m);
        } else if (bits == 16) {
            b8(0x66); b8(rex(false, reg, reg)); b8(0x0F); b8(0xB7); b8(m);
        }
        /* 32-bit ALU/shift results are already zero-extended to 64 bits. */
    }
    /* dst op= src */
    void alu_rr(uint8_t op32, uint8_t op8, int dst, int src, int bytes)
    {
        const uint8_t rb = static_cast<uint8_t>((((src >> 3) & 1) << 2) | ((dst >> 3) & 1));
        const uint8_t modrm = static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7));
        if (bytes == 8) { b8(static_cast<uint8_t>(0x48 | rb)); b8(op32); b8(modrm); }
        else if (bytes == 4) { if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(op32); b8(modrm); }
        else if (bytes == 2) { b8(0x66); if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(op32); b8(modrm); }
        else { b8(static_cast<uint8_t>(0x40 | rb)); b8(op8); b8(modrm); }
    }
    /* dst op= [rbp + disp32] */
    void alu_rm(int digit, int dst, int32_t disp, int bytes)
    {
        uint8_t op32 = 0x03, op8 = 0x02;
        switch (digit) {
            case 0: op32 = 0x03; op8 = 0x02; break;
            case 1: op32 = 0x0B; op8 = 0x0A; break;
            case 4: op32 = 0x23; op8 = 0x22; break;
            case 5: op32 = 0x2B; op8 = 0x2A; break;
            default: op32 = 0x33; op8 = 0x32; break;
        }
        const uint8_t modrm = static_cast<uint8_t>(0x80 | ((dst & 7) << 3) | 5);
        const uint8_t rb = static_cast<uint8_t>(((dst >> 3) & 1) << 2);
        if (bytes == 8) { b8(static_cast<uint8_t>(0x48 | rb)); b8(op32); b8(modrm); b32(static_cast<uint32_t>(disp)); }
        else if (bytes == 4) { if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(op32); b8(modrm); b32(static_cast<uint32_t>(disp)); }
        else if (bytes == 2) { b8(0x66); if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(op32); b8(modrm); b32(static_cast<uint32_t>(disp)); }
        else { b8(static_cast<uint8_t>(0x40 | rb)); b8(op8); b8(modrm); b32(static_cast<uint32_t>(disp)); }
    }
    void shift_imm_reg(int sop, int bytes, int reg, uint8_t imm)
    {
        const uint8_t b = static_cast<uint8_t>((reg >> 3) & 1);
        const uint8_t modrm = static_cast<uint8_t>(0xC0 | ((sop & 7) << 3) | (reg & 7));
        if (bytes == 8) { b8(static_cast<uint8_t>(0x48 | b)); b8(0xC1); b8(modrm); b8(imm); }
        else if (bytes == 4) { if (b) b8(static_cast<uint8_t>(0x40 | b)); b8(0xC1); b8(modrm); b8(imm); }
        else if (bytes == 2) { b8(0x66); if (b) b8(static_cast<uint8_t>(0x40 | b)); b8(0xC1); b8(modrm); b8(imm); }
        else { b8(static_cast<uint8_t>(0x40 | b)); b8(0xC0); b8(modrm); b8(imm); }
    }
    void shift_cl_reg(int sop, int bytes, int reg)
    {
        const uint8_t b = static_cast<uint8_t>((reg >> 3) & 1);
        const uint8_t modrm = static_cast<uint8_t>(0xC0 | ((sop & 7) << 3) | (reg & 7));
        if (bytes == 8) { b8(static_cast<uint8_t>(0x48 | b)); b8(0xD3); b8(modrm); }
        else if (bytes == 4) { if (b) b8(static_cast<uint8_t>(0x40 | b)); b8(0xD3); b8(modrm); }
        else if (bytes == 2) { b8(0x66); if (b) b8(static_cast<uint8_t>(0x40 | b)); b8(0xD3); b8(modrm); }
        else { b8(static_cast<uint8_t>(0x40 | b)); b8(0xD2); b8(modrm); }
    }
    /* setcc r8; always carries a REX prefix so SIL/DIL/BPL/SPL are addressable. */
    void setcc_reg(int reg, int cc)
    {
        b8(static_cast<uint8_t>(0x40 | ((reg >> 3) & 1)));
        b8(0x0F); b8(static_cast<uint8_t>(0x90 + (cc & 0xF)));
        b8(static_cast<uint8_t>(0xC0 | (reg & 7)));
    }
    /* cmp a, b (64-bit) */
    void cmp_rr(int a, int b)
    {
        b8(rex(true, b, a)); b8(0x39);
        b8(static_cast<uint8_t>(0xC0 | ((b & 7) << 3) | (a & 7)));
    }
    void store_ptr_reg(int bytes, int base, int src)
    {
        const uint8_t rb = static_cast<uint8_t>((((src >> 3) & 1) << 2) | ((base >> 3) & 1));
        const bool need = bytes == 1 || bytes == 8 || rb != 0;
        if (bytes == 8) b8(static_cast<uint8_t>(0x48 | rb));
        else if (bytes == 4) { if (need) b8(static_cast<uint8_t>(0x40 | rb)); }
        else if (bytes == 2) { b8(0x66); if (need) b8(static_cast<uint8_t>(0x40 | rb)); }
        else b8(static_cast<uint8_t>(0x40 | rb));
        b8(bytes == 1 ? 0x88 : 0x89);
        const bool sib = (base & 7) == 4;
        const bool disp8 = (base & 7) == 5;
        const uint8_t mod = disp8 ? 1 : 0;
        if (sib) {
            b8(static_cast<uint8_t>((mod << 6) | ((src & 7) << 3) | 4));
            b8(0x24);
        } else {
            b8(static_cast<uint8_t>((mod << 6) | ((src & 7) << 3) | (base & 7)));
        }
        if (disp8) b8(0);
    }
    void modrm_mem(int regField, int base)
    {
        const bool sib = (base & 7) == 4;
        const bool disp8 = (base & 7) == 5;
        const uint8_t mod = disp8 ? 1 : 0;
        if (sib) {
            b8(static_cast<uint8_t>((mod << 6) | ((regField & 7) << 3) | 4));
            b8(0x24);
        } else {
            b8(static_cast<uint8_t>((mod << 6) | ((regField & 7) << 3) | (base & 7)));
        }
        if (disp8) b8(0);
    }
    void modrm_mem_disp(int regField, int base, int32_t disp)
    {
        if ((base & 7) == 4) {
            b8(static_cast<uint8_t>(0x80 | ((regField & 7) << 3) | 4));
            b8(0x24);
        } else {
            b8(static_cast<uint8_t>(0x80 | ((regField & 7) << 3) | (base & 7)));
        }
        b32(static_cast<uint32_t>(disp));
    }
    /* Load [base] into dst without going through RAX. */
    void load_ptr_reg(int dst, int base, int bytes, bool sext)
    {
        const uint8_t rb = static_cast<uint8_t>((((dst >> 3) & 1) << 2) | ((base >> 3) & 1));
        if (sext) {
            b8(static_cast<uint8_t>(0x48 | rb));
            if (bytes == 8) b8(0x8B);
            else if (bytes == 4) b8(0x63);
            else if (bytes == 2) { b8(0x0F); b8(0xBF); }
            else { b8(0x0F); b8(0xBE); }
        } else {
            if (bytes == 8) { b8(static_cast<uint8_t>(0x48 | rb)); b8(0x8B); }
            else if (bytes == 4) { if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(0x8B); }
            else if (bytes == 2) { if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(0x0F); b8(0xB7); }
            else { if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(0x0F); b8(0xB6); }
        }
        modrm_mem(dst, base);
    }
    void load_ptr_disp(int dst, int base, int32_t disp, int bytes, bool sext)
    {
        const uint8_t rb = static_cast<uint8_t>((((dst >> 3) & 1) << 2) | ((base >> 3) & 1));
        if (sext) {
            b8(static_cast<uint8_t>(0x48 | rb));
            if (bytes == 8) b8(0x8B);
            else if (bytes == 4) b8(0x63);
            else if (bytes == 2) { b8(0x0F); b8(0xBF); }
            else { b8(0x0F); b8(0xBE); }
        } else {
            if (bytes == 8) { b8(static_cast<uint8_t>(0x48 | rb)); b8(0x8B); }
            else if (bytes == 4) { if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(0x8B); }
            else if (bytes == 2) { if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(0x0F); b8(0xB7); }
            else { if (rb) b8(static_cast<uint8_t>(0x40 | rb)); b8(0x0F); b8(0xB6); }
        }
        modrm_mem_disp(dst, base, disp);
    }
    void store_ptr_disp(int bytes, int base, int32_t disp, int src)
    {
        const uint8_t rb = static_cast<uint8_t>((((src >> 3) & 1) << 2) | ((base >> 3) & 1));
        const bool need = bytes == 1 || bytes == 8 || rb != 0;
        if (bytes == 8) b8(static_cast<uint8_t>(0x48 | rb));
        else if (bytes == 4) { if (need) b8(static_cast<uint8_t>(0x40 | rb)); }
        else if (bytes == 2) { b8(0x66); if (need) b8(static_cast<uint8_t>(0x40 | rb)); }
        else b8(static_cast<uint8_t>(0x40 | rb));
        b8(bytes == 1 ? 0x88 : 0x89);
        modrm_mem_disp(src, base, disp);
    }
    void lea_reg_base_disp(int dst, int base, int32_t disp)
    {
        const uint8_t rb = static_cast<uint8_t>((((dst >> 3) & 1) << 2) | ((base >> 3) & 1));
        b8(static_cast<uint8_t>(0x48 | rb));
        b8(0x8D);
        if ((base & 7) == 4) {
            b8(static_cast<uint8_t>(0x80 | ((dst & 7) << 3) | 4));
            b8(0x24);
        } else {
            b8(static_cast<uint8_t>(0x80 | ((dst & 7) << 3) | (base & 7)));
        }
        b32(static_cast<uint32_t>(disp));
    }

    /* ---- layout ---- */
    DenseMap<const Value *, int> slotIdx;
    DenseMap<const GlobalValue *, uint64_t> globalAddrs;
    struct AllocaInfo { int32_t disp; int32_t bytes; bool cacheable; };
    DenseMap<const AllocaInst *, AllocaInfo> allocaInfo;
    const Argument *pinnedArg = nullptr;
    DenseMap<const Value *, int32_t> cpuGepOff;
    DenseMap<const LoadInst *, const AllocaInst *> fusedLoadAlloca;
    DenseMap<const LoadInst *, const AllocaInst *> foldedOperandLoad;
    /* Single-use constant-offset GEPs consumed as a load/store pointer are
       folded into the memory operand (base + disp) instead of materialising
       the address in a cache register. */
    DenseMap<const GetElementPtrInst *, std::pair<const Value *, int32_t>> foldedGep;
    DenseMap<const Instruction *, char> fusedSkip;
    DenseMap<const Value *, const Value *> aliasOf;
    DenseMap<const Value *, unsigned> resolvedUses;
    DenseMap<const Value *, char> crossBlockUse;
    /* Per-value sorted use positions (instruction sequence numbers in
       emission order) for next-use (Belady) register-cache eviction. */
    DenseMap<const Value *, uint32_t> useOff;
    DenseMap<const Value *, uint32_t> useCnt;
    std::vector<uint32_t> useSeqs;
    DenseMap<const Instruction *, uint32_t> seqOf;
    /* A folded alloca load defers the alloca's read to its consumer position. */
    DenseMap<const AllocaInst *, uint32_t> foldedLiveUntil;
    uint32_t curSeq = 0;
    bool haveUseInfo = false;

    const Value *resolveAlias(const Value *v) const
    {
        for (int i = 0; i < 16 && v != nullptr; i++) {
            auto it = aliasOf.find(v);
            if (it == aliasOf.end() || it->second == v) break;
            v = it->second;
        }
        return v;
    }

    const AllocaInst *foldedAlloca(const Value *v) const
    {
        auto *L = dyn_cast<LoadInst>(v);
        if (L == nullptr) return nullptr;
        auto it = foldedOperandLoad.find(L);
        return it == foldedOperandLoad.end() ? nullptr : it->second;
    }
    int nextSlot = 0;
    int maxPhi = 0;
    int maxArgs = 6;
    int64_t frame = 0;
    std::vector<BasicBlock *> blocks;
    DenseMap<const BasicBlock *, int> bbId;
    std::vector<size_t> bbStart;
    struct Fix { size_t pos; int bb; };
    std::vector<Fix> fixups;
    DenseMap<const Instruction *, char> fusedBranchCmp;
    DenseMap<const Instruction *, char> fusedSelectCmp;
    BasicBlock *nextBlock = nullptr;
    struct ColdEdge { BasicBlock *from; BasicBlock *to; size_t patch; };
    std::vector<ColdEdge> coldEdges;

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
        static const bool disable_fold = std::getenv("XLT_MINIJIT_NOFOLD") != nullptr;
        static const bool disable_fuse = std::getenv("XLT_MINIJIT_NOFUSE") != nullptr;
        static const bool disable_cpugep = std::getenv("XLT_MINIJIT_NOCPUGEP") != nullptr;
        static const bool disable_pin = std::getenv("XLT_MINIJIT_NOPIN") != nullptr;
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
                allocaInfo[AI] = AllocaInfo{-static_cast<int32_t>(baseAlloc + cur + sizeA), 0, false};
                cur += sizeA;
            }
        }
        frame = (baseAlloc + cur + 15) & ~static_cast<int64_t>(15);
        if (frame <= 0) frame = 16;
        if (frame > 0x7fff0000LL) { fail("frame too large"); return false; }
        /* Allocas whose uses are all direct non-atomic loads/stores of the full
         * allocated width can keep their contents in the register cache instead of
         * touching the frame on every access (lifted IR keeps guest registers in
         * allocas, so this removes most frame traffic). */
        for (BasicBlock &BB : *F) {
            for (Instruction &I : BB) {
                auto *AI = dyn_cast<AllocaInst>(&I);
                if (AI == nullptr) continue;
                AllocaInfo &info = allocaInfo[AI];
                const uint64_t nb = DL.getTypeAllocSize(AI->getAllocatedType()).getFixedValue();
                if (nb != 1 && nb != 2 && nb != 4 && nb != 8) continue;
                bool ok = true;
                for (User *U : AI->users()) {
                    if (auto *LI = dyn_cast<LoadInst>(U)) {
                        if (LI->getPointerOperand() != AI || LI->isAtomic() || LI->isVolatile() ||
                            tyBits(LI->getType()) != static_cast<int>(nb) * 8 ||
                            tyBytes(LI->getType()) != static_cast<int>(nb)) { ok = false; break; }
                    } else if (auto *SI = dyn_cast<StoreInst>(U)) {
                        if (SI->getPointerOperand() != AI || SI->isAtomic() || SI->isVolatile() ||
                            tyBits(SI->getValueOperand()->getType()) != static_cast<int>(nb) * 8 ||
                            tyBytes(SI->getValueOperand()->getType()) != static_cast<int>(nb)) { ok = false; break; }
                    } else { ok = false; break; }
                }
                info.bytes = static_cast<int32_t>(nb);
                info.cacheable = ok;
            }
        }
        /* Identity instructions (zero-extensions, truncations back to the
         * operand's width, same-width pointer casts, neutral ALU constants)
         * alias their operand so consumers use the original value directly. */
        for (BasicBlock &BB : *F) {
            for (Instruction &I : BB) {
                if (isa<PHINode>(&I)) continue;
                const Value *A = nullptr;
                if (auto *Z = dyn_cast<ZExtInst>(&I)) {
                    const Value *op = resolveAlias(Z->getOperand(0));
                    if (op->getType()->isIntegerTy() && Z->getType()->isIntegerTy() &&
                        tyBits(Z->getType()) >= tyBits(op->getType()))
                        A = op;
                } else if (auto *T = dyn_cast<TruncInst>(&I)) {
                    const Value *op = resolveAlias(T->getOperand(0));
                    if (op->getType()->isIntegerTy() && T->getType()->isIntegerTy() &&
                        tyBits(op->getType()) == tyBits(T->getType()))
                        A = op;
                } else if (isa<IntToPtrInst>(&I) || isa<PtrToIntInst>(&I) || isa<BitCastInst>(&I)) {
                    const Value *op = resolveAlias(I.getOperand(0));
                    Type *dt = I.getType();
                    Type *st = op->getType();
                    if (tyBits(dt) != 0 && tyBits(dt) == tyBits(st) &&
                        (dt->isIntegerTy() || dt->isPointerTy()) &&
                        (st->isIntegerTy() || st->isPointerTy()))
                        A = op;
                } else if (isa<FreezeInst>(&I)) {
                    A = resolveAlias(I.getOperand(0));
                } else if (auto *B = dyn_cast<BinaryOperator>(&I)) {
                    const unsigned opc = B->getOpcode();
                    const Value *L = resolveAlias(B->getOperand(0));
                    const Value *R = resolveAlias(B->getOperand(1));
                    const int bits = tyBits(B->getType());
                    if (bits == 1 || bits == 8 || bits == 16 || bits == 32 || bits == 64) {
                        uint64_t c = 0;
                        auto isConst = [&](const Value *V) -> bool {
                            return isa<ConstantInt>(V) && constToInt(V, &c);
                        };
                        if (opc == Instruction::Sub) {
                            if (isConst(R) && c == 0) A = L;
                        } else if (opc == Instruction::Shl || opc == Instruction::LShr ||
                                   opc == Instruction::AShr) {
                            if (isConst(R) && c == 0) A = L;
                        } else if (opc == Instruction::And) {
                            const uint64_t mask = bits == 64 ? ~0ULL : ((1ULL << bits) - 1ULL);
                            if (isConst(R) && (c & mask) == mask) A = L;
                            else if (isConst(L) && (c & mask) == mask) A = R;
                        } else if (opc == Instruction::Or || opc == Instruction::Xor ||
                                   opc == Instruction::Add) {
                            if (isConst(R) && c == 0) A = L;
                            else if (isConst(L) && c == 0) A = R;
                        } else if (opc == Instruction::Mul) {
                            if (isConst(R) && c == 1) A = L;
                            else if (isConst(L) && c == 1) A = R;
                        }
                    }
                }
                if (A != nullptr && A != &I) aliasOf[&I] = A;
            }
        }
        /* Count uses after alias resolution so single-use in-place rewrites
         * are not fooled by uses that go through aliased instructions. */
        for (BasicBlock &BB : *F) {
            for (Instruction &I : BB) {
                for (Value *op : I.operands()) {
                    const Value *r = resolveAlias(op);
                    if (isa<Instruction>(r)) resolvedUses[r]++;
                }
            }
        }
        /* Values whose uses all stay inside their defining block never need
         * their frame slot after the block ends, so a block-ending cache flush
         * can drop them instead of spilling.  PHI operands are edge copies in
         * a successor block and always count as cross-block uses. */
        for (BasicBlock &BB : *F) {
            for (Instruction &I : BB) {
                for (Value *op : I.operands()) {
                    const Value *r = resolveAlias(op);
                    auto *RI = dyn_cast<Instruction>(r);
                    if (RI == nullptr || slotIdx.find(r) == slotIdx.end()) continue;
                    if (I.getParent() != RI->getParent() || isa<PHINode>(&I))
                        crossBlockUse[r] = 1;
                    if (auto *OI = dyn_cast<Instruction>(op))
                        if (OI != r && OI->getParent() != RI->getParent())
                            crossBlockUse[r] = 1;
                }
            }
        }
        /* Use positions for next-use eviction (same instruction order as
         * emit()).  Only instruction values can enter the register cache. */
        /* Fuse a single-use icmp feeding the block terminator into the
         * branch itself: emit compare+jcc directly instead of materialising
         * an i1 (setcc/and/test). */
        for (BasicBlock *BB : blocks) {
            auto *B = dyn_cast<BranchInst>(BB->getTerminator());
            if (B == nullptr || B->isUnconditional()) continue;
            const Value *C = resolveAlias(B->getCondition());
            auto *IC = dyn_cast<ICmpInst>(C);
            if (IC == nullptr || IC->getParent() != BB) continue;
            if (aliasOf.find(IC) != aliasOf.end()) continue;
            if (tyBits(IC->getOperand(0)->getType()) <= 1) continue;
            int uses = 0; bool onlyBranch = true;
            for (const User *U : IC->users()) {
                uses++;
                if (U != B) { onlyBranch = false; break; }
            }
            if (uses != 1 || !onlyBranch) continue;
            fusedBranchCmp[IC] = 1;
        }
        /* Fuse a single-use icmp feeding a select with simple operands into
         * the select itself: compare + cmovcc instead of materialising i1. */
        for (BasicBlock *BB : blocks) {
            for (Instruction &I : *BB) {
                auto *S = dyn_cast<SelectInst>(&I);
                if (S == nullptr) continue;
                const int bits = tyBits(S->getType());
                if (bits == 0 || !simpleValue(S->getTrueValue(), bits, false) ||
                    !simpleValue(S->getFalseValue(), bits, false)) continue;
                const Value *C = resolveAlias(S->getCondition());
                auto *IC = dyn_cast<ICmpInst>(C);
                if (IC == nullptr || IC->getParent() != BB) continue;
                if (aliasOf.find(IC) != aliasOf.end()) continue;
                if (fusedBranchCmp.find(IC) != fusedBranchCmp.end()) continue;
                if (tyBits(IC->getOperand(0)->getType()) <= 1) continue;
                int uses = 0; bool onlySelect = true;
                for (const User *U : IC->users()) {
                    uses++;
                    if (U != S) { onlySelect = false; break; }
                }
                if (uses != 1 || !onlySelect) continue;
                fusedSelectCmp[IC] = 1;
            }
        }
        /* Keep the CPU state pointer (arg0) in a callee-saved register for the
         * whole block and fold constant-offset GEPs off it into memory
         * operands. Lifted IR touches cpu fields on nearly every access. */
        if (!disable_pin && F->arg_size() >= 1) {
            Argument *A0 = F->getArg(0);
            if (A0->getType()->isPointerTy()) pinnedArg = A0;
        }
        if (pinnedArg != nullptr && !disable_cpugep) {
            for (BasicBlock &BB : *F) {
                for (Instruction &I : BB) {
                    auto *G = dyn_cast<GetElementPtrInst>(&I);
                    if (G == nullptr || resolveAlias(G->getPointerOperand()) != pinnedArg) continue;
                    APInt off(64, 0, true);
                    if (!G->accumulateConstantOffset(DL, off)) continue;
                    if (!off.isSignedIntN(32)) continue;
                    bool ok = true;
                    for (User *U : G->users()) {
                        if (auto *LI = dyn_cast<LoadInst>(U)) {
                            if (LI->getPointerOperand() != G || LI->isAtomic() || LI->isVolatile()) { ok = false; break; }
                        } else if (auto *SI = dyn_cast<StoreInst>(U)) {
                            if (SI->getPointerOperand() != G || SI->isAtomic() || SI->isVolatile()) { ok = false; break; }
                        } else { ok = false; break; }
                    }
                    if (ok) cpuGepOff[G] = static_cast<int32_t>(off.getSExtValue());
                }
            }
        }
        /* Fold single-use constant-offset GEPs directly into their sole
           load/store user's addressing mode. */
        for (BasicBlock &BB : *F) {
            if (disable_fold) break;
            for (Instruction &I : BB) {
                auto *G = dyn_cast<GetElementPtrInst>(&I);
                if (G == nullptr || !G->hasOneUse()) continue;
                if (cpuGepOff.find(G) != cpuGepOff.end()) continue;
                APInt off(64, 0, true);
                if (!G->accumulateConstantOffset(DL, off)) continue;
                if (!off.isSignedIntN(32)) continue;
                User *U = *G->user_begin();
                if (auto *LI = dyn_cast<LoadInst>(U)) {
                    if (LI->getPointerOperand() != G || LI->isAtomic() || LI->isVolatile() ||
                        LI->getParent() != &BB) continue;
                } else if (auto *SI = dyn_cast<StoreInst>(U)) {
                    if (SI->getPointerOperand() != G || SI->isAtomic() || SI->isVolatile() ||
                        SI->getParent() != &BB) continue;
                } else {
                    continue;
                }
                const Value *base = resolveAlias(G->getPointerOperand());
                if (isa<GetElementPtrInst>(base)) continue;
                foldedGep[G] = {base, static_cast<int32_t>(off.getSExtValue())};
            }
        }
        {
            uint32_t seq = 0;
            for (BasicBlock *BB : blocks) {
                for (Instruction &I : *BB) {
                    ++seq;
                    seqOf[&I] = seq;
                    /* A fused icmp is emitted with its branch; move its
                     * operand uses to the branch position so next-use / dead
                     * value analysis keeps them alive until then. */
                    if (isa<ICmpInst>(&I) && (fusedBranchCmp.find(&I) != fusedBranchCmp.end() ||
                                              fusedSelectCmp.find(&I) != fusedSelectCmp.end())) continue;
                    /* A folded GEP is not emitted; its base is used by the
                     * consuming load/store instead, at that instruction. */
                    if (auto *G = dyn_cast<GetElementPtrInst>(&I))
                        if (foldedGep.find(G) != foldedGep.end()) continue;
                    auto countOne = [&](Value *op) {
                        if (auto *G = dyn_cast<GetElementPtrInst>(op)) {
                            auto fg = foldedGep.find(G);
                            if (fg != foldedGep.end()) op = const_cast<Value *>(fg->second.first);
                        }
                        const Value *r = resolveAlias(op);
                        if (isa<Instruction>(r) && slotIdx.find(r) != slotIdx.end())
                            useCnt[r]++;
                    };
                    for (Value *op : I.operands()) countOne(op);
                    if (auto *BI = dyn_cast<BranchInst>(&I)) {
                        if (BI->isConditional()) {
                            const Value *c = resolveAlias(BI->getCondition());
                            if (auto *CI = dyn_cast<ICmpInst>(c))
                                if (fusedBranchCmp.find(CI) != fusedBranchCmp.end())
                                    for (Value *op : CI->operands()) countOne(op);
                        }
                    } else if (auto *SI = dyn_cast<SelectInst>(&I)) {
                        const Value *c = resolveAlias(SI->getCondition());
                        if (auto *CI = dyn_cast<ICmpInst>(c))
                            if (fusedSelectCmp.find(CI) != fusedSelectCmp.end()) {
                                seqOf[CI] = seq;
                                for (Value *op : CI->operands()) countOne(op);
                            }
                    }
                }
            }
            uint32_t total = 0;
            for (auto &kv : useCnt) {
                useOff[kv.first] = total;
                total += kv.second;
            }
            useSeqs.assign(total, 0);
            DenseMap<const Value *, uint32_t> fill;
            fill.reserve(useOff.size());
            for (auto &kv : useOff) fill[kv.first] = kv.second;
            seq = 0;
            for (BasicBlock *BB : blocks) {
                for (Instruction &I : *BB) {
                    ++seq;
                    seqOf[&I] = seq;
                    if (isa<ICmpInst>(&I) && (fusedBranchCmp.find(&I) != fusedBranchCmp.end() ||
                                              fusedSelectCmp.find(&I) != fusedSelectCmp.end())) continue;
                    if (auto *G = dyn_cast<GetElementPtrInst>(&I))
                        if (foldedGep.find(G) != foldedGep.end()) continue;
                    auto addOne = [&](Value *op) {
                        if (auto *G = dyn_cast<GetElementPtrInst>(op)) {
                            auto fg = foldedGep.find(G);
                            if (fg != foldedGep.end()) op = const_cast<Value *>(fg->second.first);
                        }
                        const Value *r = resolveAlias(op);
                        auto it = fill.find(r);
                        if (it == fill.end()) return;
                        useSeqs[it->second++] = seq;
                    };
                    for (Value *op : I.operands()) addOne(op);
                    if (auto *BI = dyn_cast<BranchInst>(&I)) {
                        if (BI->isConditional()) {
                            const Value *c = resolveAlias(BI->getCondition());
                            if (auto *CI = dyn_cast<ICmpInst>(c))
                                if (fusedBranchCmp.find(CI) != fusedBranchCmp.end()) {
                                    seqOf[CI] = seq;
                                    for (Value *op : CI->operands()) addOne(op);
                                }
                        }
                    } else if (auto *SI = dyn_cast<SelectInst>(&I)) {
                        const Value *c = resolveAlias(SI->getCondition());
                        if (auto *CI = dyn_cast<ICmpInst>(c))
                            if (fusedSelectCmp.find(CI) != fusedSelectCmp.end()) {
                                seqOf[CI] = seq;
                                for (Value *op : CI->operands()) addOne(op);
                            }
                    }
                }
            }
            haveUseInfo = true;
        }
        /* %t = load ptr; store %t, ptr %aReg (single use, same block): write the
         * loaded value straight into the alloca's cache slot instead of giving
         * the load its own cache entry and copying it again. */
        for (BasicBlock &BB : *F) {
            if (disable_fuse) break;
            for (Instruction &I : BB) {
                auto *L = dyn_cast<LoadInst>(&I);
                if (L == nullptr || L->isAtomic() || L->isVolatile()) continue;
                if (!L->hasOneUse()) continue;
                auto *S = dyn_cast<StoreInst>(*L->user_begin());
                if (S == nullptr || S->getValueOperand() != L || S->isAtomic() || S->isVolatile()) continue;
                if (S->getParent() != &BB) continue;
                auto *AI = dyn_cast<AllocaInst>(S->getPointerOperand());
                if (AI == nullptr) continue;
                auto ai = allocaInfo.find(AI);
                if (ai == allocaInfo.end() || !ai->second.cacheable) continue;
                /* load A; store A is a self-copy: the fused path would create a
                 * fresh cache slot and read it before it holds the old value. */
                if (L->getPointerOperand() == AI) continue;
                if (tyBytes(L->getType()) != ai->second.bytes ||
                    tyBits(L->getType()) != ai->second.bytes * 8) continue;
                bool seenLoad = false;
                bool ok = true;
                for (Instruction &J : BB) {
                    if (&J == L) { seenLoad = true; continue; }
                    if (&J == S) { if (!seenLoad) ok = false; break; }
                    if (!seenLoad) continue;
                    if (auto *LI = dyn_cast<LoadInst>(&J)) {
                        if (LI->getPointerOperand() == AI) { ok = false; break; }
                    } else if (auto *SI = dyn_cast<StoreInst>(&J)) {
                        if (SI->getPointerOperand() == AI) { ok = false; break; }
                    }
                }
                if (!ok) continue;
                fusedLoadAlloca[L] = AI;
                fusedSkip[S] = 1;
            }
        }
        /* Single-use alloca loads consumed by an ALU/compare/cast/select read
         * the alloca's cache register (or frame slot) directly instead of
         * materializing their own cache entry. */
        for (BasicBlock &BB : *F) {
            if (disable_fold) break;
            for (Instruction &I : BB) {
                auto *L = dyn_cast<LoadInst>(&I);
                if (L == nullptr || L->isAtomic() || L->isVolatile()) continue;
                if (!L->hasOneUse()) continue;
                auto *U = dyn_cast<Instruction>(*L->user_begin());
                if (U == nullptr || U->getParent() != &BB) continue;
                if (aliasOf.find(U) != aliasOf.end()) continue;
                if (!isa<BinaryOperator>(U) && !isa<ICmpInst>(U) && !isa<CastInst>(U) &&
                    !isa<SelectInst>(U)) {
                    auto *S = dyn_cast<StoreInst>(U);
                    if (S == nullptr || S->getValueOperand() != L) continue;
                }
                if (fusedLoadAlloca.find(L) != fusedLoadAlloca.end()) continue;
                auto *AI = dyn_cast<AllocaInst>(L->getPointerOperand());
                if (AI == nullptr) continue;
                auto ai = allocaInfo.find(AI);
                if (ai == allocaInfo.end() || !ai->second.cacheable) continue;
                if (tyBytes(L->getType()) != ai->second.bytes ||
                    tyBits(L->getType()) != ai->second.bytes * 8) continue;
                bool seenLoad = false;
                bool ok = true;
                for (Instruction &J : BB) {
                    if (&J == L) { seenLoad = true; continue; }
                    if (&J == U) { if (!seenLoad) ok = false; break; }
                    if (!seenLoad) continue;
                    if (auto *LI = dyn_cast<LoadInst>(&J)) {
                        if (LI->getPointerOperand() == AI) { ok = false; break; }
                    } else if (auto *SI = dyn_cast<StoreInst>(&J)) {
                        if (SI->getPointerOperand() == AI) { ok = false; break; }
                    }
                }
                if (!ok) continue;
                foldedOperandLoad[L] = AI;
                fusedSkip[L] = 1;
                auto su = seqOf.find(U);
                if (su != seqOf.end()) {
                    auto &need = foldedLiveUntil[AI];
                    if (su->second > need) need = su->second;
                }
            }
        }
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
        v = resolveAlias(v);
        if (v == pinnedArg) { mov_rr64(RAX, R15); return true; }
        {
            if (const AllocaInst *FA = foldedAlloca(v)) {
                auto ai = allocaInfo.find(FA);
                if (ai == allocaInfo.end()) { fail("folded load alloca"); return false; }
                const int cr = cachedRegAlloca(FA);
                if (cr >= 0) mov_rr64(RAX, cr);
                else load_slot_bytes(RAX, ai->second.disp, ai->second.bytes);
                return true;
            }
        }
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
            const int cr = cachedReg(v);
            if (cr >= 0) { mov_rr64(RAX, cr); return true; }
            load_slot_reg(RAX, slotDispFor(it->second));
            return true;
        }
        fail("unsupported value kind: " + describe(v));
        return false;
    }

    bool emitSigned(const Value *v, int bits)
    {
        v = resolveAlias(v);
        if (bits <= 1) return emitValue(v);
        if (auto *ci = dyn_cast<ConstantInt>(v)) {
            mov_imm(RAX, static_cast<uint64_t>(ci->getSExtValue()));
            return true;
        }
        if (!emitValue(v)) return false;
        sign_ext_rax_bits(bits);
        return true;
    }

    bool simpleValue(const Value *v, int bits, bool sign)
    {
        v = resolveAlias(v);
        if (sign && bits == 1) return false;
        if (isa<Constant>(v)) {
            uint64_t x = 0;
            return constToInt(v, &x);
        }
        return slotIdx.find(v) != slotIdx.end();
    }

    bool emitOperandTo(const Value *v, int reg, int bits, bool sign)
    {
        v = resolveAlias(v);
        if (v == pinnedArg) {
            if (reg != R15) mov_rr64(reg, R15);
            return true;
        }
        {
            if (const AllocaInst *FA = foldedAlloca(v)) {
                auto ai = allocaInfo.find(FA);
                if (ai == allocaInfo.end()) return false;
                const int cr = cachedRegAlloca(FA);
                if (cr >= 0) {
                    if (cr != reg) mov_rr64(reg, cr);
                } else {
                    load_slot_bytes(reg, ai->second.disp, ai->second.bytes);
                }
                if (sign && bits > 1 && bits < 64) sign_ext_reg_bits(reg, bits);
                return true;
            }
        }
        if (isa<Constant>(v)) {
            uint64_t x = 0;
            if (!constToInt(v, &x)) return false;
            if (sign && bits < 64) {
                if (bits == 1) x = (x & 1) ? ~0ULL : 0ULL;
                else x = static_cast<uint64_t>(static_cast<int64_t>(x << (64 - bits)) >> (64 - bits));
            }
            mov_imm(reg, x);
            return true;
        }
        auto it = slotIdx.find(v);
        if (it == slotIdx.end()) return false;
        const int cr = cachedReg(v);
        if (cr >= 0) {
            if (cr != reg) mov_rr64(reg, cr);
        } else {
            load_slot_reg(reg, slotDispFor(it->second));
        }
        if (sign && bits > 1 && bits < 64) sign_ext_reg_bits(reg, bits);
        return true;
    }

    /* Emit L into RAX and R into RCX, using direct loads when an operand is a
       constant or an already-slotted SSA value (avoids tmp spill round trips). */
    bool emitPair(const Value *L, const Value *R, int bits, bool sign)
    {
        const bool ls = simpleValue(L, bits, sign);
        const bool rs = simpleValue(R, bits, sign);
        if (rs) {
            if (sign) { if (!emitSigned(L, bits)) return false; }
            else if (!emitValue(L)) return false;
            return emitOperandTo(R, RCX, bits, sign);
        }
        if (ls) {
            if (sign) { if (!emitSigned(R, bits)) return false; }
            else if (!emitValue(R)) return false;
            mov_rr64(RCX, RAX);
            return emitOperandTo(L, RAX, bits, sign);
        }
        if (sign) { if (!emitSigned(R, bits)) return false; }
        else if (!emitValue(R)) return false;
        storeTmp(0);
        if (sign) { if (!emitSigned(L, bits)) return false; }
        else if (!emitValue(L)) return false;
        loadTmp(0, RCX);
        return true;
    }

    void storeSlot(const Value *v)
    {
        auto it = slotIdx.find(v);
        if (it == slotIdx.end()) { fail("no dest slot"); return; }
        defineCached(v);
    }
    void loadScratch(int k) { load_slot_reg(RAX, scratchDisp(k)); }
    void storeScratch(int k) { store_slot_reg(scratchDisp(k), RAX); }

    /* ---- per-block register cache ---- */
    struct CacheEnt {
        const Value *v = nullptr;
        int reg = 0;
        bool dirty = false;
        bool isAlloca = false;
        int32_t disp = 0;
        int32_t bytes = 8;
        int64_t lastUsed = 0;
    };
    static constexpr int kCacheN = 10;
    CacheEnt cache[kCacheN];
    int cacheNext = 0;
    int64_t useClock = 0;
    static int cacheRegAt(int i)
    {
        switch (i) {
            case 0: return R8;
            case 1: return R9;
            case 2: return R10;
            case 3: return RSI;
            case 4: return RDI;
            case 5: return RBX;
            case 6: return R12;
            case 7: return R13;
            case 8: return R14;
            case 9: return R11;
            default: return R14;
        }
    }
    uint32_t nextUse(const Value *v, uint32_t seq) const
    {
        v = resolveAlias(v);
        uint32_t res = UINT32_MAX;
        auto it = useOff.find(v);
        auto cit = useCnt.find(v);
        if (it != useOff.end() && cit != useCnt.end()) {
            const uint32_t *b = useSeqs.data() + it->second;
            const uint32_t *e = b + cit->second;
            const uint32_t *p = std::lower_bound(b, e, seq);
            if (p != e) res = *p;
        }
        if (auto *AI = dyn_cast<AllocaInst>(v)) {
            auto lu = foldedLiveUntil.find(AI);
            if (lu != foldedLiveUntil.end() && seq <= lu->second)
                res = std::min(res, lu->second);
        }
        return res;
    }
    bool deadDrop(const Value *v) const
    {
        if (!haveUseInfo) return false;
        const Value *cv = resolveAlias(v);
        return nextUse(cv, curSeq) == UINT32_MAX &&
               crossBlockUse.find(cv) == crossBlockUse.end();
    }
    /* True when v has no uses after instruction position `seq` anywhere in
       the function (so its register can be repurposed without materialising
       its own slot). */
    bool deadAfter(const Value *v, uint32_t seq) const
    {
        if (!haveUseInfo) return false;
        const Value *cv = resolveAlias(v);
        return nextUse(cv, seq) == UINT32_MAX &&
               crossBlockUse.find(cv) == crossBlockUse.end();
    }
    bool cacheable(const Value *v) const
    {
        v = resolveAlias(v);
        auto *I = dyn_cast<Instruction>(v);
        return I != nullptr && !isa<PHINode>(I) && slotIdx.find(v) != slotIdx.end();
    }
    int cachedReg(const Value *v)
    {
        v = resolveAlias(v);
        for (int i = 0; i < kCacheN; i++) {
            if (!cache[i].isAlloca && cache[i].v == v) {
                cache[i].lastUsed = ++useClock;
                return cache[i].reg;
            }
        }
        return -1;
    }
    int cachedRegAlloca(const Value *v)
    {
        for (int i = 0; i < kCacheN; i++) {
            if (cache[i].isAlloca && cache[i].v == v) {
                cache[i].lastUsed = ++useClock;
                return cache[i].reg;
            }
        }
        return -1;
    }
    void evictCacheSlot(int i)
    {
        if (cache[i].v != nullptr && cache[i].dirty) {
            if (cache[i].isAlloca) store_slot_bytes(cache[i].disp, cache[i].reg, cache[i].bytes);
            else store_slot_reg(cache[i].disp, cache[i].reg);
        }
        cache[i] = CacheEnt{};
    }
    void releaseCacheSlot(int slot)
    {
        if (slot < 0) return;
        if (deadDrop(cache[slot].v)) cache[slot] = CacheEnt{};
        else evictCacheSlot(slot);
    }
    /* Evict the cache entry whose next use is farthest away; entries that are
       dead and not needed across blocks are preferred (no spill at all). */
    int chooseCacheVictim(int avoid1, int avoid2)
    {
        int best = -1;
        uint32_t bestNext = 0;
        bool bestDrop = false;
        for (int i = 0; i < kCacheN; i++) {
            if (cache[i].v == nullptr) continue;
            const int r = cacheRegAt(i);
            if (r == avoid1 || r == avoid2) continue;
            const Value *cv = resolveAlias(cache[i].v);
            const uint32_t nx = haveUseInfo ? nextUse(cv, curSeq) : curSeq + 1;
            const bool drop = haveUseInfo && nx == UINT32_MAX &&
                              crossBlockUse.find(cv) == crossBlockUse.end();
            bool better = false;
            if (best < 0) better = true;
            else if (drop != bestDrop) better = drop;
            else if (nx != bestNext) better = nx > bestNext;
            else better = cache[i].lastUsed < cache[best].lastUsed;
            if (better) { best = i; bestNext = nx; bestDrop = drop; }
        }
        return best;
    }
    void flushCache()
    {
        for (int i = 0; i < kCacheN; i++) {
            if (cache[i].v != nullptr && cache[i].dirty) releaseCacheSlot(i);
            else cache[i] = CacheEnt{};
        }
        cacheNext = 0;
    }
    void flushCacheBlockEnd()
    {
        for (int i = 0; i < kCacheN; i++) {
            if (cache[i].v != nullptr && cache[i].dirty &&
                crossBlockUse.find(cache[i].v) != crossBlockUse.end())
                evictCacheSlot(i);
            else
                cache[i] = CacheEnt{};
        }
        cacheNext = 0;
    }
    /* Before a fall-through branch whose other edges leave the block: make all
       cross-block values visible in their slots (so away-edges and cold stubs
       see the same state) while keeping them live in registers for the
       fall-through successor. */
    void flushCacheBlockEndKeep()
    {
        for (int i = 0; i < kCacheN; i++) {
            if (cache[i].v == nullptr) continue;
            if (crossBlockUse.find(resolveAlias(cache[i].v)) == crossBlockUse.end()) {
                cache[i] = CacheEnt{};
                continue;
            }
            if (!cache[i].dirty) continue;
            if (cache[i].isAlloca) store_slot_bytes(cache[i].disp, cache[i].reg, cache[i].bytes);
            else store_slot_reg(cache[i].disp, cache[i].reg);
            cache[i].dirty = false;
        }
    }
    void clearCache()
    {
        for (int i = 0; i < kCacheN; i++)
            cache[i].v = nullptr;
        cacheNext = 0;
    }
    int allocCacheSlot()
    {
        int slot = -1;
        for (int i = 0; i < kCacheN; i++)
            if (cache[i].v == nullptr) { slot = i; break; }
        if (slot < 0) {
            slot = chooseCacheVictim(-1, -1);
            if (slot < 0) slot = 0;
            releaseCacheSlot(slot);
        }
        return slot;
    }
    void installCache(const Value *v, bool isAlloca, int32_t disp, int32_t bytes, bool dirty)
    {
        const int slot = allocCacheSlot();
        cache[slot].reg = cacheRegAt(slot);
        cache[slot].v = v;
        cache[slot].dirty = dirty;
        cache[slot].isAlloca = isAlloca;
        cache[slot].disp = disp;
        cache[slot].bytes = bytes;
        cache[slot].lastUsed = ++useClock;
        if (cache[slot].reg != RAX) mov_rr64(cache[slot].reg, RAX);
    }
    void defineCached(const Value *v)
    {
        if (!cacheable(v)) { store_slot_reg(slotDisp(v), RAX); return; }
        if (deadDrop(v)) return;
        const int cr = cachedReg(v);
        if (cr >= 0) {
            if (cr != RAX) mov_rr64(cr, RAX);
            for (int i = 0; i < kCacheN; i++)
                if (!cache[i].isAlloca && cache[i].v == v) { cache[i].dirty = true; break; }
            return;
        }
        installCache(v, false, slotDisp(v), 8, true);
    }
    /* Reserve a cache register for a result that will be written directly into
       it (avoids the RAX staging move).  Never evicts avoidReg. */
    int beginCacheResultAvoid(const Value *v, int avoid1, int avoid2)
    {
        if (!cacheable(v)) return -1;
        if (cacheSlotIndex(v) >= 0) return -1;
        int slot = -1;
        for (int i = 0; i < kCacheN; i++)
            if (cache[i].v == nullptr) { slot = i; break; }
        if (slot < 0) {
            slot = chooseCacheVictim(avoid1, avoid2);
            if (slot < 0) return -1;
            releaseCacheSlot(slot);
        }
        CacheEnt &e = cache[slot];
        e.v = v;
        e.reg = cacheRegAt(slot);
        e.dirty = true;
        e.isAlloca = false;
        e.disp = slotDisp(v);
        e.bytes = 8;
        e.lastUsed = ++useClock;
        return slot;
    }
    int beginCacheResult(const Value *v, int avoidReg = -1)
    {
        return beginCacheResultAvoid(v, avoidReg, -1);
    }
    void installCacheFromReg(const Value *v, bool isAlloca, int32_t disp, int32_t bytes,
                             bool dirty, int srcReg)
    {
        const int slot = allocCacheSlot();
        cache[slot].reg = cacheRegAt(slot);
        cache[slot].v = v;
        cache[slot].dirty = dirty;
        cache[slot].isAlloca = isAlloca;
        cache[slot].disp = disp;
        cache[slot].bytes = bytes;
        cache[slot].lastUsed = ++useClock;
        if (cache[slot].reg != srcReg) mov_rr64(cache[slot].reg, srcReg);
    }
    void markAllocaDirty(const AllocaInst *AI)
    {
        for (int i = 0; i < kCacheN; i++)
            if (cache[i].isAlloca && cache[i].v == AI) {
                cache[i].dirty = true;
                cache[i].lastUsed = ++useClock;
                break;
            }
    }
    void storeResultFromReg(const Value *v, int reg)
    {
        const int ds = beginCacheResult(v, reg);
        if (ds >= 0) {
            if (cache[ds].reg != reg) mov_rr64(cache[ds].reg, reg);
            return;
        }
        mov_rr64(RAX, reg);
        storeSlot(v);
    }
    int cacheSlotIndex(const Value *v)
    {
        v = resolveAlias(v);
        for (int i = 0; i < kCacheN; i++)
            if (!cache[i].isAlloca && cache[i].v == v) {
                cache[i].lastUsed = ++useClock;
                return i;
            }
        return -1;
    }
    bool singleUseSsa(const Value *v) const
    {
        v = resolveAlias(v);
        auto *I = dyn_cast<Instruction>(v);
        if (I == nullptr || isa<PHINode>(I)) return false;
        if (slotIdx.find(v) == slotIdx.end()) return false;
        auto it = resolvedUses.find(v);
        return it != resolvedUses.end() && it->second == 1;
    }
    /* An operand's cached register can be overwritten in place when this is its
       last use (not only when it has exactly one use in the whole function). */
    bool operandReusable(const Value *v) const
    {
        return singleUseSsa(v) || deadAfter(v, curSeq + 1);
    }
    bool renameCache(int slot, const Value *nv)
    {
        if (slot < 0 || slot >= kCacheN) return false;
        if (!cacheable(nv)) return false;
        cache[slot].v = nv;
        cache[slot].dirty = true;
        cache[slot].isAlloca = false;
        cache[slot].disp = slotDisp(nv);
        cache[slot].bytes = 8;
        cache[slot].lastUsed = ++useClock;
        return true;
    }

    void emitEdgeCopies(BasicBlock *from, BasicBlock *to)
    {
        if (failed) return;
        if (to->phis().empty()) return;
        /* Fast path: when no incoming value may be clobbered by a destination
           phi slot, write each phi directly without scratch round-trips. */
        enum EdgeKind { EK_BAD, EK_SKIP, EK_REG, EK_R15, EK_CONST, EK_FOLDED, EK_SLOT };
        struct EdgeOp { PHINode *phi; EdgeKind kind; int reg; uint64_t imm; const AllocaInst *ai; int32_t disp; };
        std::vector<EdgeOp> ops;
        SmallPtrSet<const Value *, 16> destSlots;
        bool direct = true;
        for (PHINode &phi : to->phis()) {
            if (slotIdx.find(&phi) == slotIdx.end()) { direct = false; break; }
            destSlots.insert(&phi);
        }
        if (direct) {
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
                if (val == &phi) { ops.push_back({&phi, EK_SKIP, -1, 0, nullptr, 0}); continue; }
                const Value *rv = resolveAlias(val);
                if (const AllocaInst *FA = foldedAlloca(val)) {
                    auto ai = allocaInfo.find(FA);
                    if (ai == allocaInfo.end()) { direct = false; break; }
                    const int cr = cachedRegAlloca(FA);
                    if (cr >= 0) ops.push_back({&phi, EK_REG, cr, 0, nullptr, 0});
                    else ops.push_back({&phi, EK_FOLDED, -1, 0, FA, ai->second.disp});
                    continue;
                }
                if (rv == pinnedArg) { ops.push_back({&phi, EK_R15, R15, 0, nullptr, 0}); continue; }
                if (isa<Constant>(rv)) {
                    uint64_t x = 0;
                    if (!constToInt(rv, &x)) { direct = false; break; }
                    ops.push_back({&phi, EK_CONST, -1, x, nullptr, 0});
                    continue;
                }
                if (isa<Argument>(rv) || isa<Instruction>(rv)) {
                    auto it = slotIdx.find(rv);
                    if (it == slotIdx.end()) { direct = false; break; }
                    const int cr = cachedReg(rv);
                    if (cr >= 0) ops.push_back({&phi, EK_REG, cr, 0, nullptr, 0});
                    else if (!destSlots.count(rv))
                        ops.push_back({&phi, EK_SLOT, -1, 0, nullptr, slotDispFor(it->second)});
                    else { direct = false; break; }
                    continue;
                }
                direct = false;
                break;
            }
        }
        if (direct) {
            for (const EdgeOp &op : ops) {
                const int32_t dst = slotDispFor(slotIdx.find(op.phi)->second);
                switch (op.kind) {
                case EK_SKIP: break;
                case EK_REG: store_slot_reg(dst, op.reg); break;
                case EK_R15: store_slot_reg(dst, R15); break;
                case EK_CONST: mov_imm(RAX, op.imm); store_slot_reg(dst, RAX); break;
                case EK_FOLDED: load_slot_bytes(RAX, op.disp, allocaInfo.find(op.ai)->second.bytes); store_slot_reg(dst, RAX); break;
                case EK_SLOT: load_slot_reg(RAX, op.disp); store_slot_reg(dst, RAX); break;
                default: break;
                }
            }
            return;
        }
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
                if (!alu_imm(0, 8, static_cast<uint64_t>(v), RCX)) {
                    mov_imm(RAX, static_cast<uint64_t>(v));
                    b8(0x48); b8(0x01); b8(0xC1); /* add rcx, rax */
                }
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
        const Value *B0 = resolveAlias(G.getPointerOperand());
        APInt off(64, 0, true);
        if (G.accumulateConstantOffset(DL, off)) {
            const int64_t o = off.getSExtValue();
            const Value *B = B0;
            const int bslot = cacheSlotIndex(B);
            if (bslot >= 0) {
                const int breg = cache[bslot].reg;
                if (singleUseSsa(B)) {
                    if (o != 0) {
                        if (!alu_imm(0, 8, static_cast<uint64_t>(o), breg)) {
                            mov_imm(RCX, static_cast<uint64_t>(o));
                            alu_rr(0x01, 0x00, breg, RCX, 8);
                        }
                    }
                    if (renameCache(bslot, &G)) return;
                    mov_rr64(RAX, breg);
                    storeSlot(&G);
                    return;
                }
                const int ds = beginCacheResult(&G, breg);
                if (ds >= 0) {
                    const int dreg = cache[ds].reg;
                    if (o == 0) {
                        mov_rr64(dreg, breg);
                    } else if (o >= INT32_MIN && o <= INT32_MAX) {
                        lea_reg_base_disp(dreg, breg, static_cast<int32_t>(o));
                    } else {
                        mov_rr64(dreg, breg);
                        if (!alu_imm(0, 8, static_cast<uint64_t>(o), dreg)) {
                            mov_imm(RCX, static_cast<uint64_t>(o));
                            alu_rr(0x01, 0x00, dreg, RCX, 8);
                        }
                    }
                    return;
                }
            } else {
                auto bit = slotIdx.find(B);
                if (bit != slotIdx.end()) {
                    const int ds = beginCacheResult(&G, RAX);
                    if (ds >= 0) {
                        const int dreg = cache[ds].reg;
                        if (o == 0 || (o >= INT32_MIN && o <= INT32_MAX)) {
                            load_slot_reg(RAX, slotDispFor(bit->second));
                            if (o == 0) mov_rr64(dreg, RAX);
                            else lea_reg_base_disp(dreg, RAX, static_cast<int32_t>(o));
                            return;
                        }
                    }
                }
            }
            if (!emitValue(B)) return;
            if (o != 0) {
                if (!alu_imm(0, 8, static_cast<uint64_t>(o))) {
                    mov_imm(RCX, static_cast<uint64_t>(o));
                    alu_rcx(0x01, 0x00, 8);
                }
            }
            storeSlot(&G);
            return;
        }
        if (G.getNumIndices() == 1 && !DL.getTypeAllocSize(G.getSourceElementType()).isScalable()) {
            const Value *idx = G.getOperand(1);
            const int ibits = tyBits(idx->getType());
            if (ibits != 0) {
                const Value *B = B0;
                const int bslot = cacheSlotIndex(B);
                if (bslot >= 0) {
                    mov_rr64(RDX, cache[bslot].reg);
                } else {
                    uint64_t bv = 0;
                    if (isa<Constant>(B) && constToInt(B, &bv)) {
                        mov_imm(RDX, bv);
                    } else {
                        if (!emitValue(B)) return;
                        mov_rr64(RDX, RAX);
                    }
                }
                const uint64_t scale = DL.getTypeAllocSize(G.getSourceElementType()).getFixedValue();
                if (auto *ci = dyn_cast<ConstantInt>(idx)) {
                    const int64_t v = ci->getSExtValue() * static_cast<int64_t>(scale);
                    if (v != 0 && !alu_imm(0, 8, static_cast<uint64_t>(v), RDX)) {
                        mov_imm(RAX, static_cast<uint64_t>(v));
                        alu_rr(0x01, 0x00, RDX, RAX, 8);
                    }
                } else {
                    if (!emitSigned(idx, ibits)) return;
                    if (scale != 1) {
                        b8(0x48); b8(0x69); b8(0xC0); b32(static_cast<uint32_t>(scale));
                    }
                    alu_rr(0x01, 0x00, RDX, RAX, 8);
                }
                storeResultFromReg(&G, RDX);
                return;
            }
        }
        const int gslot = cacheSlotIndex(B0);
        if (gslot >= 0) {
            mov_rr64(RDX, cache[gslot].reg);
        } else {
            uint64_t bv = 0;
            if (isa<Constant>(B0) && constToInt(B0, &bv)) {
                mov_imm(RDX, bv);
            } else {
                if (!emitValue(B0)) return;
                mov_rr64(RDX, RAX);
            }
        }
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
                    if (!alu_imm(0, 8, foff, RCX)) {
                        mov_imm(RAX, foff);
                        b8(0x48); b8(0x01); b8(0xC1);
                    }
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
        storeResultFromReg(&G, RDX);
    }

    void loadCallArgs(CallInst &C)
    {
        static const int argReg[6] = {RDI, RSI, RDX, RCX, R8, R9};
        const unsigned argc = static_cast<unsigned>(C.arg_size());
        std::vector<uint8_t> kind(argc, 0); /* 0=complex/stack, 1=slot, 2=const */
        std::vector<uint64_t> cvals(argc, 0);
        std::vector<int> slots(argc, -1);
        for (unsigned i = 0; i < argc; i++) {
            const Value *a = resolveAlias(C.getArgOperand(i));
            const int bits = tyBits(a->getType());
            if (i < 6 && bits != 0) {
                if (isa<Constant>(a)) {
                    uint64_t x = 0;
                    if (constToInt(a, &x)) { kind[i] = 2; cvals[i] = x; continue; }
                } else {
                    auto it = slotIdx.find(a);
                    if (it != slotIdx.end() && foldedAlloca(a) == nullptr &&
                        (dyn_cast<LoadInst>(a) == nullptr ||
                         fusedLoadAlloca.find(dyn_cast<LoadInst>(a)) == fusedLoadAlloca.end())) {
                        kind[i] = 1; slots[i] = it->second; continue;
                    }
                }
            }
            if (!emitValue(a)) return;
            store_slot_reg(argDisp(static_cast<int>(i)), RAX);
        }
        const unsigned nreg = argc < 6 ? argc : 6;
        for (unsigned k = 0; k < nreg; k++) {
            if (kind[k] == 2) mov_imm(argReg[k], cvals[k]);
            else if (kind[k] == 1) load_slot_reg(argReg[k], slotDispFor(slots[k]));
            else load_slot_reg(argReg[k], argDisp(static_cast<int>(k)));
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
        if (name == "llvm.umax.i64" || name == "llvm.umax.i32" || name == "llvm.umax.i16" ||
            name == "llvm.umin.i64" || name == "llvm.umin.i32" || name == "llvm.umin.i16" ||
            name == "llvm.smax.i64" || name == "llvm.smax.i32" || name == "llvm.smax.i16" ||
            name == "llvm.smin.i64" || name == "llvm.smin.i32" || name == "llvm.smin.i16") {
            const int bits = name.compare(name.size() - 4, 4, ".i64") == 0 ? 64 : (name.compare(name.size() - 4, 4, ".i32") == 0 ? 32 : 16);
            const bool is_signed = name[5] == 's';
            const bool is_min = name.substr(6, 3) == "min";
            if (C.arg_size() != 2) { fail("intrinsic args: " + name); return; }
            if (!emitValue(C.getArgOperand(0))) return;
            if (is_signed) sign_ext_rax_bits(bits);
            storeTmp(0);
            if (!emitValue(C.getArgOperand(1))) return;
            if (is_signed) sign_ext_rax_bits(bits);
            storeTmp(1);
            loadTmp(0, RAX);
            loadTmp(1, RCX);
            alu_rcx(0x39, 0x38, 8); /* cmp rax, rcx */
            if (is_min)
                cmov_rax_rcx(is_signed ? 0x0F : 0x07); /* cmovg (signed) / cmova (unsigned) */
            else
                cmov_rax_rcx(is_signed ? 0x0C : 0x02); /* cmovl / cmovb */
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        if (name == "llvm.usub.sat.i64" || name == "llvm.usub.sat.i32" || name == "llvm.usub.sat.i16") {
            if (C.arg_size() != 2) { fail("intrinsic args: " + name); return; }
            if (!emitValue(C.getArgOperand(0))) return;
            storeTmp(0);
            if (!emitValue(C.getArgOperand(1))) return;
            storeTmp(1);
            loadTmp(0, RAX);
            loadTmp(1, RCX);
            alu_rcx(0x29, 0x28, 8); /* sub rax, rcx */
            mov_imm(RDX, 0);
            cmov_rax_rdx(0x02); /* cmovb -> 0 on borrow */
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        if (name == "llvm.cttz.i64" || name == "llvm.cttz.i32" || name == "llvm.cttz.i16") {
            const bool w64 = name == "llvm.cttz.i64";
            const int bits = w64 ? 64 : (name == "llvm.cttz.i32" ? 32 : 16);
            if (C.arg_size() != 2) { fail("intrinsic args: " + name); return; }
            if (!emitValue(C.getArgOperand(0))) return;
            test_rax();
            const size_t jz = jcc(4);
            bsf_rcx_rax(w64 ? 8 : 4);
            b8(0x48); b8(0x89); b8(0xC8); /* mov rax, rcx */
            const size_t jend = jmp_rel();
            patch32(jz, code.size());
            mov_imm(RAX, bits);
            patch32(jend, code.size());
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        if (name == "llvm.fshl.i64" || name == "llvm.fshl.i32") {
            const bool w64 = name == "llvm.fshl.i64";
            if (C.arg_size() != 3) { fail("intrinsic args: " + name); return; }
            if (!emitValue(C.getArgOperand(0))) return;
            storeTmp(0);
            if (!emitValue(C.getArgOperand(1))) return;
            storeTmp(1);
            if (!emitValue(C.getArgOperand(2))) return;
            storeTmp(2);
            loadTmp(2, RCX);
            loadTmp(0, RAX);
            loadTmp(1, RDX);
            shld_rax_rdx_cl(w64 ? 8 : 4);
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        if (name == "llvm.abs.i64" || name == "llvm.abs.i32" || name == "llvm.abs.i16") {
            if (C.arg_size() != 1 && C.arg_size() != 2) { fail("intrinsic args: " + name); return; }
            const int bits = name.compare(name.size() - 4, 4, ".i64") == 0 ? 64 : (name.compare(name.size() - 4, 4, ".i32") == 0 ? 32 : 16);
            if (!emitSigned(C.getArgOperand(0), bits)) return;
            b8(0x48); b8(0x89); b8(0xC2); /* mov rdx, rax */
            b8(0x48); b8(0xC1); b8(0xFA); b8(0x3F); /* sar rdx, 63 */
            b8(0x48); b8(0x31); b8(0xD0); /* xor rax, rdx */
            b8(0x48); b8(0x29); b8(0xD0); /* sub rax, rdx */
            canonicalize(ret);
            storeSlot(&C);
            return;
        }
        fail("intrinsic call: " + name);
    }

    void emitCall(CallInst &C)
    {
        flushCache();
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
                mov_imm(R11, addr);
            } else {
                if (!emitValue(C.getCalledOperand())) return;
                mov_rr64(R11, RAX);
            }
            loadCallArgs(C);
            if (failed) return;
            restore_saved();
            jmp_r11();
            return;
        }
        if (callee != nullptr) {
            uint64_t addr = 0;
            if (!resolve(callee->getName().str(), &addr)) { fail("unresolved callee"); return; }
            mov_imm(R11, addr);
        } else {
            if (!emitValue(C.getCalledOperand())) return;
            mov_rr64(R11, RAX);
        }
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

    /* Load L into dr (a cache register) using the cheapest available addressing
       form. Does not create a cache entry for L itself. */
    bool emitLoadInto(LoadInst &L, int dr)
    {
        Type *T = L.getType();
        const int bytes = tyBytes(T);
        const int bits = tyBits(T);
        const Value *P = resolveAlias(L.getPointerOperand());
        if (auto *AI = dyn_cast<AllocaInst>(P)) {
            auto ai = allocaInfo.find(AI);
            if (ai != allocaInfo.end() && ai->second.cacheable && bits == ai->second.bytes * 8) {
                const int cr = cachedRegAlloca(AI);
                if (cr >= 0) {
                    if (cr != dr) mov_rr64(dr, cr);
                } else {
                    load_slot_bytes(dr, ai->second.disp, bytes);
                }
                if (bits == 1) canonicalize_reg(dr, 1);
                return true;
            }
        }
        if (pinnedArg != nullptr && (P == pinnedArg || cpuGepOff.find(P) != cpuGepOff.end())) {
            const int32_t coff = (P == pinnedArg) ? 0 : cpuGepOff.lookup(P);
            load_ptr_disp(dr, R15, coff, bytes, false);
            if (bits == 1) canonicalize_reg(dr, 1);
            return true;
        }
        if (auto fgit = foldedGep.find(dyn_cast<GetElementPtrInst>(P)); fgit != foldedGep.end()) {
            const Value *gbase = fgit->second.first;
            const int32_t goff = fgit->second.second;
            if (pinnedArg != nullptr && (gbase == pinnedArg || cpuGepOff.find(gbase) != cpuGepOff.end())) {
                const int64_t total = static_cast<int64_t>((gbase == pinnedArg) ? 0 : cpuGepOff.lookup(gbase)) + goff;
                if (total >= INT32_MIN && total <= INT32_MAX) {
                    load_ptr_disp(dr, R15, static_cast<int32_t>(total), bytes, false);
                    if (bits == 1) canonicalize_reg(dr, 1);
                    return true;
                }
            }
            const int bslot = cacheSlotIndex(gbase);
            if (bslot >= 0) {
                load_ptr_disp(dr, cache[bslot].reg, goff, bytes, false);
            } else {
                auto bit = slotIdx.find(gbase);
                if (bit != slotIdx.end()) {
                    load_slot_reg(RAX, slotDispFor(bit->second));
                    load_ptr_disp(dr, RAX, goff, bytes, false);
                } else if (isa<Constant>(gbase)) {
                    uint64_t bv = 0;
                    if (!constToInt(gbase, &bv)) { fail("folded load const base"); return false; }
                    mov_imm(RAX, bv);
                    load_ptr_disp(dr, RAX, goff, bytes, false);
                } else {
                    if (!emitValue(gbase)) return false;
                    load_ptr_disp(dr, RAX, goff, bytes, false);
                }
            }
            if (bits == 1) canonicalize_reg(dr, 1);
            return true;
        }
        const int pslot = cacheSlotIndex(P);
        if (pslot >= 0) {
            load_ptr_reg(dr, cache[pslot].reg, bytes, false);
        } else {
            auto pit = slotIdx.find(P);
            if (pit != slotIdx.end()) {
                load_slot_reg(RAX, slotDispFor(pit->second));
                load_ptr_reg(dr, RAX, bytes, false);
            } else if (isa<Constant>(P)) {
                uint64_t pv = 0;
                if (!constToInt(P, &pv)) { fail("fused load const"); return false; }
                mov_imm(RAX, pv);
                load_ptr_reg(dr, RAX, bytes, false);
            } else {
                if (!emitValue(P)) return false;
                load_ptr_reg(dr, RAX, bytes, false);
            }
        }
        if (bits == 1) canonicalize_reg(dr, 1);
        return true;
    }

    void emitFusedLoad(LoadInst &L, const AllocaInst *AI)
    {
        auto ai = allocaInfo.find(AI);
        if (ai == allocaInfo.end()) { fail("fused alloca"); return; }
        int cr = cachedRegAlloca(AI);
        if (cr < 0) {
            const int slot = allocCacheSlot();
            CacheEnt &e = cache[slot];
            e.v = AI;
            e.reg = cacheRegAt(slot);
            e.dirty = true;
            e.isAlloca = true;
            e.disp = ai->second.disp;
            e.bytes = ai->second.bytes;
            e.lastUsed = ++useClock;
            cr = e.reg;
        } else {
            markAllocaDirty(AI);
        }
        emitLoadInto(L, cr);
    }

    void emitLoad(LoadInst &L)
    {
        Type *T = L.getType();
        const int bytes = tyBytes(T);
        const int bits = tyBits(T);
        if (!L.isAtomic() && !L.isVolatile()) {
            if (auto *AI = dyn_cast<AllocaInst>(L.getPointerOperand())) {
                auto ai = allocaInfo.find(AI);
                if (ai != allocaInfo.end() && ai->second.cacheable &&
                    bits == ai->second.bytes * 8) {
                    const int cr = cachedRegAlloca(AI);
                    if (cr >= 0) {
                        const int ds = beginCacheResult(&L, cr);
                        if (ds >= 0) {
                            const int dr = cache[ds].reg;
                            mov_rr64(dr, cr);
                            if (bits == 1) canonicalize_reg(dr, 1);
                            return;
                        }
                        mov_rr64(RAX, cr);
                        canonicalize(T);
                        storeSlot(&L);
                        return;
                    }
                    load_slot_bytes(RAX, ai->second.disp, bytes);
                    canonicalize(T);
                    installCache(AI, true, ai->second.disp, ai->second.bytes, false);
                    storeSlot(&L);
                    return;
                }
            }
        }
        const Value *P = resolveAlias(L.getPointerOperand());
        const Value *gbase = nullptr;
        int32_t goff = 0;
        if (auto fgit = foldedGep.find(dyn_cast<GetElementPtrInst>(P)); fgit != foldedGep.end()) {
            gbase = fgit->second.first;
            goff = fgit->second.second;
            if (pinnedArg != nullptr && (gbase == pinnedArg || cpuGepOff.find(gbase) != cpuGepOff.end())) {
                const int64_t total = static_cast<int64_t>((gbase == pinnedArg) ? 0 : cpuGepOff.lookup(gbase)) + goff;
                if (total >= INT32_MIN && total <= INT32_MAX) {
                    const int32_t coff = static_cast<int32_t>(total);
                    const int ds = beginCacheResult(&L, R15);
                    if (ds >= 0) {
                        const int dr = cache[ds].reg;
                        load_ptr_disp(dr, R15, coff, bytes, false);
                        if (bits == 1) canonicalize_reg(dr, 1);
                        return;
                    }
                    load_ptr_disp(RAX, R15, coff, bytes, false);
                    canonicalize(T);
                    storeSlot(&L);
                    return;
                }
            }
            const int bslot = cacheSlotIndex(gbase);
            if (bslot >= 0) {
                const int breg = cache[bslot].reg;
                const int ds = beginCacheResult(&L, breg);
                if (ds >= 0) {
                    const int dr = cache[ds].reg;
                    load_ptr_disp(dr, breg, goff, bytes, false);
                    if (bits == 1) canonicalize_reg(dr, 1);
                    return;
                }
            } else {
                auto bit = slotIdx.find(gbase);
                if (bit != slotIdx.end()) {
                    const int ds = beginCacheResult(&L, RAX);
                    if (ds >= 0) {
                        const int dr = cache[ds].reg;
                        load_slot_reg(RAX, slotDispFor(bit->second));
                        load_ptr_disp(dr, RAX, goff, bytes, false);
                        if (bits == 1) canonicalize_reg(dr, 1);
                        return;
                    }
                } else if (isa<Constant>(gbase)) {
                    uint64_t bv = 0;
                    if (constToInt(gbase, &bv)) {
                        const int ds = beginCacheResult(&L, RAX);
                        if (ds >= 0) {
                            const int dr = cache[ds].reg;
                            mov_imm(RAX, bv);
                            load_ptr_disp(dr, RAX, goff, bytes, false);
                            if (bits == 1) canonicalize_reg(dr, 1);
                            return;
                        }
                    }
                }
            }
            if (!emitValue(gbase)) return;
            const int ds = beginCacheResult(&L, RAX);
            if (ds >= 0) {
                const int dr = cache[ds].reg;
                load_ptr_disp(dr, RAX, goff, bytes, false);
                if (bits == 1) canonicalize_reg(dr, 1);
                return;
            }
            load_ptr_disp(RAX, RAX, goff, bytes, false);
            canonicalize(T);
            storeSlot(&L);
            return;
        }
        if (pinnedArg != nullptr && !L.isAtomic() && !L.isVolatile()) {
            int32_t coff = 0;
            bool cfold = false;
            if (P == pinnedArg) {
                cfold = true;
            } else {
                auto git = cpuGepOff.find(P);
                if (git != cpuGepOff.end()) { cfold = true; coff = git->second; }
            }
            if (cfold) {
                const int ds = beginCacheResult(&L, R15);
                if (ds >= 0) {
                    const int dr = cache[ds].reg;
                    load_ptr_disp(dr, R15, coff, bytes, false);
                    if (bits == 1) canonicalize_reg(dr, 1);
                    return;
                }
                load_ptr_disp(RAX, R15, coff, bytes, false);
                canonicalize(T);
                storeSlot(&L);
                return;
            }
        }
        const int pslot = cacheSlotIndex(P);
        if (pslot >= 0) {
            const int base = cache[pslot].reg;
            const int ds = beginCacheResult(&L, base);
            if (ds >= 0) {
                const int dr = cache[ds].reg;
                load_ptr_reg(dr, base, bytes, false);
                if (bits == 1) canonicalize_reg(dr, 1);
                if (L.isAtomic() && L.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
                return;
            }
        } else {
            auto pit = slotIdx.find(P);
            if (pit != slotIdx.end()) {
                const int ds = beginCacheResult(&L, RAX);
                if (ds >= 0) {
                    const int dr = cache[ds].reg;
                    load_slot_reg(RAX, slotDispFor(pit->second));
                    load_ptr_reg(dr, RAX, bytes, false);
                    if (bits == 1) canonicalize_reg(dr, 1);
                    if (L.isAtomic() && L.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
                    return;
                }
            } else if (isa<Constant>(P)) {
                uint64_t pv = 0;
                if (constToInt(P, &pv)) {
                    const int ds = beginCacheResult(&L, RAX);
                    if (ds >= 0) {
                        const int dr = cache[ds].reg;
                        mov_imm(RAX, pv);
                        load_ptr_reg(dr, RAX, bytes, false);
                        if (bits == 1) canonicalize_reg(dr, 1);
                        if (L.isAtomic() && L.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
                        return;
                    }
                }
            }
        }
        if (!emitValue(P)) return;
        const int ds = beginCacheResult(&L, RAX);
        if (ds >= 0) {
            const int dr = cache[ds].reg;
            load_ptr_reg(dr, RAX, bytes, false);
            if (bits == 1) canonicalize_reg(dr, 1);
            if (L.isAtomic() && L.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
            return;
        }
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
        const Value *V = S.getValueOperand();
        const Value *P = resolveAlias(S.getPointerOperand());
        if (!S.isAtomic() && !S.isVolatile()) {
            if (auto *AI = dyn_cast<AllocaInst>(P)) {
                auto ai = allocaInfo.find(AI);
                if (ai != allocaInfo.end() && ai->second.cacheable &&
                    vbits == ai->second.bytes * 8) {
                    const int cr = cachedRegAlloca(AI);
                    const int vslot = cacheSlotIndex(V);
                    /* If the stored value is dead after this store, hand its
                       register over to the alloca instead of copying: the
                       alloca slot is overwritten, so its previous register
                       contents can be discarded without a write-back. */
                    if (vslot >= 0 && deadAfter(V, curSeq + 1)) {
                        int aslot = -1;
                        for (int i = 0; i < kCacheN; i++)
                            if (cache[i].isAlloca && cache[i].v == AI) { aslot = i; break; }
                        if (aslot >= 0) {
                            if (cache[aslot].reg == cache[vslot].reg) {
                                markAllocaDirty(AI);
                                return;
                            }
                            /* old alloca value is overwritten: discard, no write-back */
                            cache[aslot] = CacheEnt{};
                        }
                        cache[vslot].v = AI;
                        cache[vslot].isAlloca = true;
                        cache[vslot].disp = ai->second.disp;
                        cache[vslot].bytes = ai->second.bytes;
                        cache[vslot].dirty = true;
                        cache[vslot].lastUsed = ++useClock;
                        return;
                    }
                    if (cr >= 0 && vslot >= 0) {
                        mov_rr64(cr, cache[vslot].reg);
                        markAllocaDirty(AI);
                        return;
                    }
                    if (cr >= 0 && isa<Constant>(V)) {
                        uint64_t x = 0;
                        if (constToInt(V, &x)) {
                            mov_imm(cr, x);
                            markAllocaDirty(AI);
                            return;
                        }
                    }
                    if (cr < 0 && isa<Constant>(V)) {
                        uint64_t x = 0;
                        if (constToInt(V, &x)) {
                            const int slot = allocCacheSlot();
                            CacheEnt &e = cache[slot];
                            e.v = AI;
                            e.reg = cacheRegAt(slot);
                            e.dirty = true;
                            e.isAlloca = true;
                            e.disp = ai->second.disp;
                            e.bytes = ai->second.bytes;
                            e.lastUsed = ++useClock;
                            mov_imm(e.reg, x);
                            return;
                        }
                    }
                    if (cr < 0 && vslot >= 0) {
                        installCacheFromReg(AI, true, ai->second.disp, ai->second.bytes, true,
                                            cache[vslot].reg);
                        return;
                    }
                    if (cr >= 0 && simpleValue(V, vbits, false)) {
                        if (!emitOperandTo(V, cr, vbits, false)) return;
                        canonicalize_reg(cr, vbits);
                        markAllocaDirty(AI);
                        return;
                    }
                    if (cr < 0 && simpleValue(V, vbits, false) && !isa<Constant>(V) &&
                        foldedAlloca(V) != AI) {
                        const int slot = allocCacheSlot();
                        CacheEnt &e = cache[slot];
                        e.v = AI;
                        e.reg = cacheRegAt(slot);
                        e.dirty = true;
                        e.isAlloca = true;
                        e.disp = ai->second.disp;
                        e.bytes = ai->second.bytes;
                        e.lastUsed = ++useClock;
                        if (!emitOperandTo(V, e.reg, vbits, false)) return;
                        canonicalize_reg(e.reg, vbits);
                        return;
                    }
                    if (!emitValue(V)) return;
                    canonicalize(T);
                    if (cr >= 0) {
                        mov_rr64(cr, RAX);
                        markAllocaDirty(AI);
                    } else {
                        installCache(AI, true, ai->second.disp, ai->second.bytes, true);
                    }
                    return;
                }
            }
        }
        if (!S.isAtomic() && !S.isVolatile()) {
            if (auto fgit = foldedGep.find(dyn_cast<GetElementPtrInst>(P)); fgit != foldedGep.end()) {
                const Value *gbase = fgit->second.first;
                const int32_t goff = fgit->second.second;
                const int vslot = cacheSlotIndex(V);
                int vr = -1;
                if (vslot >= 0) {
                    vr = cache[vslot].reg;
                } else {
                    if (!emitOperandTo(V, RCX, vbits, false)) return;
                    vr = RCX;
                }
                if (pinnedArg != nullptr && (gbase == pinnedArg || cpuGepOff.find(gbase) != cpuGepOff.end())) {
                    const int64_t total = static_cast<int64_t>((gbase == pinnedArg) ? 0 : cpuGepOff.lookup(gbase)) + goff;
                    if (total >= INT32_MIN && total <= INT32_MAX) {
                        store_ptr_disp(bytes, R15, static_cast<int32_t>(total), vr);
                        return;
                    }
                }
                const int bslot = cacheSlotIndex(gbase);
                if (bslot >= 0) {
                    store_ptr_disp(bytes, cache[bslot].reg, goff, vr);
                    return;
                }
                auto bit = slotIdx.find(gbase);
                if (bit != slotIdx.end()) {
                    load_slot_reg(RAX, slotDispFor(bit->second));
                } else if (isa<Constant>(gbase)) {
                    uint64_t bv = 0;
                    if (!constToInt(gbase, &bv)) { fail("folded store const base"); return; }
                    mov_imm(RAX, bv);
                } else {
                    if (!emitValue(gbase)) return;
                }
                store_ptr_disp(bytes, RAX, goff, vr);
                return;
            }
        }
        const bool ps = simpleValue(P, 64, false);
        const bool vs = simpleValue(V, vbits, false);
        if (pinnedArg != nullptr && !S.isAtomic() && !S.isVolatile()) {
            int32_t coff = 0;
            bool cfold = false;
            if (P == pinnedArg) {
                cfold = true;
            } else {
                auto git = cpuGepOff.find(P);
                if (git != cpuGepOff.end()) { cfold = true; coff = git->second; }
            }
            if (cfold) {
                const int vslot = cacheSlotIndex(V);
                int vr = -1;
                if (vslot >= 0) {
                    vr = cache[vslot].reg;
                } else {
                    if (!emitOperandTo(V, RCX, vbits, false)) return;
                    vr = RCX;
                }
                store_ptr_disp(bytes, R15, coff, vr);
                return;
            }
        }
        if (ps) {
            const int vslot = cacheSlotIndex(V);
            if (vslot >= 0) {
                const int vr = cache[vslot].reg;
                const int pslot = cacheSlotIndex(P);
                if (S.isAtomic() && S.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
                if (pslot >= 0) {
                    store_ptr_reg(bytes, cache[pslot].reg, vr);
                } else {
                    if (!emitOperandTo(P, RAX, 64, false)) return;
                    store_ptr_reg(bytes, RAX, vr);
                }
                if (S.isAtomic() && S.getOrdering() == AtomicOrdering::SequentiallyConsistent) mfence();
                return;
            }
        }
        if (ps) {
            if (!emitValue(V)) return;
            mov_rr64(RCX, RAX);
            if (!emitOperandTo(P, RAX, 64, false)) return;
        } else if (vs) {
            if (!emitValue(P)) return;
            mov_rr64(RDX, RAX);
            if (!emitOperandTo(V, RCX, vbits, false)) return;
            mov_rr64(RAX, RDX);
        } else {
            if (!emitValue(V)) return;
            storeTmp(0);
            if (!emitValue(P)) return;
            loadTmp(0, RCX);
        }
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
        const Value *L = resolveAlias(I.getOperand(0));
        const Value *R = resolveAlias(I.getOperand(1));
        if ((op == Instruction::SDiv || op == Instruction::UDiv || op == Instruction::SRem ||
             op == Instruction::URem || op == Instruction::Shl || op == Instruction::LShr ||
             op == Instruction::AShr) && bits == 1) {
            fail("i1 div/shift");
            return;
        }
        switch (op) {
            case Instruction::Add: case Instruction::Sub: case Instruction::And:
            case Instruction::Or: case Instruction::Xor: {
                int digit = 0;
                uint8_t op32 = 0x01, op8 = 0x00;
                if (op == Instruction::Add) { digit = 0; op32 = 0x01; op8 = 0x00; }
                else if (op == Instruction::Sub) { digit = 5; op32 = 0x29; op8 = 0x28; }
                else if (op == Instruction::And) { digit = 4; op32 = 0x21; op8 = 0x20; }
                else if (op == Instruction::Or) { digit = 1; op32 = 0x09; op8 = 0x08; }
                else { digit = 6; op32 = 0x31; op8 = 0x30; }
                const int lslot = operandReusable(L) ? cacheSlotIndex(L) : -1;
                if (lslot >= 0) {
                    const int lcr = cache[lslot].reg;
                    bool done = false;
                    uint64_t imm = 0;
                    if (isa<Constant>(R) && constToInt(R, &imm)) {
                        done = alu_imm(digit, bytes, imm, lcr);
                        if (!done) {
                            mov_imm(RCX, imm);
                            alu_rr(op32, op8, lcr, RCX, bytes);
                            done = true;
                        }
                    } else {
                        const int rslot = cacheSlotIndex(R);
                        if (rslot >= 0) {
                            alu_rr(op32, op8, lcr, cache[rslot].reg, bytes);
                            done = true;
                        } else if (!isa<Constant>(R)) {
                            auto rit = slotIdx.find(R);
                            if (rit != slotIdx.end() && foldedAlloca(R) == nullptr) {
                                alu_rm(digit, lcr, slotDispFor(rit->second), bytes);
                                done = true;
                            }
                        }
                    }
                    if (done) {
                        canonicalize_reg(lcr, bits);
                        if (renameCache(lslot, &I)) return;
                        mov_rr64(RAX, lcr);
                        break;
                    }
                }
                /* Copy L into the result register and compute there: avoids the
                   RAX staging moves when L is still live or R is not cached. */
                {
                    const int lslot2 = cacheSlotIndex(L);
                    if (lslot2 >= 0) {
                        const int lreg = cache[lslot2].reg;
                        const int rslot2 = cacheSlotIndex(R);
                        const int rreg = rslot2 >= 0 ? cache[rslot2].reg : -1;
                        uint64_t c = 0;
                        const bool rconst = isa<Constant>(R) && constToInt(R, &c);
                        int rdisp = -1;
                        if (!rconst && rreg < 0 && !isa<Constant>(R)) {
                            auto rit = slotIdx.find(R);
                            if (rit != slotIdx.end() && foldedAlloca(R) == nullptr)
                                rdisp = slotDispFor(rit->second);
                        }
                        if (rconst || rreg >= 0 || rdisp >= 0) {
                            const int ds = beginCacheResultAvoid(&I, lreg, rreg);
                            if (ds >= 0) {
                                const int dr = cache[ds].reg;
                                mov_rr64(dr, lreg);
                                if (rconst) {
                                    if (!alu_imm(digit, bytes, c, dr)) {
                                        mov_imm(RCX, c);
                                        alu_rr(op32, op8, dr, RCX, bytes);
                                    }
                                } else if (rreg >= 0) {
                                    alu_rr(op32, op8, dr, rreg, bytes);
                                } else {
                                    alu_rm(digit, dr, rdisp, bytes);
                                }
                                canonicalize_reg(dr, bits);
                                return;
                            }
                        }
                    }
                }
                /* Direct-write path: read operands straight into the result
                   register, avoiding RAX staging when L is not reusable. */
                if (bits > 1 && simpleValue(L, bits, false) &&
                    simpleValue(R, bits, false)) {
                    uint64_t c = 0;
                    const bool rconst = isa<Constant>(R) && constToInt(R, &c);
                    int lreg = cachedReg(L);
                    if (lreg < 0) {
                        if (const AllocaInst *FA = foldedAlloca(L)) lreg = cachedRegAlloca(FA);
                    }
                    int rreg = cachedReg(R);
                    if (rreg < 0) {
                        if (const AllocaInst *FA = foldedAlloca(R)) rreg = cachedRegAlloca(FA);
                    }
                    const int ds = beginCacheResultAvoid(&I, lreg, rreg);
                    if (ds >= 0) {
                        const int dr = cache[ds].reg;
                        if (!emitOperandTo(L, dr, bits, false)) return;
                        if (rconst) {
                            if (!alu_imm(digit, bytes, c, dr)) {
                                mov_imm(RCX, c);
                                alu_rr(op32, op8, dr, RCX, bytes);
                            }
                        } else if (rreg >= 0) {
                            alu_rr(op32, op8, dr, rreg, bytes);
                        } else {
                            auto rit = slotIdx.find(R);
                            if (rit != slotIdx.end() && foldedAlloca(R) == nullptr) {
                                alu_rm(digit, dr, slotDispFor(rit->second), bytes);
                            } else {
                                if (!emitOperandTo(R, RCX, bits, false)) return;
                                alu_rr(op32, op8, dr, RCX, bytes);
                            }
                        }
                        canonicalize_reg(dr, bits);
                        return;
                    }
                }
                uint64_t imm = 0;
                if (R->getType()->isIntegerTy() && isa<Constant>(R) && constToInt(R, &imm)) {
                    if (!emitValue(L)) return;
                    if (bits == 1) {
                        if (digit == 4 || digit == 6) {
                            if (!alu_imm(digit, 1, imm & 1)) { fail("alu imm i1"); return; }
                        } else {
                            mov_imm(RCX, imm & 1);
                            alu_rcx(op32, 0x00, 1);
                        }
                    } else if (!alu_imm(digit, bytes, imm)) {
                        mov_imm(RCX, imm);
                        alu_rcx(op32, op8, bytes);
                    }
                    break;
                }
                if (!emitPair(L, R, bits, false)) return;
                alu_rcx(op32, op8, bytes);
                break;
            }
            case Instruction::Mul: {
                if (!emitPair(L, R, bits, false)) return;
                imul_rcx(bytes);
                break;
            }
            case Instruction::Shl: case Instruction::LShr: case Instruction::AShr: {
                const int sop = op == Instruction::Shl ? 4 : (op == Instruction::LShr ? 5 : 7);
                const int lslot = operandReusable(L) ? cacheSlotIndex(L) : -1;
                if (lslot >= 0) {
                    const int lcr = cache[lslot].reg;
                    bool done = false;
                    uint64_t imm = 0;
                    if (isa<Constant>(R) && constToInt(R, &imm) && (imm & 0xff) == imm) {
                        shift_imm_reg(sop, bytes, lcr, static_cast<uint8_t>(imm));
                        done = true;
                    } else {
                        const int rslot = cacheSlotIndex(R);
                        if (rslot >= 0) {
                            mov_rr64(RCX, cache[rslot].reg);
                            shift_cl_reg(sop, bytes, lcr);
                            done = true;
                        } else if (!isa<Constant>(R)) {
                            auto rit = slotIdx.find(R);
                            if (rit != slotIdx.end() && foldedAlloca(R) == nullptr) {
                                load_slot_reg(RCX, slotDispFor(rit->second));
                                shift_cl_reg(sop, bytes, lcr);
                                done = true;
                            }
                        }
                    }
                    if (done) {
                        canonicalize_reg(lcr, bits);
                        if (renameCache(lslot, &I)) return;
                        mov_rr64(RAX, lcr);
                        break;
                    }
                }
                /* Direct-write shift into the result register. */
                {
                    uint64_t c = 0;
                    const bool rconst = isa<Constant>(R) && constToInt(R, &c);
                    if (simpleValue(L, bits, false) &&
                        (rconst || simpleValue(R, 64, false)) &&
                        (!rconst || (c & 0xff) == c)) {
                        int lreg = cachedReg(L);
                        if (lreg < 0) {
                            if (const AllocaInst *FA = foldedAlloca(L)) lreg = cachedRegAlloca(FA);
                        }
                        int rreg = cachedReg(R);
                        if (rreg < 0) {
                            if (const AllocaInst *FA = foldedAlloca(R)) rreg = cachedRegAlloca(FA);
                        }
                        const int ds = beginCacheResultAvoid(&I, lreg, rreg);
                        if (ds >= 0) {
                            const int dr = cache[ds].reg;
                            if (!emitOperandTo(L, dr, bits, false)) return;
                            if (rconst) {
                                shift_imm_reg(sop, bytes, dr, static_cast<uint8_t>(c));
                            } else {
                                if (!emitOperandTo(R, RCX, bits, false)) return;
                                shift_cl_reg(sop, bytes, dr);
                            }
                            canonicalize_reg(dr, bits);
                            return;
                        }
                    }
                }
                uint64_t imm = 0;
                if (isa<Constant>(R) && constToInt(R, &imm) && bytes != 1 &&
                    (imm & 0xff) == imm) {
                    if (!emitValue(L)) return;
                    shift_rax_imm8(sop, bytes, static_cast<uint8_t>(imm));
                    break;
                }
                if (!emitPair(L, R, bits, false)) return;
                shift_rcx(sop, bytes);
                break;
            }
            case Instruction::UDiv: case Instruction::URem: {
                if (!emitPair(L, R, bits, false)) return;
                b8(0x31); b8(0xD2); /* xor edx, edx */
                b8(0x48); b8(0xF7); b8(0xF1); /* div rcx */
                if (op == Instruction::URem) { b8(0x48); b8(0x89); b8(0xD0); } /* mov rax, rdx */
                break;
            }
            case Instruction::SDiv: case Instruction::SRem: {
                if (!emitPair(L, R, bits, true)) return;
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

    /* Emit only the comparison for an icmp, leaving the flags set for a
     * following setcc or jcc.  When the LHS cache slot is rewritten in place
     * its index is returned through fastSlot so emitICmp can reuse it. */
    bool emitICmpCompare(ICmpInst &I, int &cc, int *fastSlot)
    {
        if (fastSlot != nullptr) *fastSlot = -1;
        Type *T = I.getOperand(0)->getType();
        const int bits = tyBits(T);
        if (bits == 0) { fail("icmp type"); return false; }
        const ICmpInst::Predicate p = I.getPredicate();
        const bool sign = ICmpInst::isSigned(p);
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
            default: fail("icmp predicate: " + describe(&I)); return false;
        }
        if (bits > 1) {
            const Value *L = resolveAlias(I.getOperand(0)), *R = resolveAlias(I.getOperand(1));
            const int lslot = operandReusable(L) ? cacheSlotIndex(L) : -1;
            if (lslot >= 0) {
                const int lcr = cache[lslot].reg;
                uint64_t c = 0;
                if (isa<Constant>(R) && constToInt(R, &c)) {
                    uint64_t cv;
                    if (sign) {
                        cv = (bits == 64)
                                 ? c
                                 : static_cast<uint64_t>(static_cast<int64_t>(c << (64 - bits)) >>
                                                         (64 - bits));
                    } else {
                        cv = c;
                        if (bits < 64) cv &= (1ULL << bits) - 1ULL;
                    }
                    const int64_t sv = static_cast<int64_t>(cv);
                    if (sv >= INT32_MIN && sv <= INT32_MAX) {
                        int cr = lcr;
                        if (sign && bits < 64) {
                            mov_rr64(RAX, lcr);
                            sign_ext_reg_bits(RAX, bits);
                            cr = RAX;
                        }
                        alu_imm(7, 8, cv, cr);
                        if (fastSlot != nullptr) *fastSlot = lslot;
                        return true;
                    }
                }
                if (simpleValue(R, bits, sign)) {
                    int cr = lcr;
                    if (sign && bits < 64) {
                        mov_rr64(RAX, lcr);
                        sign_ext_reg_bits(RAX, bits);
                        cr = RAX;
                    }
                    if (!emitOperandTo(R, RCX, bits, sign)) return false;
                    cmp_rr(cr, RCX);
                    if (fastSlot != nullptr) *fastSlot = lslot;
                    return true;
                }
            }
            uint64_t c = 0;
            const Value *C1 = resolveAlias(I.getOperand(1));
            if (isa<Constant>(C1) && constToInt(C1, &c)) {
                uint64_t cv;
                if (sign) {
                    cv = (bits == 64) ? c
                                      : static_cast<uint64_t>(static_cast<int64_t>(c << (64 - bits)) >>
                                                              (64 - bits));
                } else {
                    cv = c;
                    if (bits < 64) cv &= (1ULL << bits) - 1ULL;
                }
                const int64_t sv = static_cast<int64_t>(cv);
                if (sv >= INT32_MIN && sv <= INT32_MAX) {
                    if (sign) {
                        if (!emitSigned(I.getOperand(0), bits)) return false;
                    } else if (!emitValue(I.getOperand(0))) return false;
                    alu_imm(7, 8, cv); /* cmp rax, imm32 */
                    return true;
                }
            }
        }
        if (!emitPair(I.getOperand(0), I.getOperand(1), bits, sign)) return false;
        b8(0x48); b8(0x39); b8(0xC8); /* cmp rax, rcx */
        return true;
    }

    void emitICmp(ICmpInst &I)
    {
        int cc = 4;
        int fastSlot = -1;
        if (!emitICmpCompare(I, cc, &fastSlot)) return;
        if (fastSlot >= 0) {
            const int lcr = cache[fastSlot].reg;
            setcc_reg(lcr, cc);
            canonicalize_reg(lcr, 1);
            if (renameCache(fastSlot, &I)) return;
            mov_rr64(RAX, lcr);
            store_slot_reg(slotDisp(&I), RAX);
            return;
        }
        const int ds = beginCacheResult(&I);
        if (ds >= 0) {
            const int dr = cache[ds].reg;
            setcc_reg(dr, cc);
            canonicalize_reg(dr, 1);
            return;
        }
        setcc_al(cc);
        movzx_eax_al();
        storeSlot(&I);
    }

    void emitSelect(SelectInst &S)
    {
        Type *Ty = S.getType();
        const int bits = tyBits(Ty);
        if (bits != 0 && simpleValue(S.getTrueValue(), bits, false) &&
            simpleValue(S.getFalseValue(), bits, false)) {
            int cmovcc = 5; /* cmovne: ZF from test */
            bool fusedCmp = false;
            int fastSlot = -1;
            if (const Instruction *CI = dyn_cast<Instruction>(resolveAlias(S.getCondition()))) {
                if (isa<ICmpInst>(CI) && fusedSelectCmp.find(CI) != fusedSelectCmp.end()) {
                    int cc = 4;
                    if (!emitICmpCompare(const_cast<ICmpInst &>(*cast<ICmpInst>(CI)), cc,
                                         &fastSlot))
                        return;
                    cmovcc = cc;
                    fusedCmp = true;
                }
            }
            if (!fusedCmp) {
                const int cslot = cacheSlotIndex(S.getCondition());
                if (cslot >= 0) {
                    test_reg(cache[cslot].reg);
                } else {
                    if (!emitValue(S.getCondition())) return;
                    test_rax();
                }
            }
            const int ds = beginCacheResultAvoid(&S, -1, -1);
            if (ds < 0) { fail("select cache slot"); return; }
            const int dr = cache[ds].reg;
            if (!emitOperandTo(S.getFalseValue(), dr, bits, false)) return;
            if (!emitOperandTo(S.getTrueValue(), RCX, bits, false)) return;
            cmov_reg_reg(cmovcc, dr, RCX); /* mov/load do not touch flags */
            canonicalize_reg(dr, bits);
            return;
        }
        if (!emitValue(S.getCondition())) return;
        test_rax();
        const size_t j_else = jcc(4); /* je */
        if (!emitValue(S.getTrueValue())) return;
        canonicalize(Ty);
        storeSlot(&S);
        const size_t j_end = jmp_rel();
        patch32(j_else, code.size());
        if (!emitValue(S.getFalseValue())) return;
        canonicalize(Ty);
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

    /* A block ending in a fall-through to the physically next block that has
       no other predecessor enters it with exactly the cache state left behind,
       so the register cache can stay live across the boundary. */
    bool persistsInto(BasicBlock *from, BasicBlock *to) const
    {
        return to != nullptr && to == nextBlock && to->getSinglePredecessor() == from;
    }
    void emitBranch(BranchInst &B)
    {
        if (B.isUnconditional()) {
            BasicBlock *T = B.getSuccessor(0);
            if (persistsInto(B.getParent(), T)) flushCacheBlockEndKeep();
            else flushCacheBlockEnd();
            emitEdgeCopies(B.getParent(), T);
            if (T != nextBlock) fixupJmp(T);
            return;
        }
        BasicBlock *T = B.getSuccessor(0);
        BasicBlock *Fb = B.getSuccessor(1);
        const Value *C = B.getCondition();
        int cc = 4;
        bool fused = false;
        int fastSlot = -1;
        const Instruction *CI = dyn_cast<Instruction>(resolveAlias(C));
        auto fit = CI != nullptr ? fusedBranchCmp.find(CI) : fusedBranchCmp.end();
        if (fit != fusedBranchCmp.end()) {
            if (!emitICmpCompare(const_cast<ICmpInst &>(*cast<ICmpInst>(CI)), cc, &fastSlot)) return;
            fused = true;
        } else {
            const int cslot = cacheSlotIndex(C);
            if (cslot >= 0) {
                test_reg(cache[cslot].reg);
            } else {
                if (!emitValue(C)) return;
                test_rax();
            }
            cc = 4; /* je when the i1 condition is false */
        }
        const bool tnext = (T == nextBlock);
        const bool fnext = (Fb == nextBlock);
        const bool keepT = persistsInto(B.getParent(), T) && T != Fb;
        const bool keepF = persistsInto(B.getParent(), Fb) && T != Fb;
        if (T == Fb) {
            if (persistsInto(B.getParent(), T)) flushCacheBlockEndKeep();
            else flushCacheBlockEnd();
            emitEdgeCopies(B.getParent(), T);
            if (T != nextBlock) fixupJmp(T);
            return;
        }
        if (keepT || keepF) flushCacheBlockEndKeep();
        else flushCacheBlockEnd();
        if (tnext) {
            /* Fall through on the true edge; false edge goes to a cold stub. */
            const size_t jpos = jcc(fused ? (cc ^ 1) : 4);
            emitEdgeCopies(B.getParent(), T);
            coldEdges.push_back({B.getParent(), Fb, jpos});
            return;
        }
        if (fnext) {
            /* Fall through on the false edge; true edge goes to a cold stub. */
            const size_t jpos = jcc(fused ? cc : 5);
            emitEdgeCopies(B.getParent(), Fb);
            coldEdges.push_back({B.getParent(), T, jpos});
            return;
        }
        const size_t j_else = jcc(fused ? (cc ^ 1) : 4); /* jump when false */
        emitEdgeCopies(B.getParent(), T);
        fixupJmp(T);
        patch32(j_else, code.size());
        emitEdgeCopies(B.getParent(), Fb);
        fixupJmp(Fb);
    }

    void emitSwitch(SwitchInst &S)
    {
        BasicBlock *from = S.getParent();
        if (!emitValue(S.getCondition())) return;
        flushCacheBlockEnd();
        std::vector<size_t> patches;
        std::vector<BasicBlock *> dests;
        for (auto &c : S.cases()) {
            const APInt &v = c.getCaseValue()->getValue();
            mov_imm(RCX, v.getZExtValue());
            alu_rcx(0x39, 0x38, 8); /* cmp rax, rcx */
            patches.push_back(jcc(4)); /* je */
            dests.push_back(c.getCaseSuccessor());
        }
        emitEdgeCopies(from, S.getDefaultDest());
        fixupJmp(S.getDefaultDest());
        for (size_t i = 0; i < patches.size(); i++) {
            patch32(patches[i], code.size());
            BasicBlock *d = dests[i];
            emitEdgeCopies(from, d);
            fixupJmp(d);
        }
    }

    void emitRet(ReturnInst &R)
    {
        if (Value *rv = R.getReturnValue()) {
            if (tyBits(rv->getType()) == 0) { fail("ret type"); return; }
            if (!emitValue(rv)) return;
            canonicalize(rv->getType());
        }
        clearCache();
        epilogue();
    }

    void emitInst(Instruction &I)
    {
        if (failed) return;
        if (aliasOf.find(&I) != aliasOf.end()) return;
        if (fusedBranchCmp.find(&I) != fusedBranchCmp.end()) return;
        if (fusedSelectCmp.find(&I) != fusedSelectCmp.end()) return;
        if (I.use_empty()) {
            if (isa<ICmpInst>(&I) || isa<SelectInst>(&I) || isa<CastInst>(&I)) return;
            if (auto *B = dyn_cast<BinaryOperator>(&I)) {
                const unsigned bo = B->getOpcode();
                if (bo != Instruction::SDiv && bo != Instruction::UDiv &&
                    bo != Instruction::SRem && bo != Instruction::URem)
                    return;
            }
        }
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
            case Instruction::Switch:
                emitSwitch(cast<SwitchInst>(I));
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
                auto it = allocaInfo.find(cast<AllocaInst>(&I));
                if (it == allocaInfo.end()) { fail("alloca missing"); return; }
                if (it->second.cacheable) return;
                lea_rax_rbp(it->second.disp);
                storeSlot(&I);
                return;
            }
            case Instruction::Load:
                if (auto *L = dyn_cast<LoadInst>(&I)) {
                    auto fit = fusedLoadAlloca.find(L);
                    if (fit != fusedLoadAlloca.end()) {
                        emitFusedLoad(*L, fit->second);
                        return;
                    }
                    if (foldedAlloca(L) != nullptr) return;
                }
                emitLoad(cast<LoadInst>(I));
                return;
            case Instruction::Store:
                if (fusedSkip.find(&I) != fusedSkip.end()) return;
                emitStore(cast<StoreInst>(I));
                return;
            case Instruction::Fence:
                mfence();
                return;
            case Instruction::GetElementPtr: {
                auto *G = cast<GetElementPtrInst>(&I);
                if (cpuGepOff.find(G) != cpuGepOff.end()) return;
                if (foldedGep.find(G) != foldedGep.end()) return;
                emitGEP(*G);
                return;
            }
            case Instruction::Call:
                emitCall(cast<CallInst>(I));
                return;
            default:
                fail("unsupported opcode " + std::to_string(I.getOpcode()) + ": " + describe(&I));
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
        b8(0x48); b8(0x81); b8(0xEC); b32(static_cast<uint32_t>(frame + 8)); /* sub rsp, frame+8 */
        push_reg(RBX);
        push_reg(R12);
        push_reg(R13);
        push_reg(R14);
        push_reg(R15);
        if (pinnedArg != nullptr) mov_rr64(R15, RDI);
        static const int argReg[6] = {RDI, RSI, RDX, RCX, R8, R9};
        unsigned ai = 0;
        for (Argument &A : F->args()) {
            store_slot_reg(slotDisp(&A), argReg[ai]);
            ai++;
        }
        for (size_t bi = 0; bi < blocks.size(); bi++) {
            bbStart[bi] = code.size();
            nextBlock = (bi + 1 < blocks.size()) ? blocks[bi + 1] : nullptr;
            for (Instruction &I : *blocks[bi]) {
                ++curSeq;
                emitInst(I);
                if (failed) return false;
            }
        }
        epilogue(); /* fallthrough guard */
        for (const ColdEdge &ce : coldEdges) {
            patch32(ce.patch, code.size());
            clearCache();
            emitEdgeCopies(ce.from, ce.to);
            fixupJmp(ce.to);
        }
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
                  void **code, std::string *error, const char **unsupported_reason,
                  size_t *code_size)
{
    if (entry == nullptr || entry->isDeclaration()) {
        if (unsupported_reason) *unsupported_reason = "no entry";
        return false;
    }
    if (entry->getParent() != &module) {
        if (unsupported_reason) *unsupported_reason = "entry module mismatch";
        return false;
    }
    if (const char *dump = std::getenv("XLT_MINIJIT_DUMP_IR")) {
        static std::mutex dump_mu;
        static FILE *dump_fp = nullptr;
        static uint64_t dump_seq = 0;
        std::string ir;
        {
            llvm::raw_string_ostream os(ir);
            module.print(os, nullptr);
        }
        std::lock_guard<std::mutex> lk(dump_mu);
        if (dump_fp == nullptr) dump_fp = std::fopen(dump, "w");
        if (dump_fp != nullptr) {
            std::fprintf(dump_fp, "MINI8MOD %llu\n%s\nMINI8END\n",
                         (unsigned long long)dump_seq++, ir.c_str());
            std::fflush(dump_fp);
        }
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
    if (code_size != nullptr) *code_size = mc.code.size();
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
