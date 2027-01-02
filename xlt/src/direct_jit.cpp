// SPDX-License-Identifier: MIT
/* direct_jit.cpp — direct AArch64 -> x86-64 Tier-1 emitter.
 *
 * The emitter decodes a single-page region of guest instructions and writes x86-64 machine code
 * directly, without building LLVM IR.  Supported scalar integer instructions, direct branches and
 * loads/stores are emitted inline; an instruction the emitter does not implement terminates the
 * region so the dispatcher hands that PC to the existing lift+mini/LLVM path.  The generated
 * function uses the same BlockFn ABI and SoftTLB layout as lifted blocks and can be mixed with
 * them through the chain slots.
 */
#include "direct_jit.h"

#include "decode.h"
#include "hwmmu/hwmmu_abi.h"
#include "hwmmu/kvm_vm.h"
#include "libxlt.h"
#include "lift.h"
#include "p2.h"
#include "vec.h"
#include "xlt.h"
#include "xlt_insn.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace xlt {

struct HwDbgMark {
    uint64_t off;
    uint64_t pc;
    uint64_t block_off;
    uint64_t block_pc;
};
namespace {
std::mutex g_hwdbg_mu;
std::vector<HwDbgMark> g_hwdbg_marks;
}

namespace {

enum Reg : int {
    RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7,
    R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15
};

/* A1: fixed [RSP + disp8] frame layout — [RSP+0..31] reserved for outgoing stack args
 * (xlt_lse_atomic_casp, xlt_vec_ld/st_struct); [RSP+32..120] hold local slots (all disp8).
 * Frees RBP, R12, and R13 as callee-saved RegCache registers in MMU-on mode. */
constexpr int64_t SLOT_WB = 32;
constexpr int64_t SLOT_SLOW = 40;
constexpr int64_t SLOT_LOOP = 48;
constexpr int64_t SLOT_ADDR = 56;
constexpr int64_t SLOT_TMP = 64;
constexpr int64_t SLOT_INV_A = 72;
constexpr int64_t SLOT_INV_V = 80;
constexpr int64_t SLOT_FPCR = 88;
constexpr int64_t SLOT_DYN = 96;
constexpr int64_t SLOT_MISS_KIND = 104;
constexpr int64_t SLOT_EP_LO = 112;
constexpr int64_t SLOT_EP_HI = 120;
constexpr int kFrameSize = 136;

constexpr uint64_t kCpuSpOff = 248;
constexpr uint64_t kCpuPcOff = 256;
constexpr uint64_t kCpuNzcvOff = 264;
constexpr uint64_t kCpuVecOff = 280;
constexpr uint64_t kTlbEpochOff = 786432;
constexpr uint64_t kTlbAsidLoOff = 786480;
constexpr uint64_t kTlbAsidHiOff = 786488;
constexpr uint64_t kTlbEpochHiOff = offsetof(JitTlbState, tlb_epoch_hi);
constexpr uint64_t kTlbEpochEl0Off = offsetof(JitTlbState, tlb_epoch_el0);
constexpr uint64_t kTlbEpochEl0HiOff = offsetof(JitTlbState, tlb_epoch_el0_hi);
constexpr uint64_t kTlbActiveSpSlotOff = offsetof(JitTlbState, active_sp_slot);
constexpr uint64_t kTlbChainStateOff = offsetof(JitTlbState, chain_state);
constexpr uint64_t kTlbExclMaskPtrOff = offsetof(JitTlbState, excl_line_mask_ptr);
constexpr uint64_t kTlbCachedFpcrOff = offsetof(JitTlbState, cached_fpcr);
constexpr uint64_t kTlbTableStride = sizeof(JitTlbEntry) * kSoftTlbEntries;
constexpr uint64_t kTlbEntryAddendOff = 16;
constexpr uint64_t kTlbEntryGenOff = 24;

/* ---------------------------------------------------------------- x86-64 assembler */

class X64 {
public:
    std::vector<uint8_t> buf;
    std::vector<uint8_t> cold_buf;
    bool emitting_cold = false;
    struct LabelInfo {
        int off = -1;
        bool is_cold = false;
        uintptr_t abs_target = 0;
    };
    std::vector<LabelInfo> labs;
    struct Fix {
        int pos;
        int lab;
        bool in_cold;
    };
    std::vector<Fix> fix;

    void setCold(bool c) { emitting_cold = c; }
    size_t cur_pos() const { return emitting_cold ? cold_buf.size() : buf.size(); }

    int label()
    {
        labs.push_back(LabelInfo{});
        return static_cast<int>(labs.size()) - 1;
    }
    int ext_label(uintptr_t addr)
    {
        labs.push_back(LabelInfo{0, false, addr});
        return static_cast<int>(labs.size()) - 1;
    }
    void bind(int id)
    {
        labs[static_cast<size_t>(id)] = LabelInfo{static_cast<int>(cur_pos()), emitting_cold, 0};
    }
    void bind_external(int id, uintptr_t addr)
    {
        labs[static_cast<size_t>(id)] = LabelInfo{0, false, addr};
    }

    void u8(uint8_t v)
    {
        if (emitting_cold) cold_buf.push_back(v);
        else buf.push_back(v);
    }
    void u32(uint32_t v)
    {
        auto &b = emitting_cold ? cold_buf : buf;
        b.push_back(static_cast<uint8_t>(v));
        b.push_back(static_cast<uint8_t>(v >> 8));
        b.push_back(static_cast<uint8_t>(v >> 16));
        b.push_back(static_cast<uint8_t>(v >> 24));
    }
    void u64(uint64_t v)
    {
        u32(static_cast<uint32_t>(v));
        u32(static_cast<uint32_t>(v >> 32));
    }
    void rex2(bool q, int reg, int base)
    {
        if (q || reg >= 8 || base >= 8) {
            uint8_t r = 0x40;
            if (q) r |= 8;
            if (reg >= 8) r |= 4;
            if (base >= 8) r |= 1;
            u8(r);
        }
    }
    void modrm_rr(int reg, int rm)
    {
        u8(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
    }
    void modrm_mem(int reg, int base, int64_t disp)
    {
        const int b = base & 7;
        const bool sib = (b == 4);
        int mod;
        if (disp == 0 && b != 5) mod = 0;
        else if (disp >= -128 && disp <= 127) mod = 1;
        else mod = 2;
        u8(static_cast<uint8_t>((mod << 6) | ((reg & 7) << 3) | (sib ? 4 : b)));
        if (sib) u8(0x24);
        if (mod == 1) u8(static_cast<uint8_t>(static_cast<int8_t>(disp)));
        else if (mod == 2) u32(static_cast<uint32_t>(static_cast<int32_t>(disp)));
    }

    void mov_rr(bool q, int dst, int src)
    {
        rex2(q, src, dst);
        u8(0x89);
        modrm_rr(src, dst);
    }
    void mov_ri(bool q, int dst, uint64_t imm)
    {
        if (q) {
            u8(static_cast<uint8_t>(0x48 | (dst >= 8 ? 1 : 0)));
            u8(static_cast<uint8_t>(0xB8 + (dst & 7)));
            u64(imm);
        } else {
            if (dst >= 8) u8(0x41);
            u8(static_cast<uint8_t>(0xB8 + (dst & 7)));
            u32(static_cast<uint32_t>(imm));
        }
    }
    void mov_rmem(bool q, int dst, int base, int64_t disp)
    {
        rex2(q, dst, base);
        u8(0x8B);
        modrm_mem(dst, base, disp);
    }
    void mov_mreg(bool q, int base, int64_t disp, int src)
    {
        rex2(q, src, base);
        u8(0x89);
        modrm_mem(src, base, disp);
    }
    void store_mreg(unsigned size, int base, int64_t disp, int src)
    {
        if (size == 2) u8(0x66);
        const bool q = (size == 8);
        const bool r = src >= 8;
        const bool b = base >= 8;
        if (q || r || b || (size == 1 && (src & 7) >= 4)) {
            uint8_t rex = 0x40;
            if (q) rex |= 8;
            if (r) rex |= 4;
            if (b) rex |= 1;
            u8(rex);
        }
        u8(size == 1 ? 0x88 : 0x89);
        modrm_mem(src, base, disp);
    }

    void movzx8_mem(int dst, int base, int64_t disp)
    {
        rex2(false, dst, base);
        u8(0x0F);
        u8(0xB6);
        modrm_mem(dst, base, disp);
    }
    void movzx16_mem(int dst, int base, int64_t disp)
    {
        rex2(false, dst, base);
        u8(0x0F);
        u8(0xB7);
        modrm_mem(dst, base, disp);
    }
    void movsx8_mem64(int dst, int base, int64_t disp)
    {
        rex2(true, dst, base);
        u8(0x0F);
        u8(0xBE);
        modrm_mem(dst, base, disp);
    }
    void movsx16_mem64(int dst, int base, int64_t disp)
    {
        rex2(true, dst, base);
        u8(0x0F);
        u8(0xBF);
        modrm_mem(dst, base, disp);
    }
    void movsxd_mem64(int dst, int base, int64_t disp)
    {
        rex2(true, dst, base);
        u8(0x63);
        modrm_mem(dst, base, disp);
    }
    void movsxd64_r32(int dst, int src)
    {
        rex2(true, dst, src);
        u8(0x63);
        modrm_rr(dst, src);
    }
    void movzx8_r32(int dst, int src)
    {
        if (dst >= 8 || src >= 8 || (src & 7) >= 4) {
            uint8_t rex = 0x40;
            if (dst >= 8) rex |= 4;
            if (src >= 8) rex |= 1;
            u8(rex);
        }
        u8(0x0F);
        u8(0xB6);
        modrm_rr(dst, src);
    }
    void lea(int dst, int base, int64_t disp)
    {
        rex2(true, dst, base);
        u8(0x8D);
        modrm_mem(dst, base, disp);
    }
    /* op: 0=add 1=or 2=adc 3=sbb 4=and 5=sub 6=xor 7=cmp */
    void alu_rr(uint8_t op, bool q, int dst, int src)
    {
        rex2(q, src, dst);
        u8(static_cast<uint8_t>(0x01 + (op << 3)));
        modrm_rr(src, dst);
    }
    void alu_ri(uint8_t op, bool q, int dst, int32_t imm)
    {
        rex2(q, 0, dst);
        u8(0x81);
        modrm_rr(op, dst);
        u32(static_cast<uint32_t>(imm));
    }
    void alu_rmem_imm8(uint8_t op, bool q, int base, int64_t disp, int8_t imm)
    {
        rex2(q, 0, base);
        u8(0x83);
        modrm_mem(op, base, disp);
        u8(static_cast<uint8_t>(imm));
    }
    void alu_rmem_imm32(uint8_t op, bool q, int base, int64_t disp, int32_t imm)
    {
        rex2(q, 0, base);
        u8(0x81);
        modrm_mem(op, base, disp);
        u32(static_cast<uint32_t>(imm));
    }
    void test_rr(bool q, int a, int b)
    {
        rex2(q, b, a);
        u8(0x85);
        modrm_rr(b, a);
    }
    /* ext: 1=ror 4=shl 5=shr 7=sar */
    void shift_ri(uint8_t ext, bool q, int reg, uint8_t amt)
    {
        rex2(q, 0, reg);
        u8(0xC1);
        modrm_rr(ext, reg);
        u8(amt);
    }
    void shift_cl(uint8_t ext, bool q, int reg)
    {
        rex2(q, 0, reg);
        u8(0xD3);
        modrm_rr(ext, reg);
    }
    void setcc(uint8_t cc, int dst)
    {
        if (dst >= 4) u8(static_cast<uint8_t>(0x40 | (dst >= 8 ? 1 : 0)));
        u8(0x0F);
        u8(static_cast<uint8_t>(0x90 + cc));
        modrm_rr(0, dst);
    }
    void cmovcc(bool q, uint8_t cc, int dst, int src)
    {
        rex2(q, dst, src);
        u8(0x0F);
        u8(static_cast<uint8_t>(0x40 + cc));
        modrm_rr(dst, src);
    }
    void cmovcc_mem(bool q, uint8_t cc, int dst, int base, int64_t disp)
    {
        rex2(q, dst, base);
        u8(0x0F);
        u8(static_cast<uint8_t>(0x40 + cc));
        modrm_mem(dst, base, disp);
    }
    void bt_ri(bool q, int reg, uint8_t bit)
    {
        rex2(q, 0, reg);
        u8(0x0F);
        u8(0xBA);
        modrm_rr(4, reg);
        u8(bit);
    }
    void bt_rr(bool q, int reg, int bitreg)
    {
        rex2(q, bitreg, reg);
        u8(0x0F);
        u8(0xA3);
        modrm_rr(bitreg, reg);
    }
    void bswap(bool q, int reg)
    {
        rex2(q, 0, reg);
        u8(0x0F);
        u8(static_cast<uint8_t>(0xC8 + (reg & 7)));
    }
    void bsr(bool q, int dst, int src)
    {
        rex2(q, dst, src);
        u8(0x0F);
        u8(0xBD);
        modrm_rr(dst, src);
    }
    void imul_rr(bool q, int dst, int src)
    {
        rex2(q, dst, src);
        u8(0x0F);
        u8(0xAF);
        modrm_rr(dst, src);
    }
    void mul1(bool q, int src) { group_f7(4, q, src); }
    void imul1(bool q, int src) { group_f7(5, q, src); }
    void div1(bool q, int src) { group_f7(6, q, src); }
    void idiv1(bool q, int src) { group_f7(7, q, src); }
    void not_r(bool q, int reg) { group_f7(2, q, reg); }
    void neg_r(bool q, int reg) { group_f7(3, q, reg); }
    void group_f7(uint8_t ext, bool q, int reg)
    {
        rex2(q, 0, reg);
        u8(0xF7);
        modrm_rr(ext, reg);
    }
    void shrd(bool q, int dst, int src, uint8_t amt)
    {
        rex2(q, src, dst);
        u8(0x0F);
        u8(0xAC);
        modrm_rr(src, dst);
        u8(amt);
    }
    void cdq() { u8(0x99); }
    void cqo()
    {
        u8(0x48);
        u8(0x99);
    }
    void cmc() { u8(0xF5); }
    void mfence()
    {
        u8(0x0F);
        u8(0xAE);
        u8(0xF0);
    }
    void push_r(int r)
    {
        if (r >= 8) u8(0x41);
        u8(static_cast<uint8_t>(0x50 + (r & 7)));
    }
    void pop_r(int r)
    {
        if (r >= 8) u8(0x41);
        u8(static_cast<uint8_t>(0x58 + (r & 7)));
    }
    void call_reg(int r)
    {
        if (r >= 8) u8(0x41);
        u8(0xFF);
        modrm_rr(2, r);
    }
    void jmp_reg(int r)
    {
        if (r >= 8) u8(0x41);
        u8(0xFF);
        modrm_rr(4, r);
    }
    void ret() { u8(0xC3); }
    void clc() { u8(0xF8); }
    void stc() { u8(0xF9); }
    void int80()
    {
        u8(0xCD);
        u8(0x80);
    }
    void emit_atomic_rmw(bool lock_pfx, unsigned size, uint8_t op8, uint8_t opw, bool two_byte,
                         int base, int reg)
    {
        if (lock_pfx) u8(0xF0);
        if (size == 2) u8(0x66);
        uint8_t rex = 0x40;
        if (size == 8) rex |= 8;
        if (reg >= 8) rex |= 4;
        if (base >= 8) rex |= 1;
        if (rex != 0x40 || (size == 1 && reg >= 4)) u8(rex);
        if (two_byte) u8(0x0F);
        u8(size == 1 ? op8 : opw);
        modrm_mem(reg, base, 0);
    }
    void lock_xadd(unsigned size, int base, int reg)
    {
        emit_atomic_rmw(true, size, 0xC0, 0xC1, true, base, reg);
    }
    void xchg_mem(unsigned size, int base, int reg)
    {
        emit_atomic_rmw(false, size, 0x86, 0x87, false, base, reg);
    }
    void lock_cmpxchg(unsigned size, int base, int reg)
    {
        emit_atomic_rmw(true, size, 0xB0, 0xB1, true, base, reg);
    }
    void lock_cmpxchg16b(int base)
    {
        u8(0xF0);
        u8(static_cast<uint8_t>(0x48 | (base >= 8 ? 1 : 0)));
        u8(0x0F);
        u8(0xC7);
        modrm_mem(1, base, 0);
    }

    void test_mem_imm32(int base, int64_t disp, uint32_t imm)
    {
        if (base >= 8) u8(0x41);
        u8(0xF7);
        modrm_mem(0, base, disp);
        u32(imm);
    }

    void sse_rmem(uint8_t pfx, uint8_t op, int xmm, int base, int64_t disp)
    {
        if (pfx != 0) u8(pfx);
        if (xmm >= 8 || base >= 8) {
            uint8_t rex = 0x40;
            if (xmm >= 8) rex |= 4;
            if (base >= 8) rex |= 1;
            u8(rex);
        }
        u8(0x0F);
        u8(op);
        modrm_mem(xmm, base, disp);
    }
    void sse_rr(uint8_t pfx, uint8_t op, int dst_xmm, int src_xmm)
    {
        if (pfx != 0) u8(pfx);
        if (dst_xmm >= 8 || src_xmm >= 8) {
            uint8_t rex = 0x40;
            if (dst_xmm >= 8) rex |= 4;
            if (src_xmm >= 8) rex |= 1;
            u8(rex);
        }
        u8(0x0F);
        u8(op);
        modrm_rr(dst_xmm, src_xmm);
    }
    /* SSE2 immediate shift: 66 0F 71/72/73 /ext ib (ext 2=right,4=arith right,6=left). */
    void sse_shift_imm(uint8_t opcode, uint8_t ext, int xmm, uint8_t imm)
    {
        u8(0x66);
        if (xmm >= 8) u8(0x41);
        u8(0x0F);
        u8(opcode);
        modrm_rr(ext, xmm);
        u8(imm);
    }
    /* SSSE3 palignr dst_xmm, src_xmm, imm8 (66 0F 3A 0F /r ib) */
    void sse_palignr(int dst_xmm, int src_xmm, uint8_t imm8)
    {
        u8(0x66);
        if (dst_xmm >= 8 || src_xmm >= 8) {
            uint8_t rex = 0x40;
            if (dst_xmm >= 8) rex |= 4;
            if (src_xmm >= 8) rex |= 1;
            u8(rex);
        }
        u8(0x0F);
        u8(0x3A);
        u8(0x0F);
        modrm_rr(dst_xmm, src_xmm);
        u8(imm8);
    }

    void jcc(uint8_t cc, int lab)
    {
        u8(0x0F);
        u8(static_cast<uint8_t>(0x80 + cc));
        const int pos = static_cast<int>(cur_pos());
        u32(0);
        fix.push_back({pos, lab, emitting_cold});
    }
    void jmp(int lab)
    {
        u8(0xE9);
        const int pos = static_cast<int>(cur_pos());
        u32(0);
        fix.push_back({pos, lab, emitting_cold});
    }
    void call_lab(int lab)
    {
        u8(0xE8);
        const int pos = static_cast<int>(cur_pos());
        u32(0);
        fix.push_back({pos, lab, emitting_cold});
    }
    void lea_rip_lab(int reg, int lab)
    {
        rex2(true, reg, 0);
        u8(0x8D);
        u8(static_cast<uint8_t>(0x05 | ((reg & 7) << 3)));
        const int pos = static_cast<int>(cur_pos());
        u32(0);
        fix.push_back({pos, lab, emitting_cold});
    }
    bool finalizeDual(uintptr_t hot_base, uintptr_t cold_base)
    {
        for (const auto &f : fix) {
            if (f.lab < 0 || f.lab >= static_cast<int>(labs.size()))
                return false;
            const LabelInfo &li = labs[static_cast<size_t>(f.lab)];
            if (li.abs_target == 0 && li.off < 0)
                return false;
            const uintptr_t src_addr =
                (f.in_cold ? cold_base : hot_base) + static_cast<uintptr_t>(f.pos + 4);
            const uintptr_t dst_addr =
                (li.abs_target != 0)
                    ? li.abs_target
                    : ((li.is_cold ? cold_base : hot_base) + static_cast<uintptr_t>(li.off));
            const int64_t rel = static_cast<int64_t>(dst_addr) - static_cast<int64_t>(src_addr);
            if (rel < INT32_MIN || rel > INT32_MAX) return false;
            const uint32_t v = static_cast<uint32_t>(static_cast<int32_t>(rel));
            auto &b = f.in_cold ? cold_buf : buf;
            b[static_cast<size_t>(f.pos)] = static_cast<uint8_t>(v);
            b[static_cast<size_t>(f.pos + 1)] = static_cast<uint8_t>(v >> 8);
            b[static_cast<size_t>(f.pos + 2)] = static_cast<uint8_t>(v >> 16);
            b[static_cast<size_t>(f.pos + 3)] = static_cast<uint8_t>(v >> 24);
        }
        return true;
    }
    bool finalize()
    {
        return finalizeDual(0, 0);
    }
};

/* ---------------------------------------------------------------- executable arena */

int64_t tlbStateDispForMode(unsigned mmu_mode, uint64_t field_off)
{
    const uint64_t mode_idx = (mmu_mode >= 1u && mmu_mode <= 3u) ? (mmu_mode - 1u) : 0u;
    const uint64_t base_shift = mode_idx * kTlbTableStride;
    return static_cast<int64_t>(field_off) - static_cast<int64_t>(base_shift);
}

void emitPicReloadTlbEpochsTo(X64 &a, unsigned mmu_mode, int64_t rsp_delta)
{
    const uint64_t ep_lo_off = (mmu_mode == 3u) ? kTlbEpochEl0Off : kTlbEpochOff;
    const uint64_t ep_hi_off = (mmu_mode == 3u) ? kTlbEpochEl0HiOff : kTlbEpochHiOff;
    a.mov_rmem(true, RAX, RBX, tlbStateDispForMode(mmu_mode, ep_lo_off));
    a.mov_rmem(true, RCX, RBX, tlbStateDispForMode(mmu_mode, kTlbAsidLoOff));
    a.alu_rr(1, true, RAX, RCX);
    a.mov_mreg(true, RSP, SLOT_EP_LO + rsp_delta, RAX);
    a.mov_rmem(true, RAX, RBX, tlbStateDispForMode(mmu_mode, ep_hi_off));
    a.mov_rmem(true, RCX, RBX, tlbStateDispForMode(mmu_mode, kTlbAsidHiOff));
    a.alu_rr(1, true, RAX, RCX);
    a.mov_mreg(true, RSP, SLOT_EP_HI + rsp_delta, RAX);
}

void *mmap_exec_aligned(size_t chunk, bool try_thp)
{
    const size_t page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    void *p = MAP_FAILED;
    if (try_thp) {
        constexpr size_t kHuge = 2u << 20;
        chunk = (chunk + kHuge - 1) & ~(kHuge - 1);
        p = ::mmap(nullptr, chunk, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED && (reinterpret_cast<uintptr_t>(p) & (kHuge - 1)) != 0) {
            ::munmap(p, chunk);
            const size_t over = chunk + kHuge;
            void *raw = ::mmap(nullptr, over, PROT_READ | PROT_WRITE | PROT_EXEC,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (raw != MAP_FAILED) {
                const uintptr_t base = reinterpret_cast<uintptr_t>(raw);
                const uintptr_t aligned = (base + kHuge - 1) & ~(kHuge - 1);
                const size_t head = static_cast<size_t>(aligned - base);
                const size_t tail = over - head - chunk;
                if (head != 0) ::munmap(raw, head);
                if (tail != 0) ::munmap(reinterpret_cast<void *>(aligned + chunk), tail);
                p = reinterpret_cast<void *>(aligned);
            } else {
                p = MAP_FAILED;
            }
        }
#ifdef MADV_HUGEPAGE
        if (p != MAP_FAILED)
            (void)::madvise(p, chunk, MADV_HUGEPAGE);
#endif
    }
    if (p == MAP_FAILED) {
        chunk = (chunk + page - 1) & ~(page - 1);
        p = ::mmap(nullptr, chunk, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    return (p == MAP_FAILED) ? nullptr : p;
}

bool direct_thp_enabled()
{
    static const bool thp_en = []() -> bool {
        const char *v = std::getenv("XLT_DIRECT_THP");
        return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
    }();
    return thp_en;
}

bool hot_cold_split_enabled()
{
    static const bool split_en = []() -> bool {
        const char *v = std::getenv("XLT_HOT_COLD_SPLIT");
        return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
    }();
    return split_en;
}

/* WP-D1a + D1b: Contiguous 1 GiB 2 MiB-aligned THP dual arena segment:
 *   [base,         base + 512M) = hot arena  (first 4 KiB: shared L1i-pinned trampolines)
 *   [base + 512M,  base + 1G  ) = cold arena (first 4 KiB: shared slow_ld/st trampolines)
 * Every hot <-> cold and block <-> trampoline distance is strictly < 1 GiB (< +-2 GiB rel32). */
struct DualArenaSegment {
    static constexpr size_t kHotBytes = 512ULL << 20;
    static constexpr size_t kColdBytes = 1024ULL << 20;
    static constexpr size_t kTotalBytes = kHotBytes + kColdBytes;
    static constexpr size_t kTrampReserve = 8192ULL;
    static constexpr size_t kSafetyMargin = 1ULL << 20;

    uint8_t *base = nullptr;
    uint8_t *hot_cur = nullptr;
    size_t hot_left = 0;
    uint8_t *cold_cur = nullptr;
    size_t cold_left = 0;

    uintptr_t enter_pic_tramp[3] = {};
    uintptr_t epilogue_tramp = 0;
    uintptr_t sp_epilogue_tramp[3] = {};
    uintptr_t sp_chain_tramp[3] = {};
    uintptr_t chain_tramp[3] = {};
    uintptr_t slow_ld_tramp[3] = {};
    uintptr_t slow_st_tramp[3] = {};

    /* M9.2: KVM Ring-3 hardware-MMU shared trampolines (offsets relative to base == HWMMU_JIT_VA_BASE). */
    uintptr_t hwmmu_enter_tramp = 0;
    uintptr_t hwmmu_epi_tramp = 0;
    uintptr_t hwmmu_abort_tramp = 0;
    uintptr_t hwmmu_chain_tramp = 0;

    std::mutex mu;

    bool init(bool chain_miss_stats)
    {
        void *mem = mmap_exec_aligned(kTotalBytes, direct_thp_enabled());
        if (mem == nullptr) return false;
        base = static_cast<uint8_t *>(mem);
        uint8_t *hot_base = base;
        uint8_t *cold_base = base + kHotBytes;

        X64 a;
        const int lEpi = a.label();
        int lSpEpi[3] = {a.label(), a.label(), a.label()};
        int lSpChain[3] = {a.label(), a.label(), a.label()};
        int lChain[3] = {a.label(), a.label(), a.label()};
        int lEnter[3] = {a.label(), a.label(), a.label()};
        int lSlowLd[3] = {a.label(), a.label(), a.label()};
        int lSlowSt[3] = {a.label(), a.label(), a.label()};
        const int lHwEnter = a.label();
        const int lHwEpi = a.label();
        const int lHwAbort = a.label();
        const int lHwChainMiss = a.label();
        const int lHwChain = a.label();

        /* Hot shared trampolines (all fit well within first 4 KiB of g_hot_arena). */
        a.setCold(false);
        a.bind(lEpi);
        a.mov_mreg(false, R15, static_cast<int>(kCpuNzcvOff), R14);
        a.alu_ri(0, true, RSP, kFrameSize);
        a.pop_r(R15);
        a.pop_r(R14);
        a.pop_r(R13);
        a.pop_r(R12);
        a.pop_r(RBX);
        a.pop_r(RBP);
        a.ret();

        const int64_t slots_off = static_cast<int64_t>(offsetof(JitChainState, slots));
        for (unsigned m = 1u; m <= 3u; ++m) {
            const unsigned mi = m - 1u;
            while (a.cur_pos() & 15u) a.u8(0x90);
            a.bind(lEnter[mi]);
            a.push_r(RBP);
            a.push_r(RBX);
            a.push_r(R12);
            a.push_r(R13);
            a.push_r(R14);
            a.push_r(R15);
            a.alu_ri(5, true, RSP, kFrameSize);
            a.mov_rr(true, R15, RDI);
            a.mov_rr(true, RBX, RSI);
            a.mov_rmem(false, R14, R15, static_cast<int>(kCpuNzcvOff));
            emitPicReloadTlbEpochsTo(a, m, 0);
            a.jmp_reg(RDX);

            while (a.cur_pos() & 15u) a.u8(0x90);
            a.bind(lSpEpi[mi]);
            a.mov_rmem(true, R11, RBX, tlbStateDispForMode(m, kTlbActiveSpSlotOff));
            a.test_rr(true, R11, R11);
            a.jcc(4, lEpi);
            a.mov_rmem(true, R10, R15, static_cast<int>(kCpuSpOff));
            a.mov_mreg(true, R11, 0, R10);
            a.jmp(lEpi);

            while (a.cur_pos() & 15u) a.u8(0x90);
            a.bind(lSpChain[mi]);
            a.mov_rmem(true, R11, RBX, tlbStateDispForMode(m, kTlbActiveSpSlotOff));
            a.test_rr(true, R11, R11);
            a.jcc(4, lChain[mi]);
            a.mov_rmem(true, R10, R15, static_cast<int>(kCpuSpOff));
            a.mov_mreg(true, R11, 0, R10);
            /* Fall through into lChain[mi]! */
            a.bind(lChain[mi]);
            a.mov_rmem(true, RSI, RBX, tlbStateDispForMode(m, kTlbChainStateOff));
            a.test_rr(true, RSI, RSI);
            a.jcc(4, lEpi);
            a.mov_rmem(true, R8, RSI, 8);
            a.test_rr(true, R8, R8);
            a.jcc(4, lEpi);
            a.mov_rmem(true, R9, RSI, 0);
            a.mov_rr(true, R10, RAX);
            a.shift_ri(5, true, R10, 2);
            a.mov_rr(true, R11, RAX);
            a.shift_ri(5, true, R11, 16);
            a.alu_rr(6, true, R10, R11);
            a.alu_ri(4, false, R10, 8191);
            a.shift_ri(4, true, R10, 6);
            a.alu_ri(0, true, R10, slots_off);
            a.alu_rr(0, true, R10, RSI);
            const int lHit = a.label();
            const int lMiss = a.label();
            a.mov_rmem(true, R11, R10, 0);
            a.alu_rr(6, true, R11, RAX);
            a.mov_rmem(true, RDX, R10, 8);
            a.alu_rr(6, true, RDX, R9);
            a.alu_rr(1, true, R11, RDX);
            a.jcc(4, lHit);
            a.alu_ri(0, true, R10, 32);
            a.mov_rmem(true, R11, R10, 0);
            a.alu_rr(6, true, R11, RAX);
            a.mov_rmem(true, RDX, R10, 8);
            a.alu_rr(6, true, RDX, R9);
            a.alu_rr(1, true, R11, RDX);
            a.jcc(5, lMiss);
            a.bind(lHit);
            a.alu_ri(5, true, R8, 1);
            a.mov_mreg(true, RSI, 8, R8);
            a.mov_rmem(true, RAX, R10, 24);
            a.mov_rmem(true, R11, RSI, 24);
            a.alu_rr(0, true, R11, RAX);
            a.mov_mreg(true, RSI, 24, R11);
            a.mov_rmem(true, R11, R10, 16);
            const int lStdTail = a.label();
            a.bt_ri(true, R11, 0);
            a.jcc(3 /* jnc */, lStdTail);
            a.alu_ri(5, true, R11, 1);
            a.jmp_reg(R11);
            a.bind(lStdTail);
            a.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
            a.mov_rr(true, RDI, R15);
            a.mov_rmem(true, RSI, R15, static_cast<int>(kCpuSpOff));
            a.mov_rmem(true, RDX, R15, 0);
            a.mov_rmem(true, RCX, R15, 8);
            a.mov_rmem(true, R8, R15, 16);
            a.mov_rmem(true, R9, R15, 24);
            a.alu_ri(0, true, RSP, kFrameSize);
            a.pop_r(R15);
            a.pop_r(R14);
            a.pop_r(R13);
            a.pop_r(R12);
            a.pop_r(RBX);
            a.pop_r(RBP);
            a.jmp_reg(R11);
            a.bind(lMiss);
            a.alu_rmem_imm8(0, false, RSI, 32, 1);
            if (chain_miss_stats) {
                a.mov_rmem(false, RDX, RSP, SLOT_MISS_KIND);
                a.shift_ri(4, true, RDX, 3);
                a.alu_rr(0, true, RDX, RSI);
                a.mov_ri(true, R10, static_cast<uint64_t>(offsetof(JitChainState, chain_miss_kind)));
                a.alu_rr(0, true, RDX, R10);
                a.alu_rmem_imm8(0, true, RDX, 0, 1);
            }
            a.jmp(lEpi);
        }

        /* M9.2: KVM Ring-3 hardware-MMU shared trampolines (all 100% PIC in PML4[256]).
         * Ring-3 entry invariant from monitor_enter_ring3:
         *   R15 = HWMMU_VCPU_SHARED_VA (&CpuRegs), RSI = target fast_code KVM VA,
         *   RSP = HWMMU_VCPU_SHARED_VA + HWMMU_OFF_R3_STACK_TOP (16B aligned). */
        while (a.cur_pos() & 15u) a.u8(0x90);
        a.bind(lHwEnter);
        a.alu_ri(5, true, RSP, kFrameSize);
        a.mov_rmem(false, R14, R15, static_cast<int>(kCpuNzcvOff));
        a.jmp_reg(RSI);

        while (a.cur_pos() & 15u) a.u8(0x90);
        a.bind(lHwEpi);
        a.mov_mreg(false, R15, static_cast<int>(kCpuNzcvOff), R14);
        a.mov_rr(true, RSI, RAX); /* exit_next_pc */
        a.mov_ri(false, RDI, HWMMU_EXIT_NORMAL);
        a.mov_ri(false, RAX, HWMMU_SYS_EXIT_HOST);
        a.int80();
        while (a.cur_pos() & 15u) a.u8(0x90);
        a.bind(lHwChainMiss);
        a.mov_mreg(false, R15, static_cast<int>(kCpuNzcvOff), R14);
        a.mov_rr(true, RSI, RAX); /* exit_next_pc */
        a.mov_ri(false, RDI, HWMMU_EXIT_CHAIN_MISS);
        a.mov_ri(false, RAX, HWMMU_SYS_EXIT_HOST);
        a.int80();

        while (a.cur_pos() & 15u) a.u8(0x90);
        a.bind(lHwAbort);
        a.mov_mreg(false, R15, static_cast<int>(kCpuNzcvOff), R14);
        a.mov_rr(true, RSI, RAX); /* faulting guest PC -> P2Engine::step_one() */
        a.mov_ri(false, RDI, HWMMU_EXIT_COLD_ABORT);
        a.mov_ri(false, RAX, HWMMU_SYS_EXIT_HOST);
        a.int80();

        /* M9.2 Zero-VM-Exit Ring-3 Chain Trampoline:
         *   1) Probes 2-way JitChainState::slots[] at [R15 + HWMMU_OFF_CHAIN_STATE]
         *   2) On miss (including 47% RET!), probes 4-way HwMmuL1 (32,768 blocks = 1 MiB)
         *      at [R15 + HWMMU_OFF_COMPACT_L1] directly inside KVM Ring-3 (0 VM-Exit!)
         *   3) Only exits via INT 0x80 on true miss or budget==0! */
        while (a.cur_pos() & 15u) a.u8(0x90);
        a.bind(lHwChain);
        a.lea(RSI, R15, static_cast<int64_t>(HWMMU_OFF_CHAIN_STATE));
        a.mov_rmem(true, R8, RSI, 8); /* budget */
        a.test_rr(true, R8, R8);
        {
            const int lBudgetOk = a.label();
            a.jcc(5, lBudgetOk);
            a.mov_ri(false, R10, 1);
            a.mov_mreg(false, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, dbg_exit_cause)), R10);
            a.jmp(lHwEpi);
            a.bind(lBudgetOk);
        }
        /* Interrupt-delivery check: if the host has a pending FIQ/IRQ that the
         * guest PSTATE does not mask ((~pstate>>6)&3 & hw_irq_pending != 0),
         * exit NORMAL before dispatching the next block so the host poll_irq
         * can inject it.  Guest DAIF MSRs execute inline without block exits,
         * so this is the only place an unmasked window can be observed. */
        a.mov_rmem(false, R10, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, hw_irq_pending)));
        a.mov_rmem(false, R11, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, pstate)));
        a.shift_ri(5, false, R11, 6);
        a.alu_ri(6, false, R11, 3);
        a.test_rr(false, R10, R11);
        {
            const int lNoIrq = a.label();
            a.jcc(4, lNoIrq);
            a.mov_ri(false, R10, 2);
            a.mov_mreg(false, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, dbg_exit_cause)), R10);
            a.jmp(lHwEpi);
            a.bind(lNoIrq);
        }
        /* Remote-TLBI/IC shadow-sync check: peers bump remote_kick_gen when they
         * enqueue an invalidation; the owning host drains it into tlbi_cmds and
         * stores remote_kick_ack.  Exit NORMAL so the host can drain/queue and
         * the monitor applies the commands before the next KVM entry. */
        a.mov_rmem(false, R10, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, remote_kick_gen)));
        a.mov_rmem(false, R11, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, remote_kick_ack)));
        a.alu_rr(6, false, R10, R11);
        {
            const int lNoKick = a.label();
        a.jcc(4, lNoKick);
        a.mov_ri(false, R10, 3);
        a.mov_mreg(false, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, dbg_exit_cause)), R10);
        a.jmp(lHwEpi);
        a.bind(lNoKick);
    }
        /* Select the active epoch for the target VA half (bit55): low half
         * uses active_epoch_mode (+0), high half active_epoch_mode_high (+56). */
        a.mov_rmem(true, R9, RSI, 0);
        {
            const int lLowEp = a.label();
            a.mov_rr(true, R11, RAX);
            a.shift_ri(5, true, R11, 55);
            a.alu_ri(4, false, R11, 1);
            a.jcc(4, lLowEp);
            a.mov_rmem(true, R9, RSI, 56);
            a.bind(lLowEp);
        }
        /* Hash idx = ((RAX >> 2) ^ (RAX >> 16)) & 8191 (epoch is only a tag). */
        a.mov_rr(true, R10, RAX);
        a.shift_ri(5, true, R10, 2);
        a.mov_rr(true, R11, RAX);
        a.shift_ri(5, true, R11, 16);
        a.alu_rr(6, true, R10, R11);
        a.alu_ri(4, false, R10, 8191);
        a.shift_ri(4, true, R10, 6);
        a.alu_ri(0, true, R10, slots_off);
        a.alu_rr(0, true, R10, RSI);
        {
            const int lSlotHit = a.label();
            const int lTryL1 = a.label();
            a.mov_rmem(true, R11, R10, 0);
            a.alu_rr(6, true, R11, RAX);
            a.mov_rmem(true, RDX, R10, 8);
            a.alu_rr(6, true, RDX, R9);
            a.alu_rr(1, true, R11, RDX);
            a.jcc(4, lSlotHit);
            a.alu_ri(0, true, R10, 32);
            a.mov_rmem(true, R11, R10, 0);
            a.alu_rr(6, true, R11, RAX);
            a.mov_rmem(true, RDX, R10, 8);
            a.alu_rr(6, true, RDX, R9);
            a.alu_rr(1, true, R11, RDX);
            a.jcc(5, lTryL1);

            a.bind(lSlotHit);
            a.mov_rmem(true, R11, R10, 16); /* tagged KVM fast_code VA (bit 0 == 1) */
            a.bt_ri(true, R11, 0);
            {
                const int lTagOk = a.label();
                a.jcc(2 /* jb/jc: tag bit set */, lTagOk);
                a.jmp(lHwChainMiss);
                a.bind(lTagOk);
            }
            a.alu_ri(5, true, R8, 1);
            a.mov_mreg(true, RSI, 8, R8);
            a.mov_rmem(true, RAX, R10, 24);
            a.mov_rmem(true, RDX, RSI, 24);
            a.alu_rr(0, true, RDX, RAX);
            a.mov_mreg(true, RSI, 24, RDX);
            a.alu_ri(5, true, R11, 1);
            a.jmp_reg(R11);

            /* Stage 2: HWMMU_L1_WAYS-way HwMmuL1 at R15 + HWMMU_OFF_COMPACT_L1 + (RCX << stride) */
            a.bind(lTryL1);
            a.mov_rr(true, RCX, RAX);
            a.shift_ri(5, true, RCX, 2);
            a.mov_rr(true, R10, RAX);
            a.shift_ri(5, true, R10, 16);
            a.alu_rr(6, true, RCX, R10);
            a.alu_ri(4, false, RCX, 8191);
            a.shift_ri(4, true, RCX, static_cast<int64_t>(HWMMU_L1_STRIDE_SHIFT));
            a.alu_ri(0, true, RCX, static_cast<int64_t>(HWMMU_OFF_COMPACT_L1));
            a.alu_rr(0, true, RCX, R15);
            const int lL1Hit = a.label();
            const int lL1Miss = a.label();
            for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                if (w > 0) a.alu_ri(0, true, RCX, 32);
                a.mov_rmem(true, R11, RCX, 0);
                a.alu_rr(6, true, R11, RAX);
                a.mov_rmem(true, RDX, RCX, 8);
                a.alu_rr(6, true, RDX, R9);
                a.alu_rr(1, true, R11, RDX);
                if (w < static_cast<int>(HWMMU_L1_WAYS) - 1)
                    a.jcc(4, lL1Hit);
                else
                    a.jcc(5, lL1Miss);
            }
            a.bind(lL1Hit);
            a.mov_rmem(true, R11, RCX, 16); /* kvm_fast_va */
            a.test_rr(true, R11, R11);
            {
                const int lL1Ok = a.label();
                a.jcc(5, lL1Ok);
                a.jmp(lL1Miss);
                a.bind(lL1Ok);
            }
            a.alu_ri(5, true, R8, 1);
            a.mov_mreg(true, RSI, 8, R8);
            a.mov_rmem(true, RAX, RCX, 24);
            a.mov_rmem(true, RDX, RSI, 24);
            a.alu_rr(0, true, RDX, RAX);
            a.mov_mreg(true, RSI, 24, RDX);
            a.jmp_reg(R11);

            a.bind(lL1Miss);
            {
                const int shoff = static_cast<int>(HWMMU_OFF_CTRL +
                    offsetof(KvmVcpuCtrl, dbg_sh_l1miss));
                a.mov_rmem(true, RDX, R15, shoff);
                a.alu_ri(0, true, RDX, 1);
                a.mov_mreg(true, R15, shoff, RDX);
            }
            /* Stage 3: cross-ASID shared code cache.  The host records every
             * KVM-compiled block keyed by (pc, shared epoch) with the expected
             * guest physical page.  On an L1 miss scan the 8-way shared table;
             * on a tag match ask Ring-0 (INT 0x80) to validate the live stage-1
             * mapping and install the block into the current epoch's L1. */
            {
                const int lSharedHit = a.label();
                const int lChainMissInc = a.label();
                const int lValOk = a.label();
                a.mov_rmem(true, R9, R15,
                           static_cast<int>(HWMMU_OFF_CTRL +
                                            offsetof(KvmVcpuCtrl, active_shared_epoch)));
                a.mov_rr(true, R10, RAX);
                a.shift_ri(5, true, R10, 2);
                a.mov_rr(true, R11, RAX);
                a.shift_ri(5, true, R11, 16);
                a.alu_rr(6, true, R10, R11);
                a.alu_ri(4, false, R10, static_cast<int64_t>(HWMMU_SHARED_SET_MASK));
                a.shift_ri(4, true, R10, static_cast<int64_t>(HWMMU_SHARED_STRIDE_SHIFT));
                a.alu_ri(0, true, R10, static_cast<int64_t>(HWMMU_OFF_SHARED_CODE));
                a.alu_rr(0, true, R10, R15);
                for (int w = 0; w < static_cast<int>(HWMMU_SHARED_WAYS); ++w) {
                    if (w > 0) a.alu_ri(0, true, R10, 32);
                    a.mov_rmem(true, R11, R10, 0);
                    a.alu_rr(6, true, R11, RAX);
                    a.mov_rmem(true, RDX, R10, 8);
                    a.alu_rr(6, true, RDX, R9);
                    a.alu_rr(1, true, R11, RDX);
                    a.jcc(4, lSharedHit);
                }
                a.jmp(lChainMissInc);
                a.bind(lSharedHit);
                {
                    const int shoff = static_cast<int>(HWMMU_OFF_CTRL +
                        offsetof(KvmVcpuCtrl, dbg_sh_taghit));
                    a.mov_rmem(true, R11, R15, shoff);
                    a.alu_ri(0, true, R11, 1);
                    a.mov_mreg(true, R15, shoff, R11);
                }
                a.mov_rmem(true, RDX, R10, 24); /* kvm_fast_va */
                a.mov_rmem(true, RCX, R10, 16); /* packed PA page + insns */
                a.mov_rr(true, R11, RCX);
                a.shift_ri(4, true, R11, 24);
                a.shift_ri(5, true, R11, 24);
                a.shift_ri(4, true, R11, 12); /* low 40 bits = PA page number */
                a.mov_rr(true, RSI, R11);
                a.shift_ri(5, true, RCX, 40); /* high 24 bits = insns */
                a.mov_rr(true, R10, RCX);     /* insns preserved across int80 */
                a.mov_rr(true, RDI, RAX);       /* guest PC */
                a.mov_ri(false, RAX, HWMMU_SYS_VALIDATE_CODE);
                a.int80();
                a.test_rr(true, RAX, RAX);
                a.jcc(5, lValOk);
                a.mov_rr(true, RAX, RDI); /* restore target PC on validation miss */
                a.jmp(lChainMissInc);
                a.bind(lValOk);
                a.mov_rr(true, R11, RAX);
                a.lea(RSI, R15, static_cast<int64_t>(HWMMU_OFF_CHAIN_STATE));
                a.alu_ri(5, true, R8, 1);
                a.mov_mreg(true, RSI, 8, R8);
                a.mov_rmem(true, RDX, RSI, 24);
                a.alu_rr(0, true, RDX, R10);
                a.mov_mreg(true, RSI, 24, RDX);
                a.jmp_reg(R11);

                a.bind(lChainMissInc);
                a.lea(RSI, R15, static_cast<int64_t>(HWMMU_OFF_CHAIN_STATE));
                a.alu_rmem_imm8(0, false, RSI, 32, 1);
                a.jmp(lHwChainMiss);
            }
        }

        /* Cold shared slow_ld / slow_st trampolines (first 4 KiB of g_cold_arena). */
        a.setCold(true);
        const uint64_t slow_ld_addr = reinterpret_cast<uint64_t>(&xlt_mmu_slow_ld);
        const uint64_t slow_st_addr = reinterpret_cast<uint64_t>(&xlt_mmu_slow_st);
        for (unsigned m = 1u; m <= 3u; ++m) {
            const unsigned mi = m - 1u;
            while (a.cur_pos() & 15u) a.u8(0x90);
            a.bind(lSlowLd[mi]);
            /* Entry: RDI=va, ESI=size, RDX=pc; RSP = block_rsp - 8 (return address). */
            a.push_r(RDX); /* RSP = block_rsp - 16 (16-byte aligned for C call!) */
            a.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
            a.lea(RCX, RSP, SLOT_SLOW + 16);
            a.mov_ri(true, R11, slow_ld_addr);
            a.call_reg(R11);
            a.pop_r(RDX); /* RSP = block_rsp - 8 */
            const int lFailLd = a.label();
            a.test_rr(false, RAX, RAX);
            a.jcc(5, lFailLd);
            emitPicReloadTlbEpochsTo(a, m, 8);
            a.mov_rmem(true, R8, RSP, SLOT_SLOW + 8);
            a.clc();
            a.ret();
            a.bind(lFailLd);
            a.mov_rr(true, RAX, RDX);
            a.stc();
            a.ret();

            while (a.cur_pos() & 15u) a.u8(0x90);
            a.bind(lSlowSt[mi]);
            /* Entry: RDI=va, RSI=val, EDX=size, RCX=pc; RSP = block_rsp - 8. */
            a.push_r(RCX); /* RSP = block_rsp - 16 (16-byte aligned!) */
            a.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
            a.mov_ri(true, R11, slow_st_addr);
            a.call_reg(R11);
            a.pop_r(RCX);
            const int lFailSt = a.label();
            a.test_rr(false, RAX, RAX);
            a.jcc(5, lFailSt);
            emitPicReloadTlbEpochsTo(a, m, 8);
            a.clc();
            a.ret();
            a.bind(lFailSt);
            a.mov_rr(true, RAX, RCX);
            a.stc();
            a.ret();
        }
        a.setCold(false);

        if (a.buf.size() > kTrampReserve || a.cold_buf.size() > kTrampReserve) {
            ::munmap(base, kTotalBytes);
            base = nullptr;
            return false;
        }
        if (!a.finalizeDual(reinterpret_cast<uintptr_t>(hot_base),
                            reinterpret_cast<uintptr_t>(cold_base))) {
            ::munmap(base, kTotalBytes);
            base = nullptr;
            return false;
        }
        std::memcpy(hot_base, a.buf.data(), a.buf.size());
        std::memcpy(cold_base, a.cold_buf.data(), a.cold_buf.size());

        const uintptr_t hb = reinterpret_cast<uintptr_t>(hot_base);
        const uintptr_t cb = reinterpret_cast<uintptr_t>(cold_base);
        epilogue_tramp = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lEpi)].off);
        hwmmu_enter_tramp = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lHwEnter)].off);
        hwmmu_epi_tramp = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lHwEpi)].off);
        hwmmu_abort_tramp = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lHwAbort)].off);
        hwmmu_chain_tramp = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lHwChain)].off);
        for (unsigned mi = 0; mi < 3u; ++mi) {
            enter_pic_tramp[mi] = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lEnter[mi])].off);
            sp_epilogue_tramp[mi] = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lSpEpi[mi])].off);
            sp_chain_tramp[mi] = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lSpChain[mi])].off);
            chain_tramp[mi] = hb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lChain[mi])].off);
            slow_ld_tramp[mi] = cb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lSlowLd[mi])].off);
            slow_st_tramp[mi] = cb + static_cast<uintptr_t>(a.labs[static_cast<size_t>(lSlowSt[mi])].off);
        }

        hot_cur = hot_base + kTrampReserve;
        hot_left = kHotBytes - kTrampReserve;
        cold_cur = cold_base + kTrampReserve;
        cold_left = kColdBytes - kTrampReserve;
        return true;
    }

    bool alloc_pair(size_t hot_n, size_t cold_n, void **hot_out, void **cold_out)
    {
        std::lock_guard<std::mutex> lk(mu);
        const size_t hn = (hot_n + 15u) & ~static_cast<size_t>(15u);
        const size_t cn = (cold_n + 15u) & ~static_cast<size_t>(15u);
        if (hn > hot_left || cn > cold_left) return false;
        *hot_out = hot_cur;
        hot_cur += hn;
        hot_left -= hn;
        if (cn > 0) {
            *cold_out = cold_cur;
            cold_cur += cn;
            cold_left -= cn;
        } else {
            *cold_out = nullptr;
        }
        return true;
    }
};

struct DualArenaManager {
    std::mutex mu;
    std::vector<DualArenaSegment *> segments; /* immortal for process lifetime */
    DualArenaSegment *active = nullptr;

    DualArenaSegment *acquire(bool chain_miss_stats)
    {
        std::lock_guard<std::mutex> lk(mu);
        if (active != nullptr) {
            std::lock_guard<std::mutex> slk(active->mu);
            if (active->hot_left >= DualArenaSegment::kSafetyMargin &&
                active->cold_left >= DualArenaSegment::kSafetyMargin) {
                return active;
            }
        }
        auto *seg = new DualArenaSegment();
        if (!seg->init(chain_miss_stats)) {
            delete seg;
            return nullptr;
        }
        segments.push_back(seg);
        active = seg;
        return seg;
    }

    DualArenaSegment *primary(bool chain_miss_stats)
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!segments.empty()) return segments[0];
        auto *seg = new DualArenaSegment();
        if (!seg->init(chain_miss_stats)) {
            delete seg;
            return nullptr;
        }
        segments.push_back(seg);
        active = seg;
        return seg;
    }
};
DualArenaManager g_dual_arena;

struct DirectArena {
    uint8_t *cur = nullptr;
    size_t left = 0;
    std::mutex mu;
};
DirectArena g_direct_arena;

void *alloc_exec(size_t n)
{
    std::lock_guard<std::mutex> lk(g_direct_arena.mu);
    n = (n + 15) & ~static_cast<size_t>(15);
    if (g_direct_arena.cur == nullptr || n > g_direct_arena.left) {
        const size_t page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
        const bool thp_en = direct_thp_enabled();
        size_t chunk = thp_en ? (2u << 20) : (1u << 20);
        if (n > chunk) {
            const size_t gran = thp_en ? (2u << 20) : page;
            chunk = (n + gran - 1) & ~(gran - 1);
        }
        void *p = mmap_exec_aligned(chunk, thp_en);
        if (p == nullptr) return nullptr;
        g_direct_arena.cur = static_cast<uint8_t *>(p);
        g_direct_arena.left = chunk;
    }
    void *r = g_direct_arena.cur;
    g_direct_arena.cur += n;
    g_direct_arena.left -= n;
    return r;
}

/* ---------------------------------------------------------------- builder */

struct Edge {
    bool is_exit = true;
    int bb = -1;
    uint64_t target = 0;
    bool chainable = false;
    bool backedge = false;
};

enum class TermKind : uint8_t { kExit, kJmp, kCond, kDynamic, kIsb };

struct BB {
    uint64_t start = 0;
    std::vector<Insn> insns;
    TermKind term = TermKind::kExit;
    uint64_t exit_pc = 0;
    bool exit_chainable = false;
    Edge e0;
    Edge e1;
    bool has_e1 = false;
    bool decoded = false;
};

struct DirtyReg {
    uint8_t guest = 0; /* 0..30 = x0..x30, 31 = sp */
    int8_t host = -1;  /* RBP/R12/R13, or -1 if compile-time constant */
    uint64_t cval = 0;
};

struct SlowOp {
    int slow_lbl = 0;
    int done_lbl = 0;
    uint64_t pc = 0;
    unsigned size = 0;
    bool sext = false;
    bool store = false;
    int val_reg = R8;
    std::vector<DirtyReg> dirty_snap;
};

struct PairSlowOp {
    int slow_lbl = 0;
    int done_lbl = 0;
    uint64_t pc = 0;
    unsigned size = 0;
    bool sext = false;
    bool store = false;
    RegRef rt0{};
    RegRef rt1{};
    std::vector<DirtyReg> dirty_snap;
};

struct VecSlowOp {
    int slow_lbl = 0;
    int done_lbl = 0;
    uint64_t pc = 0;
    unsigned width = 0;
    bool pair = false;
    bool store = false;
    unsigned v0 = 0;
    unsigned v1 = 0;
    std::vector<DirtyReg> dirty_snap;
};

struct ExclSlowOp {
    int cold_lbl = 0;
    int cont_lbl = 0;
    int slow_lbl = 0;
    unsigned span = 1;
};

class Builder {
public:
    Builder(const DirectJitParams &p, DirectJitResult *out, std::string *err)
        : P(p), out_(out), err_(err)
    {
    }

    bool compile();

private:
    const DirectJitParams &P;
    DirectJitResult *out_;
    std::string *err_;
    X64 E;

    std::vector<BB> bbs;
    std::vector<int> bb_label;
    std::unordered_map<uint64_t, int> bbmap;
    std::vector<int> worklist;
    std::unordered_map<std::string, uint64_t> symcache;
    std::vector<SlowOp> slow_ops;
    std::vector<PairSlowOp> pair_slow_ops;
    std::vector<VecSlowOp> vec_slow_ops;
    std::vector<ExclSlowOp> excl_slow_ops;
    struct HwExRec {
        size_t hot_rip_local_off = 0;
        int cold_stub_lbl = -1;
    };
    struct HwAbortStub {
        int cold_stub_lbl = -1;
        uint64_t pc = 0;
        std::vector<DirtyReg> dirty_snap;
    };
    std::vector<HwExRec> hw_ex_recs;
    std::vector<HwAbortStub> hw_abort_stubs;
    std::vector<std::pair<size_t, uint64_t>> hw_marks;

    /* A2 + M9.2: BB-local callee-saved register cache:
     *   HWMMU: 4 slots (RBP, R12, R13, RBX — RBX freed from SoftTLB!)
     *   SoftTLB MMU-on: 3 slots (RBP, R12, R13); flat: 1 slot (RBP). */
    struct RcSlot {
        int host = 0;
        int8_t guest = -1;
        bool dirty = false;
        bool zero_ext32 = false;
        bool pinned = false;
        uint16_t lru = 0;
    };
    struct RcConst {
        bool valid = false;
        bool dirty = false;
        uint64_t val = 0;
    };
    RcSlot rc_slots[4];
    int rc_slot_count = 0;
    RcConst rc_consts[32];
    uint16_t rc_use_count[32] = {};
    uint16_t rc_last_use[32] = {};
    uint16_t rc_tick = 0;
    uint16_t cur_insn_idx = 0;
    bool regcache_en = false;
    bool regcache_active = false;

    static int guestIdx(const RegRef &rr)
    {
        if (!rr.valid() || rr.is_zero()) return -1;
        if (rr.is_sp()) return 31;
        const int g = static_cast<int>(rr.gpr);
        return (g >= 0 && g < 31) ? g : -1;
    }
    static int guestOff(int g)
    {
        return (g == 31) ? static_cast<int>(kCpuSpOff) : (g * 8);
    }
    void rcInitPool()
    {
        static constexpr int kPool[4] = {RBP, R12, R13, RBX};
        rc_slot_count = P.hw_mmu ? 4 : (P.mmu_on ? 3 : 1);
        for (int i = 0; i < 4; ++i) {
            rc_slots[i] = RcSlot{};
            rc_slots[i].host = kPool[i];
        }
        rcReset();
    }
    void rcReset()
    {
        for (int i = 0; i < 4; ++i) {
            rc_slots[i].guest = -1;
            rc_slots[i].dirty = false;
            rc_slots[i].zero_ext32 = false;
            rc_slots[i].pinned = false;
            rc_slots[i].lru = 0;
        }
        for (int i = 0; i < 32; ++i) {
            rc_consts[i] = RcConst{};
            rc_use_count[i] = 0;
            rc_last_use[i] = 0;
        }
        rc_tick = 0;
        cur_insn_idx = 0;
    }
    void rcUnpinAll()
    {
        for (int i = 0; i < rc_slot_count; ++i) rc_slots[i].pinned = false;
    }
    int rcFindSlot(int g) const
    {
        if (!regcache_active || g < 0) return -1;
        for (int i = 0; i < rc_slot_count; ++i) {
            if (rc_slots[i].guest == g) return i;
        }
        return -1;
    }
    void rcEmitStoreConst(int g, uint64_t val)
    {
        if (val <= 0xffffffffULL) E.mov_ri(false, R10, val);
        else E.mov_ri(true, R10, val);
        E.mov_mreg(true, R15, guestOff(g), R10);
    }
    void rcFlushSlot(int idx)
    {
        RcSlot &s = rc_slots[idx];
        if (s.guest >= 0 && s.dirty) {
            E.mov_mreg(true, R15, guestOff(s.guest), s.host);
            s.dirty = false;
        }
    }
    void rcFlushAll()
    {
        if (!regcache_active) return;
        for (int i = 0; i < rc_slot_count; ++i) rcFlushSlot(i);
        for (int g = 0; g < 32; ++g) {
            if (rc_consts[g].valid && rc_consts[g].dirty) {
                rcEmitStoreConst(g, rc_consts[g].val);
                rc_consts[g].dirty = false;
            }
        }
    }
    void rcInvalidateAll()
    {
        for (int i = 0; i < rc_slot_count; ++i) {
            rc_slots[i].guest = -1;
            rc_slots[i].dirty = false;
            rc_slots[i].zero_ext32 = false;
            rc_slots[i].pinned = false;
        }
        for (int g = 0; g < 32; ++g) rc_consts[g] = RcConst{};
    }
    void rcFlushAndInvalidateAll()
    {
        rcFlushAll();
        rcInvalidateAll();
    }
    std::vector<DirtyReg> rcSnapshotDirty() const
    {
        std::vector<DirtyReg> snap;
        if (!regcache_active) return snap;
        for (int i = 0; i < rc_slot_count; ++i) {
            if (rc_slots[i].guest >= 0 && rc_slots[i].dirty) {
                snap.push_back(DirtyReg{static_cast<uint8_t>(rc_slots[i].guest),
                                        static_cast<int8_t>(rc_slots[i].host), 0ULL});
            }
        }
        for (int g = 0; g < 32; ++g) {
            if (rc_consts[g].valid && rc_consts[g].dirty) {
                snap.push_back(DirtyReg{static_cast<uint8_t>(g), -1, rc_consts[g].val});
            }
        }
        return snap;
    }
    void emitFlushSnap(const std::vector<DirtyReg> &snap)
    {
        for (const DirtyReg &d : snap) {
            if (d.host >= 0) {
                E.mov_mreg(true, R15, guestOff(d.guest), d.host);
            } else {
                rcEmitStoreConst(d.guest, d.cval);
            }
        }
    }
    int rcAllocSlot(int g)
    {
        int best = -1;
        int best_pri = 100;
        uint16_t best_lru = 0xffffu;
        for (int i = 0; i < rc_slot_count; ++i) {
            const RcSlot &s = rc_slots[i];
            if (s.pinned) continue;
            if (s.guest < 0) return i;
            const bool dead = (rc_last_use[s.guest] < cur_insn_idx);
            const int pri = s.dirty ? (dead ? 3 : 4) : (dead ? 1 : 2);
            if (pri < best_pri || (pri == best_pri && s.lru < best_lru)) {
                best = i;
                best_pri = pri;
                best_lru = s.lru;
            }
        }
        if (best < 0) return -1;
        rcFlushSlot(best);
        rc_slots[best].guest = -1;
        rc_slots[best].dirty = false;
        rc_slots[best].zero_ext32 = false;
        (void)g;
        return best;
    }
    void rcSetConst(const RegRef &rr, uint64_t val)
    {
        const int g = guestIdx(rr);
        if (g < 0) return;
        if (g == 31) sp_written = true;
        if (rr.width == 32) val &= 0xffffffffULL;
        if (!regcache_active) {
            if (val <= 0xffffffffULL) E.mov_ri(false, RAX, val);
            else E.mov_ri(true, RAX, val);
            E.mov_mreg(true, R15, guestOff(g), RAX);
            return;
        }
        const int si = rcFindSlot(g);
        if (si >= 0) {
            rc_slots[si].guest = -1;
            rc_slots[si].dirty = false;
            rc_slots[si].zero_ext32 = false;
        }
        rc_consts[g].valid = true;
        rc_consts[g].dirty = true;
        rc_consts[g].val = val;
    }
    bool rcTryGetConst(const RegRef &rr, uint64_t *out) const
    {
        if (!rr.valid() || rr.is_zero()) {
            *out = 0;
            return true;
        }
        if (!regcache_active) return false;
        const int g = guestIdx(rr);
        if (g < 0 || !rc_consts[g].valid) return false;
        *out = (rr.width == 32) ? (rc_consts[g].val & 0xffffffffULL) : rc_consts[g].val;
        return true;
    }
    bool rcShouldCache(int g) const
    {
        return regcache_active && g >= 0 && rc_use_count[g] >= 2 && rc_last_use[g] > cur_insn_idx;
    }
    int rcReadHost(const RegRef &rr, int scratch, bool want32 = false)
    {
        if (!rr.valid() || rr.is_zero()) {
            E.mov_ri(false, scratch, 0);
            return scratch;
        }
        const int g = guestIdx(rr);
        const bool w = want32 || (rr.width == 32);
        if (regcache_active && rc_consts[g].valid) {
            const uint64_t v = w ? (rc_consts[g].val & 0xffffffffULL) : rc_consts[g].val;
            if (w || v <= 0xffffffffULL) E.mov_ri(false, scratch, v);
            else E.mov_ri(true, scratch, v);
            return scratch;
        }
        int si = rcFindSlot(g);
        if (si >= 0) {
            rc_slots[si].lru = ++rc_tick;
            if (w && !rc_slots[si].zero_ext32) {
                E.mov_rr(false, scratch, rc_slots[si].host);
                return scratch;
            }
            rc_slots[si].pinned = true;
            return rc_slots[si].host;
        }
        if (rcShouldCache(g)) {
            si = rcAllocSlot(g);
            if (si >= 0) {
                RcSlot &s = rc_slots[si];
                s.guest = static_cast<int8_t>(g);
                s.dirty = false;
                s.zero_ext32 = false;
                s.lru = ++rc_tick;
                E.mov_rmem(true, s.host, R15, guestOff(g));
                if (w) {
                    E.mov_rr(false, scratch, s.host);
                    return scratch;
                }
                s.pinned = true;
                return s.host;
            }
        }
        E.mov_rmem(!w, scratch, R15, guestOff(g));
        return scratch;
    }
    int rcPrepareWriteHost(const RegRef &rr, bool want32)
    {
        const int g = guestIdx(rr);
        if (g < 0 || !regcache_active) return -1;
        int si = rcFindSlot(g);
        if (si < 0 && rcShouldCache(g)) {
            si = rcAllocSlot(g);
            if (si >= 0) {
                rc_slots[si].guest = static_cast<int8_t>(g);
            }
        }
        if (si < 0) return -1;
        if (g == 31) sp_written = true;
        rc_consts[g] = RcConst{};
        rc_slots[si].dirty = true;
        rc_slots[si].zero_ext32 = want32 || (rr.width == 32);
        rc_slots[si].lru = ++rc_tick;
        rc_slots[si].pinned = true;
        return rc_slots[si].host;
    }
    static bool fitsImm32(bool is64, uint64_t v)
    {
        if (!is64) return true;
        const int64_t sv = static_cast<int64_t>(v);
        return sv >= INT32_MIN && sv <= INT32_MAX;
    }
    bool evalOpConst(const Operand &o, bool w, uint64_t *out) const
    {
        const uint64_t wmask = w ? 0xffffffffULL : ~0ULL;
        if (o.kind == OperandKind::kImm) {
            uint64_t v = o.imm;
            const unsigned amt = o.shift_amount;
            if (amt != 0) {
                switch (o.shift) {
                case ShiftType::kLsl: v <<= (amt & 63); break;
                case ShiftType::kLsr: v >>= (amt & 63); break;
                case ShiftType::kAsr: v = static_cast<uint64_t>(static_cast<int64_t>(v) >> (amt & 63)); break;
                case ShiftType::kRor: v = (v >> (amt & 63)) | (v << ((64 - (amt & 63)) & 63)); break;
                default: break;
                }
            }
            *out = v & wmask;
            return true;
        }
        if (o.kind == OperandKind::kReg) {
            uint64_t v = 0;
            if (!rcTryGetConst(o.reg, &v)) return false;
            if (o.extend != ExtendType::kNone) {
                switch (o.extend) {
                case ExtendType::kUxtb: v &= 0xffULL; break;
                case ExtendType::kUxth: v &= 0xffffULL; break;
                case ExtendType::kUxtw: v &= 0xffffffffULL; break;
                case ExtendType::kSxtb: v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(v))); break;
                case ExtendType::kSxth: v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(v))); break;
                case ExtendType::kSxtw: v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))); break;
                default: break;
                }
                if (o.extend_amount != 0) {
                    const unsigned a = o.extend_amount & (w ? 31u : 63u);
                    v = w ? ((v & 0xffffffffULL) << a) : (v << a);
                }
            } else if (o.shift != ShiftType::kNone && o.shift_amount != 0 && o.shift != ShiftType::kMsl) {
                const unsigned a = o.shift_amount & (w ? 31u : 63u);
                if (w) {
                    const uint32_t v32 = static_cast<uint32_t>(v);
                    if (o.shift == ShiftType::kLsl) v = static_cast<uint32_t>(v32 << a);
                    else if (o.shift == ShiftType::kLsr) v = static_cast<uint32_t>(v32 >> a);
                    else if (o.shift == ShiftType::kAsr) v = static_cast<uint32_t>(static_cast<int32_t>(v32) >> a);
                    else if (o.shift == ShiftType::kRor) v = static_cast<uint32_t>((v32 >> a) | (v32 << ((32 - a) & 31)));
                } else {
                    if (o.shift == ShiftType::kLsl) v <<= a;
                    else if (o.shift == ShiftType::kLsr) v >>= a;
                    else if (o.shift == ShiftType::kAsr) v = static_cast<uint64_t>(static_cast<int64_t>(v) >> a);
                    else if (o.shift == ShiftType::kRor) v = (v >> a) | (v << ((64 - a) & 63));
                }
            }
            *out = v & wmask;
            return true;
        }
        return false;
    }
    size_t fast_entry_off = 0;
    bool has_fast_entry = false;
    size_t pic_stub_off = 0;
    bool has_pic_stub = false;
    size_t block_entry_off = 0;
    bool has_block_entry = false;
    bool use_dual_split = false;
    DualArenaSegment *dual_seg = nullptr;

    uint64_t total_decoded = 0;
    uint64_t page_splits = 0;
    uint64_t entry_page = 0;
    uint64_t run_cap_bytes = 0;
    bool has_chain = false;
    bool chain_miss_stats = false;
    bool emitted_term_jump = false;
    bool direct_vecld = false;
    bool vecld_shadow = false;
    bool has_backedge = false;
    bool sp_written = false;
    bool fp_used = false;
    bool fp_needs_fpcr = false;
    bool fp_flags_possible = false;
    bool fp_fast_en = true;
    bool fp_sse_en = true;
    bool suppress_flags = false;
    int cur_bb = -1;
    uint64_t first_fp_pc = 0;

    struct FpSlowOp {
        int slow_lbl = -1;
        int done_lbl = -1;
        uint8_t kind = 0; /* 0=binary, 1=sqrt, 2=fcvt */
        uint8_t op = 0;   /* fop (0..3) for binary; to_prec for fcvt */
        uint8_t prec = 0; /* prec (0/1) for binary/sqrt; from_prec for fcvt */
        uint8_t vd = 0;
        uint8_t vn = 0;
        uint8_t vm = 0;
        uint64_t pc = 0;
        std::vector<DirtyReg> dirty_snap;
    };
    std::vector<FpSlowOp> fp_slow_ops;
    bool failed = false;
    std::string failmsg;

    int lab_pic_entry = -1;
    int lab_fast_entry = -1;
    int lab_chain = -1;
    int lab_ret = -1;
    int lab_after = -1;
    int lab_slow_ld_tramp = -1;
    int lab_slow_st_tramp = -1;
    int lab_hwmmu_abort_tramp = -1;

    int64_t tlbStateDisp(uint64_t field_off) const
    {
        const uint64_t mode_idx = (P.mmu_mode >= 1u && P.mmu_mode <= 3u) ? (P.mmu_mode - 1u) : 0u;
        const uint64_t base_shift = mode_idx * kTlbTableStride;
        return static_cast<int64_t>(field_off) - static_cast<int64_t>(base_shift);
    }

    void fail(const std::string &m)
    {
        if (!failed) {
            failed = true;
            failmsg = m;
        }
    }
    bool helper(const char *nm, uint64_t &addr)
    {
        auto it = symcache.find(nm);
        if (it != symcache.end()) {
            addr = it->second;
            return true;
        }
        if (!P.resolve_symbol) {
            fail(std::string("missing resolver for ") + nm);
            return false;
        }
        uint64_t a = 0;
        if (!P.resolve_symbol(nm, &a) || a == 0) {
            fail(std::string("unresolved symbol ") + nm);
            return false;
        }
        symcache.emplace(nm, a);
        addr = a;
        return true;
    }

    bool inRam4(uint64_t a) const
    {
        return P.ram != nullptr && P.ram_size >= 4 && a >= P.ram_base &&
               (a - P.ram_base) <= (P.ram_size - 4);
    }
    bool fetch(uint64_t pc, uint32_t &word) const
    {
        if (P.mmu_on) {
            const uint64_t pa = (P.pa_page & ~0xfffULL) | (pc & 0xfffULL);
            if (inRam4(pa)) {
                memcpy(&word, P.ram + (pa - P.ram_base), 4);
                return true;
            }
            if (p2_read_phys_u32(pa, &word)) return true;
            word = static_cast<uint32_t>(xlt_host_probe_read(pa, 4));
            return true;
        }
        if (inRam4(pc)) {
            memcpy(&word, P.ram + (pc - P.ram_base), 4);
            return true;
        }
        word = static_cast<uint32_t>(xlt_host_probe_read(pc, 4));
        return true;
    }

    static bool opReg(const Insn &in, int idx, Gpr *gpr = nullptr, uint8_t *width = nullptr)
    {
        if (idx < 0 || idx >= static_cast<int>(in.operand_count)) return false;
        const Operand &o = in.operands[idx];
        if (o.kind != OperandKind::kReg || !o.reg.valid()) return false;
        if (gpr) *gpr = o.reg.gpr;
        if (width) *width = o.reg.width;
        return true;
    }
    static bool opImm(const Insn &in, int idx, uint64_t *imm = nullptr)
    {
        if (idx < 0 || idx >= static_cast<int>(in.operand_count)) return false;
        const Operand &o = in.operands[idx];
        if (o.kind != OperandKind::kImm) return false;
        if (imm) *imm = o.imm;
        return true;
    }
    static bool opVec(const Insn &in, int idx)
    {
        if (idx < 0 || idx >= static_cast<int>(in.operand_count)) return false;
        const Operand &o = in.operands[idx];
        return o.kind == OperandKind::kVec && o.vec < 32;
    }
    static bool opRegOrImm(const Insn &in, int idx)
    {
        if (idx < 0 || idx >= static_cast<int>(in.operand_count)) return false;
        const Operand &o = in.operands[idx];
        if (o.kind == OperandKind::kImm) return true;
        return o.kind == OperandKind::kReg && o.reg.valid();
    }
    static bool fpVecOk(const Insn &in, int idx)
    {
        if (idx < 0 || idx >= static_cast<int>(in.operand_count)) return false;
        const Operand &o = in.operands[idx];
        return o.kind == OperandKind::kVec &&
               (o.vec_width == 2 || o.vec_width == 4 || o.vec_width == 8);
    }
    static bool isFpFpcrOp(Opcode op)
    {
        switch (op) {
        case Opcode::kFcvt:
        case Opcode::kFadd:
        case Opcode::kFsub:
        case Opcode::kFmul:
        case Opcode::kFdiv:
        case Opcode::kFmin:
        case Opcode::kFmax:
        case Opcode::kFminnm:
        case Opcode::kFmaxnm:
        case Opcode::kFnmul:
        case Opcode::kFsqrt:
        case Opcode::kFrinta:
        case Opcode::kFrintn:
        case Opcode::kFrintp:
        case Opcode::kFrintm:
        case Opcode::kFrintz:
        case Opcode::kFrintx:
        case Opcode::kFrinti:
        case Opcode::kFrint32z:
        case Opcode::kFrint32x:
        case Opcode::kFrint64z:
        case Opcode::kFrint64x:
        case Opcode::kFmadd:
        case Opcode::kFmsub:
        case Opcode::kFnmadd:
        case Opcode::kFnmsub:
            return true;
        default:
            return false;
        }
    }
    static bool isFpSideEffectFlagOp(const Insn &x)
    {
        switch (x.opcode) {
        case Opcode::kScvtf:
        case Opcode::kUcvtf:
        case Opcode::kFcvtzs:
        case Opcode::kFcvtzu:
        case Opcode::kFmin:
        case Opcode::kFmax:
        case Opcode::kFminnm:
        case Opcode::kFmaxnm:
        case Opcode::kFrinta:
        case Opcode::kFrintn:
        case Opcode::kFrintp:
        case Opcode::kFrintm:
        case Opcode::kFrintz:
        case Opcode::kFrintx:
        case Opcode::kFrinti:
        case Opcode::kFrint32z:
        case Opcode::kFrint32x:
        case Opcode::kFrint64z:
        case Opcode::kFrint64x:
        case Opcode::kFjcvtzs:
            return true;
        case Opcode::kFcvt:
            return !(x.operand_count >= 2 && x.operands[1].vec_width == 4 &&
                     x.operands[0].vec_width == 8);
        default:
            return false;
        }
    }
    static bool isFpFlagOp(Opcode op)
    {
        switch (op) {
        case Opcode::kScvtf:
        case Opcode::kUcvtf:
        case Opcode::kFcvtzs:
        case Opcode::kFcvtzu:
        case Opcode::kFcvt:
        case Opcode::kFadd:
        case Opcode::kFsub:
        case Opcode::kFmul:
        case Opcode::kFdiv:
        case Opcode::kFmin:
        case Opcode::kFmax:
        case Opcode::kFminnm:
        case Opcode::kFmaxnm:
        case Opcode::kFnmul:
        case Opcode::kFsqrt:
        case Opcode::kFrinta:
        case Opcode::kFrintn:
        case Opcode::kFrintp:
        case Opcode::kFrintm:
        case Opcode::kFrintz:
        case Opcode::kFrintx:
        case Opcode::kFrinti:
        case Opcode::kFrint32z:
        case Opcode::kFrint32x:
        case Opcode::kFrint64z:
        case Opcode::kFrint64x:
        case Opcode::kFmadd:
        case Opcode::kFmsub:
        case Opcode::kFnmadd:
        case Opcode::kFnmsub:
        case Opcode::kFjcvtzs:
            return true;
        default:
            return false;
        }
    }
    static bool isMmuCtl(uint32_t sr)
    {
        return sr == 0xc080 || sr == 0xc100 || sr == 0xc101 || sr == 0xc102 || sr == 0xc600;
    }
    static bool isJitCtl(uint32_t sr)
    {
        switch (sr) {
        case 0xc510: case 0xda11: case 0xc213: case 0xda13: case 0xc661: case 0xc65d:
        case 0xc667: case 0xc230: case 0xdf10: case 0xdf11: case 0xdf12: case 0xdf18:
        case 0xdf19: case 0xdf1a:
            return true;
        default:
            return false;
        }
    }
    static bool sizeSingleOk(uint8_t aw)
    {
        return aw == 1 || aw == 2 || aw == 4 || aw == 8;
    }
    static bool sizePairOk(uint8_t aw)
    {
        return aw == 4 || aw == 8;
    }
    bool msrEndsBlock(const Insn &in) const
    {
        if (in.opcode != Opcode::kMsr || in.operand_count < 1) return false;
        const Operand &d = in.operands[0];
        if (d.kind == OperandKind::kPstate) {
            if (P.hw_mmu && in.operand_count == 2 && in.operands[1].kind == OperandKind::kImm) {
                /* DAIFSet/DAIFClr/DIT write ctrl->pstate inline. They may stay
                 * inside the KVM chain without a block exit because the chain
                 * trampoline tests hw_irq_pending against PSTATE on every hop
                 * (see lHwChain).  Only SPSel needs the helper/exit path. */
                const uint16_t ps = d.pstate;
                static const bool no_spsel_b1 = std::getenv("XLT_HWMMU_NO_SPSEL") != nullptr;
                if (ps == 0x05u && !no_spsel_b1) return false;
                if (ps == 0x1eu || ps == 0x1fu || ps == 0x1au || ps == 0x04u) return false;
            }
            return true;
        }
        if (d.kind != OperandKind::kSysReg) return false;
        if (P.hw_mmu && in.operand_count == 2 && in.operands[1].kind == OperandKind::kReg) {
            const uint32_t sr = d.sysreg;
            static const bool no_ssbs_b1 = std::getenv("XLT_HWMMU_NO_SSBS") != nullptr;
            static const bool no_f7d_b1 = std::getenv("XLT_HWMMU_NO_F7D") != nullptr;
            static const bool no_pan_b1 = std::getenv("XLT_HWMMU_NO_PAN") != nullptr;
            if (sr == 0xda11u) return false; /* DAIF: inline, trampoline checks pending */
            if ((sr == 0xc213u || sr == 0xda13u) && !no_pan_b1)
                return false; /* PAN: inline pstate update + int80 SWITCH_VIEW */
            if (sr == 0xdf18u) {
                static const bool no_tval_b = std::getenv("XLT_HWMMU_NO_CNTVTVAL") != nullptr;
                if (!no_tval_b) return false; /* CNTV_TVAL: defer host cval apply to exit */
            }
            static const bool no_da16_b1 = std::getenv("XLT_HWMMU_NO_DA16") != nullptr;
            static const bool no_da21_b1 = std::getenv("XLT_HWMMU_NO_DA21") != nullptr;
            if (sr == 0xda16u && !no_ssbs_b1 && !no_da16_b1) return false;
            if (sr == 0xda21u && !no_ssbs_b1 && !no_da21_b1) return false;
            if (sr >= 0xf7d0u && sr <= 0xf7d7u && !no_f7d_b1)
                return false;
            if (P.mmu_mode != 3u &&
                (sr == 0xc101u || sr == 0xc681u || sr == 0xf788u ||
                 sr == 0xf78du || sr == 0xf78eu))
                return false;
        }
        if (isMmuCtl(d.sysreg)) return true;
        return P.mmu_on && isJitCtl(d.sysreg);
    }
    bool hwmmuSysregFormOk(const Insn &in) const
    {
        if (in.operand_count != 2) return false;
        if (in.opcode == Opcode::kMsr)
            return in.operands[0].kind == OperandKind::kSysReg &&
                   in.operands[1].kind == OperandKind::kReg;
        if (in.opcode == Opcode::kMrs)
            return opReg(in, 0) && in.operands[1].kind == OperandKind::kSysReg;
        return false;
    }
    bool hwmmuMsrInline(const Insn &in) const
    {
        static const bool no_inline_sys = std::getenv("XLT_HWMMU_NO_INLINE_SYS") != nullptr;
        if (no_inline_sys) return false;
        static const bool no_spsel_b1 = std::getenv("XLT_HWMMU_NO_SPSEL") != nullptr;
        static const bool no_ssbs_b1 = std::getenv("XLT_HWMMU_NO_SSBS") != nullptr;
        static const bool no_f7d_b1 = std::getenv("XLT_HWMMU_NO_F7D") != nullptr;
        static const bool no_inl_dit = std::getenv("XLT_HWMMU_NO_DIT") != nullptr;
        static const bool no_inl_cntvtval = std::getenv("XLT_HWMMU_NO_CNTVTVAL") != nullptr;
        static const bool no_inl_uao = std::getenv("XLT_HWMMU_NO_UAO") != nullptr;
        static const bool no_inl_pan = std::getenv("XLT_HWMMU_NO_PAN") != nullptr;
        static const bool no_inl_elr = std::getenv("XLT_HWMMU_NO_ELR") != nullptr;
        if (in.operand_count == 2 && in.operands[0].kind == OperandKind::kPstate &&
            in.operands[1].kind == OperandKind::kImm) {
            const uint16_t ps = in.operands[0].pstate;
            if (ps == 0x1eu || ps == 0x1fu || ps == 0x1au) return true;
            if (ps == 0x04u) return !no_inl_pan;
            return ps == 0x05u && !no_spsel_b1;
        }
        if (!hwmmuSysregFormOk(in)) return false;
        const uint32_t sr = static_cast<uint32_t>(in.operands[0].sysreg);
        if (sr == 0xda10u || sr == 0xde82u) return true;
        if (sr == 0xda20u) return true;
        if (sr == 0xda11u) return true;
        static const bool no_da16_b1 = std::getenv("XLT_HWMMU_NO_DA16") != nullptr;
        static const bool no_da21_b1 = std::getenv("XLT_HWMMU_NO_DA21") != nullptr;
        if (sr == 0xda16u && !no_ssbs_b1 && !no_da16_b1) return true;
        if (sr == 0xda21u && !no_ssbs_b1 && !no_da21_b1) return true;
        if (sr >= 0xf7d0u && sr <= 0xf7d7u && !no_f7d_b1) return true;
        if (P.mmu_mode != 3u && (sr == 0xde83u || sr == 0xc684u)) return true;
        if (sr == 0xda15u) return !no_inl_dit;
        if (sr == 0xdf18u) return !no_inl_cntvtval;
        if (sr == 0xc214u) return !no_inl_uao;
        if (P.mmu_mode != 3u &&
            (((sr == 0xc213u || sr == 0xda13u) && !no_inl_pan) ||
             ((sr == 0xc201u || sr == 0xc200u || sr == 0xc208u) && !no_inl_elr)))
            return true;
        if (P.mmu_mode != 3u &&
            (sr == 0xc101u || sr == 0xc681u || sr == 0xf788u ||
             sr == 0xf78du || sr == 0xf78eu || sr == 0xf798u || sr == 0xf799u))
            return true;
        return false;
    }
    bool hwmmuMrsInline(const Insn &in) const
    {
        static const bool no_inline_sys = std::getenv("XLT_HWMMU_NO_INLINE_SYS") != nullptr;
        if (no_inline_sys) return false;
        static const bool no_da16_b1 = std::getenv("XLT_HWMMU_NO_DA16") != nullptr;
        static const bool no_ssbs_b1 = std::getenv("XLT_HWMMU_NO_SSBS") != nullptr;
        static const bool no_inl_cntvct = std::getenv("XLT_HWMMU_NO_CNTVCT") != nullptr;
        static const bool no_inl_cntvctl = std::getenv("XLT_HWMMU_NO_CNTVCTL") != nullptr;
        static const bool no_inl_dit = std::getenv("XLT_HWMMU_NO_DIT") != nullptr;
        static const bool no_inl_pan = std::getenv("XLT_HWMMU_NO_PAN") != nullptr;
        static const bool no_inl_uao = std::getenv("XLT_HWMMU_NO_UAO") != nullptr;
        if (!hwmmuSysregFormOk(in)) return false;
        const uint32_t sr = static_cast<uint32_t>(in.operands[1].sysreg);
        switch (sr) {
        case 0xda10u: case 0xde82u: case 0xde83u: case 0xdf00u:
        case 0xd801u: case 0xd807u: case 0xda20u: case 0xda21u: case 0xda16u:
            if (no_da16_b1 || no_ssbs_b1) return false;
            return true;
        case 0xdf02u: return !no_inl_cntvct;
        case 0xdf19u: return !no_inl_cntvctl;
        case 0xda15u: return !no_inl_dit;
        case 0xc608u: return P.mmu_mode != 3u;
        case 0xf788u: case 0xf78au: case 0xf78du: case 0xf78eu:
        case 0xf798u: case 0xf799u: case 0xf7c1u: case 0xf7c2u:
        case 0xf7d0u: case 0xf7d1u: case 0xf7d2u: case 0xf7d3u:
        case 0xf7d4u: case 0xf7d5u: case 0xf7d6u: case 0xf7d7u:
            return true;
        case 0xc213u: return P.mmu_mode != 3u && !no_inl_pan;
        case 0xc214u: return P.mmu_mode != 3u && !no_inl_uao;
        case 0xc684u: case 0xc208u: case 0xc201u: case 0xc200u:
        case 0xc681u: case 0xc290u: case 0xc300u: case 0xc3a0u:
        case 0xc005u: case 0xc600u: case 0xc080u: case 0xc100u:
        case 0xc101u: case 0xc102u: case 0xc510u: case 0xc212u:
        case 0xda11u: case 0xc210u: case 0xf7c0u:
            return P.mmu_mode != 3u;
        default:
            return false;
        }
    }
    bool blockEnding(const Insn &in) const
    {
        if (in.opcode == Opcode::kMsr) {
            if (P.hw_mmu && P.mmu_on && hwmmuSysregFormOk(in) && !hwmmuMsrInline(in))
                return true; /* cold sysreg: block-ending cold abort to host P2 */
            return msrEndsBlock(in);
        }
        if (in.opcode == Opcode::kMrs) {
            return P.hw_mmu && P.mmu_on && hwmmuSysregFormOk(in) && !hwmmuMrsInline(in);
        }
        if (!P.mmu_on) return false;
        switch (in.opcode) {
        case Opcode::kWfe:
        case Opcode::kWfi:
        case Opcode::kSvc:
        case Opcode::kBrk:
        case Opcode::kEret:
        case Opcode::kGxfEnter:
        case Opcode::kGxfExit:
            return true;
        case Opcode::kAt:
            return !P.hw_mmu;
        case Opcode::kIc:
            /* hw_mmu: IC IVAU batches deduplicated 4K pages in Ring-3 and flushes
             * on DSB/ISB/SVC/ERET/GENTER/GEXIT or queue full. IC IALLU stays block-ending. */
            return !(P.hw_mmu && (in.raw & 0xffffffe0u) == 0xd50b7520u);
        case Opcode::kTlbi:
            return !P.hw_mmu;
        default:
            return false;
        }
    }

    bool supported(const Insn &in) const
    {
        if (in.unsupported) return false;
        if (in.pac_auth && in.opcode != Opcode::kBr && in.opcode != Opcode::kBlr &&
            in.opcode != Opcode::kLdr)
            return false;
        if (P.hw_mmu) {
            static const bool no_inl_cntvct = std::getenv("XLT_HWMMU_NO_CNTVCT") != nullptr;
            static const bool no_inl_cntvctl = std::getenv("XLT_HWMMU_NO_CNTVCTL") != nullptr;
            static const bool no_inl_dit = std::getenv("XLT_HWMMU_NO_DIT") != nullptr;
            static const bool no_inl_cntvtval = std::getenv("XLT_HWMMU_NO_CNTVTVAL") != nullptr;
            static const bool no_inl_pan = std::getenv("XLT_HWMMU_NO_PAN") != nullptr;
            static const bool no_inl_uao = std::getenv("XLT_HWMMU_NO_UAO") != nullptr;
            static const bool no_inl_elr = std::getenv("XLT_HWMMU_NO_ELR") != nullptr;
            static const bool no_lse_b1 = std::getenv("XLT_HWMMU_NO_LSE") != nullptr;
            if (no_lse_b1 && (in.opcode == Opcode::kLseAt || in.opcode == Opcode::kLseCas ||
                              in.opcode == Opcode::kLseCasP))
                return false;
            /* M9.2: KVM Ring-3 blocks must contain ONLY pure Ring-3-native instructions
             * (zero host C++ helper calls). Any instruction requiring host C++ runtime
             * cleanly terminates/defers so host handles it with zero wasted VM-Exits. */
            switch (in.opcode) {
            case Opcode::kIc:
                return true; /* KVM-native IC IVAU/IALLU via ring-3 HCALL */
            case Opcode::kSvc:
                return true; /* KVM-native ring-3 HCALL + INT80 SWITCH_VIEW, 0 VM-exit */
            case Opcode::kEret:
                return true;
            case Opcode::kGxfEnter:
            case Opcode::kGxfExit:
                return true;
            case Opcode::kSev:
            case Opcode::kSevl:
            case Opcode::kWfe:
            case Opcode::kWfi:
                return true; /* KVM-native event register / wait abort */
            case Opcode::kTlbi:
                return true; /* KVM-native TLBI via ring-3 HCALL */
            case Opcode::kBrk:
                return false;
            case Opcode::kAt:
                return true; /* cold-abort terminator -> host P2 step_one (AT) */
            case Opcode::kMsr: {
                if (hwmmuMsrInline(in)) return true;
                if (hwmmuSysregFormOk(in)) return true; /* cold-abort -> host P2 */
                return false;
            }
            case Opcode::kClrex:
            case Opcode::kLdxr:
            case Opcode::kLdaxr:
            case Opcode::kStxr:
            case Opcode::kStlxr: {
                static const bool no_excl_b1 = std::getenv("XLT_HWMMU_NO_EXCL") != nullptr;
                if (no_excl_b1) return false;
                break;
            }
            case Opcode::kLseCasP:
                return true;
            case Opcode::kLdxp:
            case Opcode::kLdaxp:
            case Opcode::kStxp:
            case Opcode::kStlxp:
                return false;
            case Opcode::kMrs: {
                if (!hwmmuSysregFormOk(in)) return false;
                return true; /* inline, or cold-abort terminator -> host P2 */
            }
            case Opcode::kLseAt:
                if (in.lse_op > 8u) return false;
                break;
            default:
                break;
            }
            static const bool no_vec_b1 = std::getenv("XLT_HWMMU_NO_VEC") != nullptr;
            if (no_vec_b1) {
                switch (in.opcode) {
                case Opcode::kVecLdrLit:
                case Opcode::kVecAdd: case Opcode::kVecSub:
                case Opcode::kVecMinMax: case Opcode::kVecMinMaxP:
                case Opcode::kVecMul: case Opcode::kVecWideAddSub:
                case Opcode::kVecAddhn: case Opcode::kVecShiftReg:
                case Opcode::kVecSat: case Opcode::kVecAbdAba:
                case Opcode::kVecZip: case Opcode::kVecPmull:
                case Opcode::kVecNeg: case Opcode::kVecAbs:
                case Opcode::kVecNarrow: case Opcode::kVecReduce:
                case Opcode::kVecAdalp: case Opcode::kVecCnt:
                case Opcode::kVecRbit: case Opcode::kVecSqUnary:
                case Opcode::kVecRev: case Opcode::kVecShiftImm:
                case Opcode::kVecWidenShift: case Opcode::kVecMulWide:
                case Opcode::kVecCmp: case Opcode::kVecTbl:
                case Opcode::kVecAddp: case Opcode::kVecCrypto:
                case Opcode::kVecCrypto4: case Opcode::kVecOrrImm:
                case Opcode::kVecBicImm: case Opcode::kVecLdStruct:
                case Opcode::kVecStStruct:
                    return false;
                case Opcode::kDup:
                    if (in.vec_op == 1) return false;
                    break;
                default:
                    break;
                }
            }
        }
        switch (in.opcode) {
        case Opcode::kNop:
        case Opcode::kSev:
        case Opcode::kSevl:
        case Opcode::kYield:
        case Opcode::kIsb:
        case Opcode::kDsb:
        case Opcode::kDmb:
        case Opcode::kWfe:
        case Opcode::kWfi:
        case Opcode::kDc:
            return true;
        case Opcode::kSvc:
        case Opcode::kBrk:
        case Opcode::kAt:
        case Opcode::kEret:
        case Opcode::kTlbi:
        case Opcode::kIc:
            return P.mmu_on;
        case Opcode::kPacga:
            return in.operand_count >= 3 && opReg(in, 0) && opReg(in, 1) && opReg(in, 2);
        case Opcode::kRbit:
            return in.operand_count == 2 && opReg(in, 0) && opReg(in, 1);
        case Opcode::kMov:
        case Opcode::kMovz:
        case Opcode::kMovn:
            return opReg(in, 0) && opRegOrImm(in, 1);
        case Opcode::kMovk:
            return opReg(in, 0) && opImm(in, 1);
        case Opcode::kAdd:
        case Opcode::kSub:
        case Opcode::kAdc:
        case Opcode::kSbc:
        case Opcode::kMul:
        case Opcode::kSmulh:
        case Opcode::kUmulh:
        case Opcode::kSdiv:
        case Opcode::kUdiv:
        case Opcode::kAnd:
        case Opcode::kOrr:
        case Opcode::kEor:
        case Opcode::kOrn:
        case Opcode::kBic:
        case Opcode::kEon:
            if (!opReg(in, 0)) return false;
            if (in.opcode == Opcode::kAnd || in.opcode == Opcode::kOrr || in.opcode == Opcode::kEor ||
                in.opcode == Opcode::kOrn || in.opcode == Opcode::kBic || in.opcode == Opcode::kEon)
                return opReg(in, 1) && opRegOrImm(in, 2);
            if (in.opcode == Opcode::kAdc || in.opcode == Opcode::kSbc || in.opcode == Opcode::kMul ||
                in.opcode == Opcode::kSmulh || in.opcode == Opcode::kUmulh ||
                in.opcode == Opcode::kSdiv || in.opcode == Opcode::kUdiv)
                return opReg(in, 1) && opReg(in, 2);
            return opReg(in, 1) && opRegOrImm(in, 2);
        case Opcode::kMadd:
        case Opcode::kMsub:
            return opReg(in, 0) && opReg(in, 1) && opReg(in, 2) && opReg(in, 3);
        case Opcode::kCmp:
        case Opcode::kCmn:
        case Opcode::kNeg:
            return opReg(in, 0) && opRegOrImm(in, 1);
        case Opcode::kMvn:
            if (in.operand_count == 2 && in.operands[0].kind == OperandKind::kVec &&
                in.operands[1].kind == OperandKind::kVec)
                return true;
            return opReg(in, 0) && opRegOrImm(in, 1);
        case Opcode::kTst:
            return opReg(in, 0) && opRegOrImm(in, 1);
        case Opcode::kLsl:
        case Opcode::kLsr:
        case Opcode::kAsr:
        case Opcode::kRor:
            return opReg(in, 0) && opReg(in, 1) && opRegOrImm(in, 2);
        case Opcode::kUbfm:
        case Opcode::kSbfm:
        case Opcode::kBfm:
        case Opcode::kUbfx:
        case Opcode::kSbfx:
        case Opcode::kBfxil:
            return opReg(in, 0) && opReg(in, 1) && opImm(in, 2) && opImm(in, 3);
        case Opcode::kExtr:
            return opReg(in, 0) && opReg(in, 1) && opReg(in, 2) && opImm(in, 3);
        case Opcode::kClz:
        case Opcode::kCls:
        case Opcode::kRev:
        case Opcode::kRev16:
        case Opcode::kRev32:
            return opReg(in, 0) && opReg(in, 1);
        case Opcode::kCsel:
        case Opcode::kCsinc:
        case Opcode::kCsinv:
        case Opcode::kCsneg:
            return opReg(in, 0) && opReg(in, 1) && opReg(in, 2);
        case Opcode::kCset:
        case Opcode::kCsetm:
            return opReg(in, 0);
        case Opcode::kCinc:
        case Opcode::kCinv:
        case Opcode::kCneg:
            return opReg(in, 0) && opReg(in, 1);
        case Opcode::kCcmp:
        case Opcode::kCcmn:
            return opReg(in, 0) && opRegOrImm(in, 1) && opImm(in, 2);
        case Opcode::kAdr:
        case Opcode::kAdrp:
            return opReg(in, 0) && opImm(in, 1);
        case Opcode::kB:
        case Opcode::kBl:
        case Opcode::kBCond:
            return in.has_target;
        case Opcode::kBr:
        case Opcode::kBlr:
            return opReg(in, 0);
        case Opcode::kRet:
            return in.operand_count == 0 || opReg(in, 0);
        case Opcode::kCbz:
        case Opcode::kCbnz:
            return opReg(in, 0) && in.has_target;
        case Opcode::kTbz:
        case Opcode::kTbnz:
            return opReg(in, 0) && opImm(in, 1) && in.has_target;
        case Opcode::kLdr:
        case Opcode::kLdur:
            return opReg(in, 0) && in.operand_count >= 2 &&
                   (in.operands[1].kind == OperandKind::kMem || in.operands[1].kind == OperandKind::kImm);
        case Opcode::kStr:
        case Opcode::kStur:
            return opReg(in, 0) && in.operand_count >= 2 && in.operands[1].kind == OperandKind::kMem;
        case Opcode::kLdrb:
        case Opcode::kLdrh:
        case Opcode::kLdrsb:
        case Opcode::kLdrsh:
        case Opcode::kLdrsw:
        case Opcode::kLdurb:
        case Opcode::kLdurh:
        case Opcode::kLdursb:
        case Opcode::kLdursh:
        case Opcode::kLdursw:
            return opReg(in, 0) && in.operand_count >= 2 &&
                   (in.operands[1].kind == OperandKind::kMem || in.operands[1].kind == OperandKind::kImm);
        case Opcode::kStrb:
        case Opcode::kStrh:
        case Opcode::kSturb:
        case Opcode::kSturh:
            return opReg(in, 0) && in.operand_count >= 2 && in.operands[1].kind == OperandKind::kMem;
        case Opcode::kLdp:
        case Opcode::kStp:
        case Opcode::kLdpsw:
            return opReg(in, 0) && opReg(in, 1) && in.operand_count >= 3 &&
                   in.operands[2].kind == OperandKind::kMem;
        case Opcode::kVecLd: {
            if (!direct_vecld) return false;
            if (in.operand_count < 2 || !opVec(in, 0)) return false;
            const bool pair = in.access_count == 2;
            if (pair) {
                if (!opVec(in, 1)) return false;
                if (in.operand_count < 3 || in.operands[2].kind != OperandKind::kMem) return false;
                return in.access_width == 4 || in.access_width == 8 || in.access_width == 16;
            }
            if (in.operands[1].kind != OperandKind::kMem) return false;
            const unsigned w = in.access_width ? in.access_width : 16;
            return w == 1 || w == 2 || w == 4 || w == 8 || w == 16;
        }
        case Opcode::kVecSt: {
            if (in.operand_count < 2 || !opVec(in, 0)) return false;
            const bool pair = in.access_count == 2;
            if (pair) {
                if (!opVec(in, 1)) return false;
                if (in.operand_count < 3 || in.operands[2].kind != OperandKind::kMem) return false;
                return in.access_width == 4 || in.access_width == 8 || in.access_width == 16;
            }
            if (in.operands[1].kind != OperandKind::kMem) return false;
            const unsigned w = in.access_width ? in.access_width : 16;
            return w == 1 || w == 2 || w == 4 || w == 8 || w == 16;
        }
        case Opcode::kVecLdrLit: {
            if (!P.hw_mmu || in.operand_count < 2 || !opVec(in, 0)) return false;
            bool has_imm = false;
            for (unsigned i = 1; i < in.operand_count; i++)
                if (in.operands[i].kind == OperandKind::kImm) has_imm = true;
            if (!has_imm) return false;
            const unsigned w = in.access_width ? in.access_width : 16;
            return w == 1 || w == 2 || w == 4 || w == 8 || w == 16;
        }
        case Opcode::kVecMovi:
        case Opcode::kVecMvni:
        case Opcode::kVecFmovImm:
            return in.operand_count == 2 && opVec(in, 0) && opImm(in, 1) &&
                   in.access_width >= 1 && in.access_width <= 8 && in.access_count >= 1;
        case Opcode::kVecCopy:
            return in.operand_count == 2 && opVec(in, 0) && opVec(in, 1);
        case Opcode::kVecAnd:
        case Opcode::kVecOrr:
        case Opcode::kVecEor:
        case Opcode::kVecBic:
        case Opcode::kVecOrn:
        case Opcode::kVecBsl:
        case Opcode::kVecBit:
        case Opcode::kVecBif:
            return in.operand_count == 3 && opVec(in, 0) && opVec(in, 1) && opVec(in, 2);
        case Opcode::kVecExt:
            return in.operand_count == 4 && opVec(in, 0) && opVec(in, 1) && opVec(in, 2) &&
                   opImm(in, 3);
        case Opcode::kVecAdd:
        case Opcode::kVecSub:
        case Opcode::kVecMinMax:
        case Opcode::kVecMinMaxP:
        case Opcode::kVecMul:
        case Opcode::kVecWideAddSub:
        case Opcode::kVecAddhn:
        case Opcode::kVecShiftReg:
        case Opcode::kVecSat:
        case Opcode::kVecAbdAba:
        case Opcode::kVecZip:
        case Opcode::kVecPmull:
            return P.hw_mmu && in.operand_count == 3 && opVec(in, 0) && opVec(in, 1) && opVec(in, 2);
        case Opcode::kVecNeg:
        case Opcode::kVecAbs:
        case Opcode::kVecNarrow:
        case Opcode::kVecReduce:
        case Opcode::kVecAdalp:
        case Opcode::kVecCnt:
        case Opcode::kVecRbit:
        case Opcode::kVecSqUnary:
        case Opcode::kVecRev:
            return P.hw_mmu && in.operand_count == 2 && opVec(in, 0) && opVec(in, 1);
        case Opcode::kVecShiftImm:
        case Opcode::kVecWidenShift:
            return P.hw_mmu && in.operand_count == 3 && opVec(in, 0) && opVec(in, 1) && opImm(in, 2);
        case Opcode::kVecMulWide:
            return P.hw_mmu && in.operand_count == 3 && opVec(in, 0) && opVec(in, 1) && opVec(in, 2);
        case Opcode::kVecCmp:
            return P.hw_mmu && in.operand_count == 3 && opVec(in, 0) && opVec(in, 1) &&
                   (opVec(in, 2) || opImm(in, 2));
        case Opcode::kVecTbl: {
            if (!P.hw_mmu || in.operand_count < 3 || in.operand_count > 6) return false;
            for (int i = 0; i < in.operand_count; ++i)
                if (!opVec(in, i)) return false;
            return true;
        }
        case Opcode::kVecAddp:
            if (!P.hw_mmu) return false;
            if (in.vec_op == 1)
                return in.operand_count == 2 && opVec(in, 0) && opVec(in, 1);
            return in.operand_count == 3 && opVec(in, 0) && opVec(in, 1) && opVec(in, 2);
        case Opcode::kVecCrypto:
            if (!P.hw_mmu || (in.operand_count != 2 && in.operand_count != 3)) return false;
            for (int i = 0; i < in.operand_count; ++i)
                if (!opVec(in, i)) return false;
            return true;
        case Opcode::kVecCrypto4:
            return P.hw_mmu && in.operand_count == 4 && opVec(in, 0) && opVec(in, 1) &&
                   opVec(in, 2) && opVec(in, 3);
        case Opcode::kVecOrrImm:
        case Opcode::kVecBicImm:
            return P.hw_mmu && in.operand_count == 2 && opVec(in, 0) && opImm(in, 1);
        case Opcode::kVecLdStruct:
        case Opcode::kVecStStruct: {
            if (!P.hw_mmu) return false;
            if (in.operand_count < 2 || in.operand_count > 6) return false;
            unsigned memidx = in.operand_count;
            for (unsigned i = 0; i < in.operand_count; ++i)
                if (in.operands[i].kind == OperandKind::kMem) { memidx = i; break; }
            if (memidx < 1 || memidx > 4 || memidx == in.operand_count) return false;
            /* Post-index forms put the immediate after the memory operand. */
            for (unsigned i = memidx + 1; i < in.operand_count; ++i)
                if (in.operands[i].kind != OperandKind::kImm) return false;
            const unsigned nvec = memidx;
            for (unsigned i = 0; i < nvec; ++i) {
                if (in.operands[i].kind != OperandKind::kVec) return false;
                if (in.operands[i].vec_width == 0) return false;
            }
            const unsigned eb = in.access_width, lanes = in.access_count;
            if (eb != 1u && eb != 2u && eb != 4u && eb != 8u) return false;
            if (lanes < 1u || lanes * eb > 16u) return false;
            if (in.vec_op < 1u || in.vec_op > 4u) return false;
            const bool lane_form = in.operands[0].vec_index >= 0;
            if (lane_form && in.opcode == Opcode::kVecLdStruct) {
                for (unsigned i = 0; i < nvec; ++i)
                    if (in.operands[i].vec_index < 0) return false;
            }
            const unsigned bytes = (in.vec_replicate || lane_form) ? nvec * eb : nvec * lanes * eb;
            if (bytes > 64u) return false;
            return true;
        }
        case Opcode::kDup:
            if (in.operand_count != 2 || !opVec(in, 0)) return false;
            if (in.access_width < 1 || in.access_width > 8 || in.access_count < 1 ||
                in.access_count * in.access_width > 16)
                return false;
            if (in.vec_op == 1) return opVec(in, 1) && in.operands[1].vec_index >= 0;
            return opReg(in, 1);
        case Opcode::kIns: {
            if (in.operand_count != 2 || !opVec(in, 0) || in.operands[0].vec_index < 0)
                return false;
            const unsigned w = in.operands[0].vec_width;
            if (w != 1u && w != 2u && w != 4u && w != 8u)
                return false;
            if (static_cast<unsigned>(in.operands[0].vec_index) * w + w > 16u)
                return false;
            if (in.operands[1].kind == OperandKind::kVec) {
                return in.operands[1].vec_width == w && in.operands[1].vec_index >= 0 &&
                       static_cast<unsigned>(in.operands[1].vec_index) * w + w <= 16u;
            }
            return in.operands[1].kind == OperandKind::kReg && in.operands[1].reg.valid();
        }
        case Opcode::kUmov:
        case Opcode::kSmov: {
            if (in.operand_count != 2 || !opReg(in, 0) || !opVec(in, 1) ||
                in.operands[1].vec_index < 0)
                return false;
            const unsigned w = in.operands[1].vec_width;
            if (w != 1u && w != 2u && w != 4u && w != 8u)
                return false;
            return static_cast<unsigned>(in.operands[1].vec_index) * w + w <= 16u;
        }
        case Opcode::kFmov:
            if (in.vec_lanes || in.operand_count != 2) return false;
            if (fpVecOk(in, 0)) {
                if (fpVecOk(in, 1)) return true;
                if (in.operands[1].kind == OperandKind::kReg && in.operands[1].reg.valid()) return true;
                return in.operands[1].kind == OperandKind::kImm;
            }
            return opReg(in, 0) && fpVecOk(in, 1);
        case Opcode::kScvtf:
        case Opcode::kUcvtf:
            if (in.vec_lanes || in.operand_count < 2 || in.operand_count > 3) return false;
            if (in.operand_count == 3 && !opImm(in, 2)) return false;
            if (!fpVecOk(in, 0)) return false;
            if (fpVecOk(in, 1)) return in.access_width == 0 || sizePairOk(in.access_width) || in.access_width == 2;
            return opReg(in, 1);
        case Opcode::kFcvtzs:
        case Opcode::kFcvtzu:
            if (in.vec_lanes || in.operand_count < 2 || in.operand_count > 3) return false;
            if (in.operand_count == 3 && !opImm(in, 2)) return false;
            if (opReg(in, 0) && fpVecOk(in, 1)) return true;
            if (fpVecOk(in, 0) && fpVecOk(in, 1))
                return in.access_width == 0 || sizePairOk(in.access_width) || in.access_width == 2;
            return false;
        case Opcode::kFcvt:
            return !in.vec_lanes && in.operand_count == 2 && fpVecOk(in, 0) && fpVecOk(in, 1);
        case Opcode::kFabs:
        case Opcode::kFneg:
            if (in.vec_lanes) {
                if (in.operand_count != 2 || !fpVecOk(in, 0) || !fpVecOk(in, 1))
                    return false;
                const unsigned eb = in.operands[0].vec_width;
                return eb == 2u || eb == 4u || eb == 8u;
            }
            return in.operand_count == 2 && fpVecOk(in, 0) && fpVecOk(in, 1);
        case Opcode::kFsqrt:
        case Opcode::kFrinta:
        case Opcode::kFrintn:
        case Opcode::kFrintp:
        case Opcode::kFrintm:
        case Opcode::kFrintz:
        case Opcode::kFrintx:
        case Opcode::kFrinti:
        case Opcode::kFrint32z:
        case Opcode::kFrint32x:
        case Opcode::kFrint64z:
        case Opcode::kFrint64x:
            return !in.vec_lanes && in.operand_count == 2 && fpVecOk(in, 0) && fpVecOk(in, 1);
        case Opcode::kFadd:
        case Opcode::kFsub:
        case Opcode::kFmul:
        case Opcode::kFdiv:
        case Opcode::kFmin:
        case Opcode::kFmax:
        case Opcode::kFminnm:
        case Opcode::kFmaxnm:
        case Opcode::kFnmul:
            return !in.vec_lanes && in.operand_count == 3 && fpVecOk(in, 0) && fpVecOk(in, 1) &&
                   fpVecOk(in, 2);
        case Opcode::kFmadd:
        case Opcode::kFmsub:
        case Opcode::kFnmadd:
        case Opcode::kFnmsub:
            return !in.vec_lanes && in.operand_count == 4 && fpVecOk(in, 0) && fpVecOk(in, 1) &&
                   fpVecOk(in, 2) && fpVecOk(in, 3);
        case Opcode::kFcmp:
        case Opcode::kFcmpe:
            return !in.vec_lanes && in.operand_count == 2 && fpVecOk(in, 0) &&
                   (fpVecOk(in, 1) || opImm(in, 1));
        case Opcode::kFccmp:
        case Opcode::kFccmpe:
            return !in.vec_lanes && in.operand_count == 3 && fpVecOk(in, 0) && fpVecOk(in, 1) &&
                   opImm(in, 2);
        case Opcode::kFcsel:
            return !in.vec_lanes && in.operand_count == 3 && fpVecOk(in, 0) && fpVecOk(in, 1) &&
                   fpVecOk(in, 2);
        case Opcode::kFjcvtzs:
            return !in.vec_lanes && in.operand_count == 2 && opReg(in, 0) && fpVecOk(in, 1);
        case Opcode::kMrs:
            return in.operand_count == 2 && opReg(in, 0) && in.operands[1].kind == OperandKind::kSysReg;
        case Opcode::kMsr:
            if (in.operand_count != 2) return false;
            if (in.operands[0].kind != OperandKind::kPstate &&
                in.operands[0].kind != OperandKind::kSysReg)
                return false;
            return in.operands[1].kind == OperandKind::kImm ||
                   (in.operands[1].kind == OperandKind::kReg && in.operands[1].reg.valid());
        case Opcode::kLdxr:
        case Opcode::kLdaxr:
        case Opcode::kLdar:
        case Opcode::kLdapr:
            return P.mmu_on && in.operand_count >= 2 && opReg(in, 0) &&
                   in.operands[1].kind == OperandKind::kMem && sizeSingleOk(in.access_width);
        case Opcode::kStxr:
        case Opcode::kStlxr:
            return P.mmu_on && in.operand_count >= 3 && opReg(in, 0) && opReg(in, 1) &&
                   in.operands[2].kind == OperandKind::kMem && sizeSingleOk(in.access_width);
        case Opcode::kLdxp:
        case Opcode::kLdaxp:
            return P.mmu_on && in.operand_count >= 3 && opReg(in, 0) && opReg(in, 1) &&
                   in.operands[2].kind == OperandKind::kMem && sizePairOk(in.access_width);
        case Opcode::kStxp:
        case Opcode::kStlxp:
            return P.mmu_on && in.operand_count >= 4 && opReg(in, 0) && opReg(in, 1) && opReg(in, 2) &&
                   in.operands[3].kind == OperandKind::kMem && sizePairOk(in.access_width);
        case Opcode::kStlr:
            return P.mmu_on && in.operand_count >= 2 && opReg(in, 0) &&
                   in.operands[1].kind == OperandKind::kMem && sizeSingleOk(in.access_width);
        case Opcode::kClrex:
            return P.mmu_on;
        case Opcode::kLseAt:
            return P.mmu_on && in.operand_count >= 3 && opReg(in, 0) && opReg(in, 2) &&
                   in.operands[1].kind == OperandKind::kMem && sizeSingleOk(in.access_width);
        case Opcode::kLseCas:
            return P.mmu_on && in.operand_count >= 3 && opReg(in, 0) && opReg(in, 1) &&
                   in.operands[2].kind == OperandKind::kMem && sizeSingleOk(in.access_width);
        case Opcode::kLseCasP:
            return P.mmu_on && in.operand_count == 5 && opReg(in, 0) && opReg(in, 1) &&
                   opReg(in, 2) && opReg(in, 3) && in.operands[4].kind == OperandKind::kMem &&
                   sizePairOk(in.access_width);
        default:
            return false;
        }
    }

    void resolve_target(uint64_t target, uint64_t from_pc, Edge &out)
    {
        out = Edge{};
        if ((target & ~0xfffULL) != entry_page) {
            if (P.mmu_on) page_splits++;
            out.is_exit = true;
            out.target = target;
            out.chainable = true;
            return;
        }
        if ((target & 3) != 0) {
            out.is_exit = true;
            out.target = target;
            out.chainable = true;
            return;
        }
        auto it = bbmap.find(target);
        if (it != bbmap.end()) {
            out.is_exit = false;
            out.bb = it->second;
            out.target = target;
            out.backedge = (target <= from_pc);
            return;
        }
        if (bbs.size() >= 64 || total_decoded >= 128) {
            out.is_exit = true;
            out.target = target;
            out.chainable = true;
            return;
        }
        const int ni = static_cast<int>(bbs.size());
        bbs.push_back(BB{});
        bbs.back().insns.reserve(32);
        bbs.back().start = target;
        bb_label.push_back(E.label());
        bbmap[target] = ni;
        worklist.push_back(ni);
        out.is_exit = false;
        out.bb = ni;
        out.target = target;
        out.backedge = (target <= from_pc);
    }

    void finalize_term(int idx);

    bool discover()
    {
        bbs.reserve(16);
        bbs.push_back(BB{});
        bbs[0].insns.reserve(32);
        bbs[0].start = P.entry_pc;
        bb_label.push_back(E.label());
        bbmap[P.entry_pc] = 0;
        worklist.push_back(0);
        while (!worklist.empty()) {
            const int bi = worklist.back();
            worklist.pop_back();
            if (bbs[static_cast<size_t>(bi)].decoded) continue;
            bbs[static_cast<size_t>(bi)].decoded = true;
            BB &bb = bbs[static_cast<size_t>(bi)];
            uint64_t p = bb.start;
            bool done = false;
            while (!done) {
                if ((p & ~0xfffULL) != entry_page) {
                    if (P.mmu_on) page_splits++;
                    bb.term = TermKind::kExit;
                    bb.exit_pc = p;
                    bb.exit_chainable = true;
                    break;
                }
                uint32_t word = 0;
                if (!fetch(p, word)) {
                    if (bb.insns.empty() && bi == 0) {
                        fail("fetch failed at entry");
                        return false;
                    }
                    bb.term = TermKind::kExit;
                    bb.exit_pc = p;
                    bb.exit_chainable = true;
                    break;
                }
                const Insn in = decode(p, word);
                if (!supported(in)) {
                    if (bb.insns.empty() && bi == 0) {
                        if (out_ != nullptr) out_->fail_vecld = (in.opcode == Opcode::kVecLd);
                        char extra[48] = {};
                        if (in.opcode == Opcode::kMrs || in.opcode == Opcode::kMsr) {
                            const int si = (in.opcode == Opcode::kMrs) ? 1 : 0;
                            if (in.operand_count > si &&
                                in.operands[si].kind == OperandKind::kSysReg)
                                std::snprintf(extra, sizeof(extra), " sr=0x%x",
                                              (unsigned)in.operands[si].sysreg);
                            else if (in.operand_count > 0 &&
                                     in.operands[0].kind == OperandKind::kPstate)
                                std::snprintf(extra, sizeof(extra), " ps=0x%x oc=%u k1=%u",
                                              (unsigned)in.operands[0].pstate,
                                              (unsigned)in.operand_count,
                                              in.operand_count > 1 ? (unsigned)in.operands[1].kind : 99u);
                        } else if (in.opcode == Opcode::kVecLdStruct ||
                                   in.opcode == Opcode::kVecStStruct) {
                            std::snprintf(extra, sizeof(extra), " eb=%u lanes=%u n=%u op=%u rep=%u w=%u vi=%d",
                                          (unsigned)in.access_width, (unsigned)in.access_count,
                                          (unsigned)(in.operand_count ? in.operand_count - 1 : 0),
                                          (unsigned)in.vec_op, (unsigned)in.vec_replicate,
                                          in.operand_count ? (unsigned)in.operands[0].vec_width : 0u,
                                          in.operand_count ? (int)in.operands[0].vec_index : -1);
                        }
                        fail(std::string("unsupported entry instruction: ") + in.mnemonic + extra);
                        return false;
                    }
                    bb.term = TermKind::kExit;
                    bb.exit_pc = p;
                    bb.exit_chainable = true;
                    break;
                }
                bb.insns.push_back(in);
                switch (in.opcode) {
                case Opcode::kB:
                case Opcode::kBl:
                    bb.term = TermKind::kJmp;
                    done = true;
                    break;
                case Opcode::kBCond:
                case Opcode::kCbz:
                case Opcode::kCbnz:
                case Opcode::kTbz:
                case Opcode::kTbnz:
                    bb.term = TermKind::kCond;
                    done = true;
                    break;
                case Opcode::kBr:
                case Opcode::kBlr:
                case Opcode::kRet:
                    bb.term = TermKind::kDynamic;
                    done = true;
                    break;
                case Opcode::kIsb:
                    bb.term = TermKind::kIsb;
                    done = true;
                    break;
                case Opcode::kMsr:
                case Opcode::kMrs:
                case Opcode::kWfe:
                case Opcode::kWfi:
                case Opcode::kSvc:
                case Opcode::kBrk:
                case Opcode::kAt:
                case Opcode::kEret:
                case Opcode::kGxfEnter:
                case Opcode::kGxfExit:
                case Opcode::kTlbi:
                case Opcode::kIc:
                    if (blockEnding(in)) {
                        bb.term = TermKind::kExit;
                        bb.exit_pc = (in.opcode == Opcode::kMsr || in.opcode == Opcode::kTlbi ||
                                      in.opcode == Opcode::kIc)
                                         ? p + 4
                                         : p;
                        bb.exit_chainable =
                            P.hw_mmu && P.mmu_on &&
                            (in.opcode == Opcode::kIc ||
                             (in.opcode == Opcode::kMsr && hwmmuMsrInline(in)));
                        done = true;
                        break;
                    }
                    p += 4;
                    if ((p & ~0xfffULL) != entry_page) {
                        if (P.mmu_on) page_splits++;
                        bb.term = TermKind::kExit;
                        bb.exit_pc = p;
                        bb.exit_chainable = true;
                        done = true;
                    } else if (p - bb.start > run_cap_bytes) {
                        bb.term = TermKind::kExit;
                        bb.exit_pc = p;
                        bb.exit_chainable = true;
                        done = true;
                    }
                    break;
                default:
                    p += 4;
                    if ((p & ~0xfffULL) != entry_page) {
                        if (P.mmu_on) page_splits++;
                        bb.term = TermKind::kExit;
                        bb.exit_pc = p;
                        bb.exit_chainable = true;
                        done = true;
                    } else if (p - bb.start > run_cap_bytes) {
                        bb.term = TermKind::kExit;
                        bb.exit_pc = p;
                        bb.exit_chainable = true;
                        done = true;
                    }
                    break;
                }
            }
            total_decoded += bb.insns.size();
            finalize_term(bi);
        }
        for (const BB &b : bbs) {
            for (const Insn &x : b.insns) {
                if (!fp_used && isFpFlagOp(x.opcode)) {
                    fp_used = true;
                    first_fp_pc = x.pc;
                }
                if (isFpFpcrOp(x.opcode)) {
                    if (!fp_needs_fpcr) first_fp_pc = x.pc;
                    fp_needs_fpcr = true;
                }
                if (isFpSideEffectFlagOp(x)) {
                    fp_flags_possible = true;
                }
            }
        }
        if (!fp_fast_en) {
            fp_needs_fpcr = fp_used;
            fp_flags_possible = fp_used;
        }
        return true;
    }

    /* ---- register access ---- */
    static int regOff(Gpr g)
    {
        return static_cast<int>(g) * 8;
    }
    void readRegRef(const RegRef &rr, int dst)
    {
        if (!rr.valid() || rr.is_zero()) {
            E.mov_ri(false, dst, 0);
            return;
        }
        const bool q = (rr.width != 32);
        const int g = guestIdx(rr);
        if (regcache_active && g >= 0) {
            if (rc_consts[g].valid) {
                const uint64_t v = q ? rc_consts[g].val : (rc_consts[g].val & 0xffffffffULL);
                if (!q || v <= 0xffffffffULL) E.mov_ri(false, dst, v);
                else E.mov_ri(true, dst, v);
                return;
            }
            int si = rcFindSlot(g);
            if (si >= 0) {
                rc_slots[si].lru = ++rc_tick;
                if (rc_slots[si].host != dst || (!q && !rc_slots[si].zero_ext32))
                    E.mov_rr(q, dst, rc_slots[si].host);
                return;
            }
            if (rcShouldCache(g)) {
                si = rcAllocSlot(g);
                if (si >= 0) {
                    RcSlot &s = rc_slots[si];
                    s.guest = static_cast<int8_t>(g);
                    s.dirty = false;
                    s.zero_ext32 = false;
                    s.lru = ++rc_tick;
                    E.mov_rmem(true, s.host, R15, guestOff(g));
                    E.mov_rr(q, dst, s.host);
                    return;
                }
            }
        }
        const int off = rr.is_sp() ? static_cast<int>(kCpuSpOff) : regOff(rr.gpr);
        E.mov_rmem(q, dst, R15, off);
    }
    void writeRegRef(const RegRef &rr, int src)
    {
        if (!rr.valid() || rr.is_zero()) return;
        const int g = guestIdx(rr);
        if (rr.is_sp()) sp_written = true;
        if (regcache_active && g >= 0) {
            rc_consts[g] = RcConst{};
            int si = rcFindSlot(g);
            if (si < 0 && rcShouldCache(g)) {
                si = rcAllocSlot(g);
                if (si >= 0) rc_slots[si].guest = static_cast<int8_t>(g);
            }
            if (si >= 0) {
                RcSlot &s = rc_slots[si];
                const bool w32 = (rr.width == 32);
                if (s.host != src || w32) E.mov_rr(!w32, s.host, src);
                s.dirty = true;
                s.zero_ext32 = w32;
                s.lru = ++rc_tick;
                return;
            }
        }
        if (rr.width == 32) {
            E.mov_rr(false, src, src);
        }
        const int off = rr.is_sp() ? static_cast<int>(kCpuSpOff) : regOff(rr.gpr);
        E.mov_mreg(true, R15, off, src);
    }
    void truncReg(int reg, bool w)
    {
        if (w) E.mov_rr(false, reg, reg);
    }

    /* ---- operand evaluation following lift.cpp's opValue ---- */
    void shiftValueReg(int reg, ShiftType st, unsigned amt, bool w)
    {
        if (amt == 0 || st == ShiftType::kNone || st == ShiftType::kMsl) return;
        uint8_t ext = 4;
        if (st == ShiftType::kLsr) ext = 5;
        else if (st == ShiftType::kAsr) ext = 7;
        else if (st == ShiftType::kRor) ext = 1;
        else ext = 4;
        if (w) {
            E.shift_ri(ext, false, reg, static_cast<uint8_t>(amt & 31));
        } else {
            E.shift_ri(ext, true, reg, static_cast<uint8_t>(amt & 63));
        }
    }
    void applyExtend(int reg, ExtendType et)
    {
        switch (et) {
        case ExtendType::kUxtb:
            E.alu_ri(4, false, reg, 0xff);
            break;
        case ExtendType::kUxth:
            E.alu_ri(4, false, reg, 0xffff);
            break;
        case ExtendType::kUxtw:
            E.mov_rr(false, reg, reg);
            break;
        case ExtendType::kSxtb:
            E.shift_ri(4, true, reg, 56);
            E.shift_ri(7, true, reg, 56);
            break;
        case ExtendType::kSxth:
            E.shift_ri(4, true, reg, 48);
            E.shift_ri(7, true, reg, 48);
            break;
        case ExtendType::kSxtw:
            E.movsxd64_r32(reg, reg);
            break;
        default:
            break;
        }
    }
    void emitOpValue(const Operand &o, bool w, int dst)
    {
        if (o.kind == OperandKind::kImm) {
            uint64_t v = o.imm;
            const unsigned amt = o.shift_amount;
            if (amt != 0) {
                switch (o.shift) {
                case ShiftType::kLsl:
                    v <<= (amt & 63);
                    break;
                case ShiftType::kLsr:
                    v >>= (amt & 63);
                    break;
                case ShiftType::kAsr:
                    v = static_cast<uint64_t>(static_cast<int64_t>(v) >> (amt & 63));
                    break;
                case ShiftType::kRor:
                    v = (v >> (amt & 63)) | (v << ((64 - (amt & 63)) & 63));
                    break;
                default:
                    break;
                }
            }
            if (w) E.mov_ri(false, dst, static_cast<uint32_t>(v));
            else E.mov_ri(true, dst, v);
            return;
        }
        if (o.kind == OperandKind::kReg) {
            readRegRef(o.reg, dst);
            if (o.extend != ExtendType::kNone) {
                applyExtend(dst, o.extend);
                if (o.extend_amount != 0) shiftValueReg(dst, ShiftType::kLsl, o.extend_amount, w);
            } else if (o.shift != ShiftType::kNone) {
                shiftValueReg(dst, o.shift, o.shift_amount, w);
            }
            return;
        }
        E.mov_ri(false, dst, 0);
    }
    void emitOpValueForAny(const Insn &in, int idx, bool w, int dst)
    {
        if (idx >= 0 && idx < static_cast<int>(in.operand_count)) emitOpValue(in.operands[idx], w, dst);
        else E.mov_ri(false, dst, 0);
    }

    /* ---- condition evaluation from materialised NZCV in R14d ---- */
    void evalCondTo(Cond c, int dst)
    {
        switch (c) {
        case Cond::kAl:
        case Cond::kNv:
            E.mov_ri(false, dst, 1);
            return;
        case Cond::kEq:
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 30);
            E.alu_ri(4, false, dst, 1);
            return;
        case Cond::kNe:
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 30);
            E.alu_ri(4, false, dst, 1);
            E.alu_ri(6, false, dst, 1);
            return;
        case Cond::kHs:
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 29);
            E.alu_ri(4, false, dst, 1);
            return;
        case Cond::kLo:
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 29);
            E.alu_ri(4, false, dst, 1);
            E.alu_ri(6, false, dst, 1);
            return;
        case Cond::kMi:
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 31);
            return;
        case Cond::kPl:
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 31);
            E.alu_ri(6, false, dst, 1);
            return;
        case Cond::kVs:
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 28);
            E.alu_ri(4, false, dst, 1);
            return;
        case Cond::kVc:
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 28);
            E.alu_ri(4, false, dst, 1);
            E.alu_ri(6, false, dst, 1);
            return;
        case Cond::kHi: {
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 29);
            E.alu_ri(4, false, dst, 3);
            E.alu_ri(7, false, dst, 1);
            E.setcc(4, dst);
            E.movzx8_r32(dst, dst);
            return;
        }
        case Cond::kLs: {
            E.mov_rr(false, dst, R14);
            E.shift_ri(5, false, dst, 29);
            E.alu_ri(4, false, dst, 3);
            E.alu_ri(7, false, dst, 1);
            E.setcc(5, dst);
            E.movzx8_r32(dst, dst);
            return;
        }
        case Cond::kGe:
        case Cond::kLt: {
            E.mov_rr(false, RAX, R14);
            E.mov_rr(false, RCX, R14);
            E.shift_ri(5, false, RAX, 28);
            E.shift_ri(5, false, RCX, 31);
            E.alu_rr(6, false, RAX, RCX);
            E.alu_ri(4, false, RAX, 1);
            if (c == Cond::kGe) E.alu_ri(6, false, RAX, 1);
            E.mov_rr(false, dst, RAX);
            return;
        }
        case Cond::kGt: {
            E.mov_rr(false, RAX, R14);
            E.mov_rr(false, RCX, R14);
            E.shift_ri(5, false, RAX, 28);
            E.shift_ri(5, false, RCX, 31);
            E.alu_rr(6, false, RAX, RCX);
            E.alu_ri(4, false, RAX, 1);
            E.alu_ri(6, false, RAX, 1);
            E.mov_rr(false, RCX, R14);
            E.shift_ri(5, false, RCX, 30);
            E.alu_ri(4, false, RCX, 1);
            E.alu_ri(6, false, RCX, 1);
            E.alu_rr(4, false, RAX, RCX);
            E.mov_rr(false, dst, RAX);
            return;
        }
        case Cond::kLe: {
            E.mov_rr(false, RAX, R14);
            E.mov_rr(false, RCX, R14);
            E.shift_ri(5, false, RAX, 28);
            E.shift_ri(5, false, RCX, 31);
            E.alu_rr(6, false, RAX, RCX);
            E.alu_ri(4, false, RAX, 1);
            E.mov_rr(false, RCX, R14);
            E.shift_ri(5, false, RCX, 30);
            E.alu_ri(4, false, RCX, 1);
            E.alu_rr(1, false, RAX, RCX);
            E.mov_rr(false, dst, RAX);
            return;
        }
        }
    }

    /* ---- NZCV materialisation ---- */
    void saveFlags(bool invertCarry)
    {
        if (suppress_flags) return;
        if (invertCarry) E.cmc();
        E.setcc(0, RAX);  // OF
        E.setcc(2, RCX);  // CF
        E.setcc(4, RDX);  // ZF
        E.setcc(8, RSI);  // SF
        E.movzx8_r32(R14, RAX);
        E.shift_ri(4, false, R14, 28);
        E.movzx8_r32(RAX, RCX);
        E.shift_ri(4, false, RAX, 29);
        E.alu_rr(1, false, R14, RAX);
        E.movzx8_r32(RAX, RDX);
        E.shift_ri(4, false, RAX, 30);
        E.alu_rr(1, false, R14, RAX);
        E.movzx8_r32(RAX, RSI);
        E.shift_ri(4, false, RAX, 31);
        E.alu_rr(1, false, R14, RAX);
    }

    /* ---- helpers for immediates / masks ---- */
    void addImmReg(int reg, int64_t imm)
    {
        if (imm == 0) return;
        if (imm >= INT32_MIN && imm <= INT32_MAX) {
            E.alu_ri(0, true, reg, static_cast<int32_t>(imm));
        } else {
            E.mov_ri(true, R10, static_cast<uint64_t>(imm));
            E.alu_rr(0, true, reg, R10);
        }
    }
    void andImmReg(bool q, int reg, uint64_t mask)
    {
        if (q) {
            if (mask == ~0ULL) return;
            if (static_cast<int64_t>(mask) >= INT32_MIN && static_cast<int64_t>(mask) <= INT32_MAX) {
                E.alu_ri(4, true, reg, static_cast<int32_t>(static_cast<int64_t>(mask)));
            } else {
                E.mov_ri(true, R10, mask);
                E.alu_rr(4, true, reg, R10);
            }
        } else {
            const uint32_t m = static_cast<uint32_t>(mask);
            if (m == 0xffffffffu) return;
            E.alu_ri(4, false, reg, static_cast<int32_t>(m));
        }
    }

    /* ---- memory access emission ---- */
    void emitFastLoad(int base, int64_t disp, unsigned size, bool sext, int dst)
    {
        if (!sext) {
            if (size == 1) E.movzx8_mem(dst, base, disp);
            else if (size == 2) E.movzx16_mem(dst, base, disp);
            else if (size == 4) E.mov_rmem(false, dst, base, disp);
            else E.mov_rmem(true, dst, base, disp);
        } else {
            if (size == 1) E.movsx8_mem64(dst, base, disp);
            else if (size == 2) E.movsx16_mem64(dst, base, disp);
            else if (size == 4) E.movsxd_mem64(dst, base, disp);
            else E.mov_rmem(true, dst, base, disp);
        }
    }
    void extendLoadedReg(int reg, unsigned size, bool sext)
    {
        if (sext) {
            if (size == 1) {
                E.shift_ri(4, true, reg, 56);
                E.shift_ri(7, true, reg, 56);
            } else if (size == 2) {
                E.shift_ri(4, true, reg, 48);
                E.shift_ri(7, true, reg, 48);
            } else if (size == 4) {
                E.movsxd64_r32(reg, reg);
            }
        } else {
            if (size == 1) E.alu_ri(4, false, reg, 0xff);
            else if (size == 2) E.alu_ri(4, false, reg, 0xffff);
            else if (size == 4) E.mov_rr(false, reg, reg);
        }
    }
    void callHelper(uint64_t addr)
    {
        if (P.hw_mmu) {
            fail("hwmmu block cannot call host helper");
            return;
        }
        E.mov_ri(true, R11, addr);
        E.call_reg(R11);
    }
    static int hwmmuFpHcallOffset(const char *nm)
    {
        if (nm == nullptr) return -1;
        if (std::strcmp(nm, "xlt_fp_binary") == 0) return 104;
        if (std::strcmp(nm, "xlt_fp_unary") == 0) return 112;
        if (std::strcmp(nm, "xlt_fp_minmax") == 0) return 120;
        if (std::strcmp(nm, "xlt_fp_round") == 0) return 128;
        if (std::strcmp(nm, "xlt_fp_compare") == 0) return 136;
        if (std::strcmp(nm, "xlt_fp_fma") == 0) return 144;
        if (std::strcmp(nm, "xlt_fp_from_fixed") == 0) return 152;
        if (std::strcmp(nm, "xlt_fp_to_fixed") == 0) return 160;
        if (std::strcmp(nm, "xlt_fp_to_int_rmode") == 0) return 168;
        if (std::strcmp(nm, "xlt_fp_fjcvtzs") == 0) return 176;
        if (std::strcmp(nm, "xlt_fp_convert") == 0) return 184;
        if (std::strcmp(nm, "xlt_fp_fmov_imm") == 0) return 192;
        if (std::strcmp(nm, "xlt_fp_take_flags") == 0) return 200;
        if (std::strcmp(nm, "xlt_fpsr_or") == 0) return 208;
        return -1;
    }
    void callHelperName(const char *nm)
    {
        if (P.hw_mmu) {
            const int fp_off = hwmmuFpHcallOffset(nm);
            if (fp_off >= 0) {
                E.mov_rmem(true, R11, R15,
                           static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + fp_off));
                E.alu_ri(5, true, RSP, 8);
                E.call_reg(R11);
                E.alu_ri(0, true, RSP, 8);
                return;
            }
            fail(std::string("hwmmu block cannot call host helper: ") + nm);
            return;
        }
        uint64_t a = 0;
        if (helper(nm, a)) callHelper(a);
    }
    void emitHwmmuFlushPendingIc(uint64_t next_pc)
    {
        rcFlushAll();
        const int lNoIc = E.label();
        const int ic_off = static_cast<int>(HWMMU_OFF_CTRL +
                                            offsetof(KvmVcpuCtrl, pending_ic_count));
        E.mov_rmem(false, R10, R15, ic_off);
        E.test_rr(false, R10, R10);
        E.jcc(4, lNoIc);
        E.mov_mreg(false, R15, static_cast<int>(kCpuNzcvOff), R14);
        E.mov_ri(true, RSI, next_pc);
        E.mov_ri(false, RDI, HWMMU_EXIT_NORMAL);
        E.mov_ri(false, RAX, HWMMU_SYS_EXIT_HOST);
        E.int80();
        E.bind(lNoIc);
    }
    void emitMmuProbe(bool isWrite, bool notifyExcl, unsigned span, int slowLbl)
    {
        E.mov_rr(true, RAX, RDI);
        E.shift_ri(5, true, RAX, 7);
        E.alu_ri(4, false, RAX, 0x3ffe0);
        E.alu_rr(0, true, RAX, RBX);
        E.mov_rmem(true, RCX, RAX, isWrite ? 8 : 0);
        E.mov_rmem(true, RDX, RAX, static_cast<int64_t>(kTlbEntryGenOff));
        E.mov_rmem(true, RSI, RSP, SLOT_EP_LO);
        E.bt_ri(true, RDI, 55);
        E.cmovcc_mem(true, 2, RSI, RSP, SLOT_EP_HI);
        E.alu_rr(6, true, RDX, RSI);
        if (span <= 1) {
            E.mov_rr(true, RSI, RDI);
            E.alu_ri(4, true, RSI, -4096);
        } else {
            /* Page of last byte: if [RDI, RDI+span-1] crosses a 4 KiB page boundary,
             * its page number differs from RDI's slot index and can never equal tag_r/tag_w. */
            E.lea(RSI, RDI, static_cast<int64_t>(span - 1));
            E.alu_ri(4, true, RSI, -4096);
        }
        E.alu_rr(6, true, RCX, RSI);
        E.alu_rr(1, true, RDX, RCX);
        E.jcc(5, slowLbl);
        if (isWrite && notifyExcl) {
            if (P.pic_mode) {
                const int coldLbl = E.label();
                const int contLbl = E.label();
                E.mov_rmem(true, R11, RBX, tlbStateDisp(kTlbExclMaskPtrOff));
                E.test_rr(true, R11, R11);
                E.jcc(4, contLbl);
                E.mov_rmem(true, R11, R11, 0);
                E.test_rr(true, R11, R11);
                E.jcc(5, coldLbl);
                E.bind(contLbl);
                excl_slow_ops.push_back(ExclSlowOp{coldLbl, contLbl, slowLbl, span});
            } else {
                uint64_t mask_addr = 0;
                if (helper("xlt_excl_line_mask", mask_addr)) {
                    const int coldLbl = E.label();
                    const int contLbl = E.label();
                    E.mov_ri(true, R11, mask_addr);
                    E.mov_rmem(true, R11, R11, 0);
                    E.test_rr(true, R11, R11);
                    E.jcc(5, coldLbl);
                    E.bind(contLbl);
                    excl_slow_ops.push_back(ExclSlowOp{coldLbl, contLbl, slowLbl, span});
                }
            }
        }
    }
    void emitFlatProbe(bool isWrite, bool notifyExcl, unsigned size, int slowLbl)
    {
        if (isWrite && notifyExcl) {
            uint64_t active_addr = 0;
            uint64_t inval_addr = 0;
            if (helper("xlt_excl_active", active_addr) && helper("xlt_excl_invalidate", inval_addr)) {
                const int skip = E.label();
                E.mov_ri(true, R11, active_addr);
                E.alu_rmem_imm8(7, false, R11, 0, 0);  // cmp dword [r11],0
                E.jcc(4, skip);
                E.mov_mreg(true, RSP, SLOT_INV_A, RDI);
                E.mov_mreg(true, RSP, SLOT_INV_V, R8);
                E.mov_ri(false, RSI, size);
                E.mov_ri(true, R11, inval_addr);
                E.call_reg(R11);
                E.mov_rmem(true, RDI, RSP, SLOT_INV_A);
                E.mov_rmem(true, R8, RSP, SLOT_INV_V);
                E.bind(skip);
            }
        }
        E.mov_rr(true, RAX, RDI);
        E.alu_rr(5, true, RAX, R12);
        if (P.ram_size < size) {
            E.jmp(slowLbl);
        } else {
            E.mov_ri(true, R10, P.ram_size - size);
            E.alu_rr(7, true, RAX, R10);
            E.jcc(7, slowLbl);
            E.mov_rr(true, R10, RBX);
            E.alu_rr(0, true, R10, RAX);
        }
    }

    void emitMemLoad(uint64_t pc, unsigned size, bool sext, unsigned span);
    void emitMemStore(uint64_t pc, unsigned size, unsigned span, bool notifyExcl, int val_reg = R8);
    void emitReloadTlbEpochs();
    void emitSlowStubs();
    void emitPairSlowStubs();
    void emitVecSlowStubs();
    void emitFpSlowStubs();
    void emitLoadFpcrToSlot(uint64_t pc);
    void emitExitStubs();
    void emitPrologue();
    void emitBB(int idx);
    void emitInst(const Insn &in);
    void emitTerm(const Insn &in, const BB &bb);
    void emitGoEdge(const Edge &e, uint64_t from_pc);
    void emitExitTo(uint64_t target, bool chainable);
    void emitCondBranch(const Insn &in, const BB &bb);
    void emitDynamicBranch(const Insn &in);
    void emitClzCore(int reg, bool is64, uint32_t zeroVal);
    void emitAddr(const Insn &in, const Operand &mo, bool &wb, RegRef &wbreg);
    void emitLoadStore(const Insn &in);
    void emitFp(const Insn &in);
    void emitSystem(const Insn &in);
    void emitHwmmuSvcEret(const Insn &in);
    void emitExclusiveLse(const Insn &in);
    void emitVec(const Insn &in);
    void emitFpFlushNow();
    void pacLowerReg(int reg);
};

void Builder::finalize_term(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(bbs.size())) return;
    if (bbs[static_cast<size_t>(idx)].term == TermKind::kExit ||
        bbs[static_cast<size_t>(idx)].insns.empty()) {
        bbs[static_cast<size_t>(idx)].e0 = Edge{};
        bbs[static_cast<size_t>(idx)].e1 = Edge{};
        bbs[static_cast<size_t>(idx)].has_e1 = false;
        return;
    }
    const TermKind tk = bbs[static_cast<size_t>(idx)].term;
    const Insn term = bbs[static_cast<size_t>(idx)].insns.back();
    const uint64_t from = term.pc;
    Edge e0;
    Edge e1;
    bool has1 = false;
    switch (tk) {
    case TermKind::kJmp:
        if (term.opcode == Opcode::kBl) {
            e0 = Edge{};
            e0.is_exit = true;
            e0.target = term.target;
            e0.chainable = true;
        } else {
            resolve_target(term.target, from, e0);
        }
        break;
    case TermKind::kCond:
        resolve_target(term.target, from, e0);
        resolve_target(from + 4, from, e1);
        has1 = true;
        break;
    default:
        break;
    }
    if (!e0.is_exit && e0.backedge) has_backedge = true;
    if (has1 && !e1.is_exit && e1.backedge) has_backedge = true;
    bbs[static_cast<size_t>(idx)].e0 = e0;
    bbs[static_cast<size_t>(idx)].e1 = e1;
    bbs[static_cast<size_t>(idx)].has_e1 = has1;
}

void Builder::emitMemLoad(uint64_t pc, unsigned size, bool sext, unsigned span)
{
    if (P.hw_mmu) {
        const int cold_abort = E.label();
        const size_t rip_off = E.cur_pos();
        emitFastLoad(RDI, 0, size, sext, R8);
        hw_ex_recs.push_back(HwExRec{rip_off, cold_abort});
        hw_abort_stubs.push_back(HwAbortStub{cold_abort, pc, rcSnapshotDirty()});
        return;
    }
    const int slow = E.label();
    const int done = E.label();
    if (P.mmu_on) {
        emitMmuProbe(false, false, span, slow);
        E.mov_rmem(true, R10, RAX, static_cast<int64_t>(kTlbEntryAddendOff));
        E.alu_rr(0, true, RDI, R10);
        emitFastLoad(RDI, 0, size, sext, R8);
    } else {
        emitFlatProbe(false, false, size, slow);
        emitFastLoad(R10, 0, size, sext, R8);
    }
    slow_ops.push_back(SlowOp{slow, done, pc, size, sext, false, R8, rcSnapshotDirty()});
    E.bind(done);
}

void Builder::emitMemStore(uint64_t pc, unsigned size, unsigned span, bool notifyExcl, int val_reg)
{
    if (P.hw_mmu) {
        const int cold_abort = E.label();
        const size_t rip_off = E.cur_pos();
        E.store_mreg(size, RDI, 0, val_reg);
        hw_ex_recs.push_back(HwExRec{rip_off, cold_abort});
        hw_abort_stubs.push_back(HwAbortStub{cold_abort, pc, rcSnapshotDirty()});
        return;
    }
    const int slow = E.label();
    const int done = E.label();
    if (P.mmu_on) {
        emitMmuProbe(true, notifyExcl, span, slow);
        E.mov_rmem(true, R10, RAX, static_cast<int64_t>(kTlbEntryAddendOff));
        E.alu_rr(0, true, RDI, R10);
        E.store_mreg(size, RDI, 0, val_reg);
    } else {
        if (val_reg != R8) E.mov_rr(true, R8, val_reg);
        emitFlatProbe(true, notifyExcl, size, slow);
        E.store_mreg(size, R10, 0, R8);
        val_reg = R8;
    }
    slow_ops.push_back(SlowOp{slow, done, pc, size, false, true, val_reg, rcSnapshotDirty()});
    E.bind(done);
}

void Builder::emitReloadTlbEpochs()
{
    if (!P.mmu_on || P.hw_mmu) return;
    const uint64_t ep_lo_off = (P.mmu_mode == 3) ? kTlbEpochEl0Off : kTlbEpochOff;
    const uint64_t ep_hi_off = (P.mmu_mode == 3) ? kTlbEpochEl0HiOff : kTlbEpochHiOff;
    if (P.pic_mode) {
        E.mov_rmem(true, RAX, RBX, tlbStateDisp(ep_lo_off));
        E.mov_rmem(true, RCX, RBX, tlbStateDisp(kTlbAsidLoOff));
        E.alu_rr(1, true, RAX, RCX);
        E.mov_mreg(true, RSP, SLOT_EP_LO, RAX);
        E.mov_rmem(true, RAX, RBX, tlbStateDisp(ep_hi_off));
        E.mov_rmem(true, RCX, RBX, tlbStateDisp(kTlbAsidHiOff));
        E.alu_rr(1, true, RAX, RCX);
        E.mov_mreg(true, RSP, SLOT_EP_HI, RAX);
        return;
    }
    E.mov_ri(true, R10, reinterpret_cast<uint64_t>(P.tlb_state));
    E.mov_rmem(true, RAX, R10, static_cast<int>(ep_lo_off));
    E.mov_rmem(true, RCX, R10, static_cast<int>(kTlbAsidLoOff));
    E.alu_rr(1, true, RAX, RCX);
    E.mov_mreg(true, RSP, SLOT_EP_LO, RAX);
    E.mov_rmem(true, RAX, R10, static_cast<int>(ep_hi_off));
    E.mov_rmem(true, RCX, R10, static_cast<int>(kTlbAsidHiOff));
    E.alu_rr(1, true, RAX, RCX);
    E.mov_mreg(true, RSP, SLOT_EP_HI, RAX);
}

void Builder::emitSlowStubs()
{
    for (const ExclSlowOp &eo : excl_slow_ops) {
        E.bind(eo.cold_lbl);
        E.mov_rr(true, R10, RDI);
        E.shift_ri(5, true, R10, 7);
        E.alu_ri(4, false, R10, 31);
        E.bt_rr(true, R11, R10);
        E.jcc(2, eo.slow_lbl);
        if (eo.span > 1) {
            E.lea(R10, RDI, static_cast<int64_t>(eo.span - 1));
            E.shift_ri(5, true, R10, 7);
            E.alu_ri(4, false, R10, 31);
            E.bt_rr(true, R11, R10);
            E.jcc(2, eo.slow_lbl);
        }
        E.jmp(eo.cont_lbl);
    }
    for (const SlowOp &so : slow_ops) {
        E.bind(so.slow_lbl);
        emitFlushSnap(so.dirty_snap);
        const int lOk = E.label();
        if (P.mmu_on) {
            if (!so.store) {
                uint64_t fn = 0;
                if (!helper("xlt_mmu_slow_ld", fn)) return;
                if (use_dual_split && lab_slow_ld_tramp >= 0 &&
                    fn == reinterpret_cast<uint64_t>(&xlt_mmu_slow_ld)) {
                    E.mov_ri(false, RSI, so.size);
                    E.mov_ri(true, RDX, so.pc);
                    E.call_lab(lab_slow_ld_tramp);
                    E.jcc(2 /* jc */, lab_ret);
                    extendLoadedReg(R8, so.size, so.sext);
                    E.jmp(so.done_lbl);
                    continue;
                }
                E.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
                E.mov_ri(false, RSI, so.size);
                E.mov_ri(true, RDX, so.pc);
                E.lea(RCX, RSP, SLOT_SLOW);
                callHelper(fn);
                E.test_rr(false, RAX, RAX);
                E.jcc(4, lOk);
                E.mov_ri(true, RAX, so.pc);
                E.jmp(lab_ret);
                E.bind(lOk);
                emitReloadTlbEpochs();
                E.mov_rmem(true, R8, RSP, SLOT_SLOW);
                extendLoadedReg(R8, so.size, so.sext);
                E.jmp(so.done_lbl);
            } else {
                uint64_t fn = 0;
                if (!helper("xlt_mmu_slow_st", fn)) return;
                if (use_dual_split && lab_slow_st_tramp >= 0 &&
                    fn == reinterpret_cast<uint64_t>(&xlt_mmu_slow_st)) {
                    E.mov_rr(true, RSI, so.val_reg);
                    E.mov_ri(false, RDX, so.size);
                    E.mov_ri(true, RCX, so.pc);
                    E.call_lab(lab_slow_st_tramp);
                    E.jcc(2 /* jc */, lab_ret);
                    E.jmp(so.done_lbl);
                    continue;
                }
                E.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
                E.mov_rr(true, RSI, so.val_reg);
                E.mov_ri(false, RDX, so.size);
                E.mov_ri(true, RCX, so.pc);
                callHelper(fn);
                E.test_rr(false, RAX, RAX);
                E.jcc(4, lOk);
                E.mov_ri(true, RAX, so.pc);
                E.jmp(lab_ret);
                E.bind(lOk);
                emitReloadTlbEpochs();
                E.jmp(so.done_lbl);
            }
        } else if (!so.store) {
            E.mov_ri(false, RSI, so.size);
            E.mov_ri(true, RDX, so.pc);
            uint64_t fn = 0;
            if (!helper("xlt_host_read", fn)) return;
            callHelper(fn);
            E.mov_mreg(true, RSP, SLOT_SLOW, RAX);
            uint64_t ff = 0;
            if (!helper("xlt_flat_faulted", ff)) return;
            callHelper(ff);
            E.test_rr(false, RAX, RAX);
            E.jcc(4, lOk);
            E.mov_ri(true, RAX, so.pc);
            E.jmp(lab_ret);
            E.bind(lOk);
            E.mov_rmem(true, R8, RSP, SLOT_SLOW);
            extendLoadedReg(R8, so.size, so.sext);
            E.jmp(so.done_lbl);
        } else {
            E.mov_rr(true, RSI, so.val_reg);
            E.mov_ri(false, RDX, so.size);
            E.mov_ri(true, RCX, so.pc);
            uint64_t fn = 0;
            if (!helper("xlt_host_write", fn)) return;
            callHelper(fn);
            uint64_t ff = 0;
            if (!helper("xlt_flat_faulted", ff)) return;
            callHelper(ff);
            E.test_rr(false, RAX, RAX);
            E.jcc(4, lOk);
            E.mov_ri(true, RAX, so.pc);
            E.jmp(lab_ret);
            E.bind(lOk);
            E.jmp(so.done_lbl);
        }
    }
}

void Builder::emitPairSlowStubs()
{
    for (const PairSlowOp &po : pair_slow_ops) {
        E.bind(po.slow_lbl);
        emitFlushSnap(po.dirty_snap);
        E.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
        E.mov_mreg(true, RSP, SLOT_ADDR, RDI);
        if (!po.store) {
            uint64_t fn = 0;
            if (!helper("xlt_mmu_slow_ld", fn)) return;
            const int lOk0 = E.label();
            const int lOk1 = E.label();
            E.mov_ri(false, RSI, po.size);
            E.mov_ri(true, RDX, po.pc);
            E.lea(RCX, RSP, SLOT_TMP);
            callHelper(fn);
            E.test_rr(false, RAX, RAX);
            E.jcc(4, lOk0);
            E.mov_ri(true, RAX, po.pc);
            E.jmp(lab_ret);
            E.bind(lOk0);
            E.mov_rmem(true, RDI, RSP, SLOT_ADDR);
            addImmReg(RDI, static_cast<int64_t>(po.size));
            E.mov_ri(false, RSI, po.size);
            E.mov_ri(true, RDX, po.pc);
            E.lea(RCX, RSP, SLOT_SLOW);
            callHelper(fn);
            E.test_rr(false, RAX, RAX);
            E.jcc(4, lOk1);
            E.mov_ri(true, RAX, po.pc);
            E.jmp(lab_ret);
            E.bind(lOk1);
            emitReloadTlbEpochs();
            E.mov_rmem(true, R8, RSP, SLOT_TMP);
            extendLoadedReg(R8, po.size, po.sext);
            E.mov_rmem(true, R9, RSP, SLOT_SLOW);
            extendLoadedReg(R9, po.size, po.sext);
            E.jmp(po.done_lbl);
        } else {
            uint64_t fn = 0;
            if (!helper("xlt_mmu_slow_st", fn)) return;
            auto loadRegFromMem = [&](const RegRef &rr, int dst) {
                const int g = guestIdx(rr);
                if (g < 0) E.mov_ri(false, dst, 0);
                else E.mov_rmem(po.size == 8, dst, R15, guestOff(g));
            };
            const int lOk0 = E.label();
            const int lOk1 = E.label();
            loadRegFromMem(po.rt0, RSI);
            E.mov_ri(false, RDX, po.size);
            E.mov_ri(true, RCX, po.pc);
            callHelper(fn);
            E.test_rr(false, RAX, RAX);
            E.jcc(4, lOk0);
            E.mov_ri(true, RAX, po.pc);
            E.jmp(lab_ret);
            E.bind(lOk0);
            E.mov_rmem(true, RDI, RSP, SLOT_ADDR);
            addImmReg(RDI, static_cast<int64_t>(po.size));
            loadRegFromMem(po.rt1, RSI);
            E.mov_ri(false, RDX, po.size);
            E.mov_ri(true, RCX, po.pc);
            callHelper(fn);
            E.test_rr(false, RAX, RAX);
            E.jcc(4, lOk1);
            E.mov_ri(true, RAX, po.pc);
            E.jmp(lab_ret);
            E.bind(lOk1);
            emitReloadTlbEpochs();
            E.jmp(po.done_lbl);
        }
    }
}

void Builder::emitVecSlowStubs()
{
    for (const VecSlowOp &op : vec_slow_ops) {
        E.bind(op.slow_lbl);
        emitFlushSnap(op.dirty_snap);
        if (P.mmu_on)
            E.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
        auto vOff = [](unsigned v) { return static_cast<int>(kCpuVecOff) + 16 * static_cast<int>(v); };
        auto emitFault = [&]() {
            E.mov_ri(true, RAX, op.pc);
            E.jmp(lab_ret);
        };
        auto loadPart = [&](int64_t off, unsigned size, int64_t slot) -> bool {
            E.mov_rmem(true, RDI, RSP, SLOT_ADDR);
            if (off != 0) addImmReg(RDI, off);
            const int ok = E.label();
            if (P.mmu_on) {
                E.mov_ri(false, RSI, size);
                E.mov_ri(true, RDX, op.pc);
                E.lea(RCX, RSP, slot);
                uint64_t fn = 0;
                if (!helper("xlt_mmu_slow_ld", fn)) return false;
                callHelper(fn);
                E.test_rr(false, RAX, RAX);
                E.jcc(4, ok);
                emitFault();
                E.bind(ok);
            } else {
                E.mov_ri(false, RSI, size);
                E.mov_ri(true, RDX, op.pc);
                uint64_t fn = 0;
                if (!helper("xlt_host_read", fn)) return false;
                callHelper(fn);
                E.mov_mreg(true, RSP, slot, RAX);
                uint64_t ff = 0;
                if (!helper("xlt_flat_faulted", ff)) return false;
                callHelper(ff);
                E.test_rr(false, RAX, RAX);
                E.jcc(4, ok);
                emitFault();
                E.bind(ok);
            }
            return true;
        };
        auto storePart = [&](int64_t off, unsigned size, unsigned v, bool hi) -> bool {
            E.mov_rmem(true, RDI, RSP, SLOT_ADDR);
            if (off != 0) addImmReg(RDI, off);
            E.mov_rmem(true, RSI, R15, static_cast<int64_t>(vOff(v)) + (hi ? 8 : 0));
            const int ok = E.label();
            if (P.mmu_on) {
                E.mov_ri(false, RDX, size);
                E.mov_ri(true, RCX, op.pc);
                uint64_t fn = 0;
                if (!helper("xlt_mmu_slow_st", fn)) return false;
                callHelper(fn);
                E.test_rr(false, RAX, RAX);
                E.jcc(4, ok);
                emitFault();
                E.bind(ok);
            } else {
                E.mov_ri(false, RDX, size);
                E.mov_ri(true, RCX, op.pc);
                uint64_t fn = 0;
                if (!helper("xlt_host_write", fn)) return false;
                callHelper(fn);
                uint64_t ff = 0;
                if (!helper("xlt_flat_faulted", ff)) return false;
                callHelper(ff);
                E.test_rr(false, RAX, RAX);
                E.jcc(4, ok);
                emitFault();
                E.bind(ok);
            }
            return true;
        };
        auto commitReg = [&](unsigned v, bool wide) {
            const int vo = vOff(v);
            if (wide) {
                E.mov_rmem(true, RAX, RSP, SLOT_TMP);
                E.mov_mreg(true, R15, vo, RAX);
                E.mov_rmem(true, R8, RSP, SLOT_SLOW);
                E.mov_mreg(true, R15, vo + 8, R8);
            } else {
                E.mov_rmem(true, R8, RSP, SLOT_TMP);
                extendLoadedReg(R8, op.width, false);
                E.mov_mreg(true, R15, vo, R8);
                E.mov_ri(true, R10, 0);
                E.mov_mreg(true, R15, vo + 8, R10);
            }
        };
        if (!op.store) {
            if (!op.pair) {
                if (op.width == 16) {
                    if (!loadPart(0, 8, SLOT_TMP)) return;
                    if (!loadPart(8, 8, SLOT_SLOW)) return;
                    commitReg(op.v0, true);
                } else {
                    if (!loadPart(0, op.width, SLOT_TMP)) return;
                    commitReg(op.v0, false);
                }
            } else if (op.width == 16) {
                if (!loadPart(0, 8, SLOT_TMP)) return;
                if (!loadPart(8, 8, SLOT_SLOW)) return;
                commitReg(op.v0, true);
                if (!loadPart(16, 8, SLOT_TMP)) return;
                if (!loadPart(24, 8, SLOT_SLOW)) return;
                commitReg(op.v1, true);
            } else {
                if (!loadPart(0, op.width, SLOT_TMP)) return;
                commitReg(op.v0, false);
                if (!loadPart(static_cast<int64_t>(op.width), op.width, SLOT_TMP)) return;
                commitReg(op.v1, false);
            }
        } else {
            if (!op.pair) {
                if (op.width == 16) {
                    if (!storePart(0, 8, op.v0, false)) return;
                    if (!storePart(8, 8, op.v0, true)) return;
                } else {
                    if (!storePart(0, op.width, op.v0, false)) return;
                }
            } else if (op.width == 16) {
                if (!storePart(0, 8, op.v0, false)) return;
                if (!storePart(8, 8, op.v0, true)) return;
                if (!storePart(16, 8, op.v1, false)) return;
                if (!storePart(24, 8, op.v1, true)) return;
            } else {
                if (!storePart(0, op.width, op.v0, false)) return;
                if (!storePart(static_cast<int64_t>(op.width), op.width, op.v1, false)) return;
            }
        }
        emitReloadTlbEpochs();
        E.jmp(op.done_lbl);
    }
}

void Builder::emitFpSlowStubs()
{
    auto readVecReg = [&](uint8_t v, uint8_t prec, int dst) {
        const int off = static_cast<int>(kCpuVecOff) + 16 * static_cast<int>(v);
        E.mov_rmem(prec == 1, dst, R15, off);
    };
    auto writeVecReg = [&](uint8_t v, uint8_t prec, int src) {
        if (prec == 0) E.mov_rr(false, src, src);
        const int off = static_cast<int>(kCpuVecOff) + 16 * static_cast<int>(v);
        E.mov_mreg(true, R15, off, src);
        E.mov_ri(true, R10, 0);
        E.mov_mreg(true, R15, off + 8, R10);
    };
    for (const FpSlowOp &fo : fp_slow_ops) {
        E.bind(fo.slow_lbl);
        if (fo.kind == 0) {
            readVecReg(fo.vn, fo.prec, RSI);
            readVecReg(fo.vm, fo.prec, RDX);
            E.mov_ri(false, RDI, fo.op);
            E.mov_ri(false, RCX, fo.prec);
            E.mov_rmem(false, R8, RSP, SLOT_FPCR);
            callHelperName("xlt_fp_binary");
            writeVecReg(fo.vd, fo.prec, RAX);
        } else if (fo.kind == 1) {
            readVecReg(fo.vn, fo.prec, RSI);
            E.mov_ri(false, RDI, 6);
            E.mov_ri(false, RDX, fo.prec);
            E.mov_rmem(false, RCX, RSP, SLOT_FPCR);
            callHelperName("xlt_fp_unary");
            writeVecReg(fo.vd, fo.prec, RAX);
        } else {
            readVecReg(fo.vn, fo.prec, RDI);
            E.mov_ri(false, RSI, fo.prec);
            E.mov_ri(false, RDX, fo.op);
            E.mov_rmem(false, RCX, RSP, SLOT_FPCR);
            callHelperName("xlt_fp_convert");
            writeVecReg(fo.vd, fo.op, RAX);
        }
        E.jmp(fo.done_lbl);
    }
}

void Builder::emitLoadFpcrToSlot(uint64_t pc)
{
    if (P.hw_mmu) {
        E.mov_rmem(false, RAX, R15,
                   static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, cached_fpcr)));
        E.mov_mreg(false, RSP, SLOT_FPCR, RAX);
        return;
    }
    if (fp_fast_en) {
        if (P.pic_mode && P.mmu_on) {
            E.mov_rmem(false, RAX, RBX, tlbStateDisp(kTlbCachedFpcrOff));
            E.mov_mreg(false, RSP, SLOT_FPCR, RAX);
            return;
        }
        if (P.tlb_state != nullptr) {
            const auto *st = static_cast<const JitTlbState *>(P.tlb_state);
            E.mov_ri(true, RAX, reinterpret_cast<uint64_t>(&st->cached_fpcr));
            E.mov_rmem(false, RAX, RAX, 0);
            E.mov_mreg(false, RSP, SLOT_FPCR, RAX);
            return;
        }
    }
    E.mov_ri(false, RDI, 0xda20);
    E.mov_ri(true, RSI, pc);
    callHelperName("xlt_sysreg_read");
    E.mov_mreg(false, RSP, SLOT_FPCR, RAX);
}

void Builder::emitClzCore(int reg, bool is64, uint32_t zeroVal)
{
    const int lZero = E.label();
    const int lDone = E.label();
    E.test_rr(is64, reg, reg);
    E.jcc(4, lZero);
    E.bsr(is64, reg, reg);
    if (is64) E.alu_ri(6, true, reg, 63);
    else E.alu_ri(6, false, reg, 31);
    E.jmp(lDone);
    E.bind(lZero);
    E.mov_ri(is64, reg, zeroVal);
    E.bind(lDone);
}

void Builder::pacLowerReg(int reg)
{
    const int keep = E.label();
    E.mov_rr(true, RCX, reg);
    E.shift_ri(5, true, RCX, 55);
    E.test_rr(true, RCX, RCX);
    E.jcc(4, keep);
    E.alu_ri(7, true, RCX, 0x1ff);
    E.jcc(4, keep);
    E.shift_ri(4, true, reg, 9);
    E.shift_ri(7, true, reg, 9);
    E.bind(keep);
}

void Builder::emitAddr(const Insn &in, const Operand &mo, bool &wb, RegRef &wbreg)
{
    wb = false;
    wbreg = RegRef{};
    const RegRef base = mo.base;
    const bool has_index = mo.index.valid();
    const bool wr = in.writeback && base.valid();
    const bool pre_wb = wr && !has_index && mo.disp == in.writeback_disp && mo.disp != 0;
    uint64_t base_cval = 0;
    if (base.valid() && !has_index && !in.pac_auth && rcTryGetConst(base, &base_cval)) {
        const uint64_t eff = base_cval + static_cast<uint64_t>(mo.disp);
        E.mov_ri(true, RDI, eff);
        if (wr) {
            const uint64_t wbv = base_cval + static_cast<uint64_t>(in.writeback_disp);
            E.mov_ri(true, RAX, wbv);
            E.mov_mreg(true, RSP, SLOT_WB, RAX);
            wb = true;
            wbreg = base;
        }
        return;
    }
    if (base.valid() && !has_index && !in.pac_auth && regcache_active &&
        mo.disp >= INT32_MIN && mo.disp <= INT32_MAX) {
        const int hbase = rcReadHost(base, RDI, false);
        if (hbase != RDI) {
            if (wr && !pre_wb) {
                if (in.writeback_disp >= INT32_MIN && in.writeback_disp <= INT32_MAX) {
                    E.lea(RAX, hbase, in.writeback_disp);
                } else {
                    E.mov_rr(true, RAX, hbase);
                    addImmReg(RAX, in.writeback_disp);
                }
                E.mov_mreg(true, RSP, SLOT_WB, RAX);
            }
            if (mo.disp != 0) E.lea(RDI, hbase, mo.disp);
            else E.mov_rr(true, RDI, hbase);
            if (wr && pre_wb) E.mov_mreg(true, RSP, SLOT_WB, RDI);
            if (wr) {
                wb = true;
                wbreg = base;
            }
            return;
        }
        if (wr && !pre_wb) {
            E.mov_rr(true, RAX, RDI);
            addImmReg(RAX, in.writeback_disp);
            E.mov_mreg(true, RSP, SLOT_WB, RAX);
        }
        if (mo.disp != 0) addImmReg(RDI, mo.disp);
        if (wr && pre_wb) E.mov_mreg(true, RSP, SLOT_WB, RDI);
        if (wr) {
            wb = true;
            wbreg = base;
        }
        return;
    }
    if (base.valid()) {
        readRegRef(base, RDI);
        if (in.pac_auth) pacLowerReg(RDI);
    }
    else E.mov_ri(true, RDI, 0);
    if (wr && !pre_wb) {
        E.mov_rr(true, RAX, RDI);
        addImmReg(RAX, in.writeback_disp);
        E.mov_mreg(true, RSP, SLOT_WB, RAX);
    }
    if (has_index) {
        readRegRef(mo.index, RAX);
        if (mo.extend != ExtendType::kNone) {
            applyExtend(RAX, mo.extend);
            if (mo.extend_amount != 0) shiftValueReg(RAX, ShiftType::kLsl, mo.extend_amount, false);
        } else if (mo.shift != ShiftType::kNone) {
            shiftValueReg(RAX, mo.shift, mo.shift_amount, false);
        }
        E.alu_rr(0, true, RDI, RAX);
    }
    if (mo.disp != 0) addImmReg(RDI, mo.disp);
    if (wr && pre_wb) E.mov_mreg(true, RSP, SLOT_WB, RDI);
    if (wr) {
        wb = true;
        wbreg = base;
    }
}

void Builder::emitLoadStore(const Insn &in)
{
    bool pair = false;
    bool store = false;
    bool sext = false;
    unsigned size = 0;
    switch (in.opcode) {
    case Opcode::kLdp:
        pair = true;
        size = in.access_width ? in.access_width : ((in.operands[0].reg.width == 32) ? 4 : 8);
        break;
    case Opcode::kLdpsw:
        pair = true;
        sext = true;
        size = 4;
        break;
    case Opcode::kStp:
        pair = true;
        store = true;
        size = in.access_width ? in.access_width : ((in.operands[0].reg.width == 32) ? 4 : 8);
        break;
    case Opcode::kStr:
    case Opcode::kStur:
        store = true;
        size = in.access_width ? in.access_width : ((in.operands[0].reg.width == 32) ? 4 : 8);
        break;
    case Opcode::kStrb:
    case Opcode::kSturb:
        store = true;
        size = 1;
        break;
    case Opcode::kStrh:
    case Opcode::kSturh:
        store = true;
        size = 2;
        break;
    case Opcode::kLdr:
    case Opcode::kLdur:
        size = in.access_width ? in.access_width : ((in.operands[0].reg.width == 32) ? 4 : 8);
        break;
    case Opcode::kLdrb:
    case Opcode::kLdurb:
        size = 1;
        break;
    case Opcode::kLdrh:
    case Opcode::kLdurh:
        size = 2;
        break;
    case Opcode::kLdrsb:
    case Opcode::kLdursb:
        size = 1;
        sext = true;
        break;
    case Opcode::kLdrsh:
    case Opcode::kLdursh:
        size = 2;
        sext = true;
        break;
    case Opcode::kLdrsw:
    case Opcode::kLdursw:
        size = 4;
        sext = true;
        break;
    default:
        fail("bad load/store opcode");
        return;
    }
    if (size != 1 && size != 2 && size != 4 && size != 8) {
        fail("bad access width");
        return;
    }
    const Operand &mo = in.operands[pair ? 2 : 1];
    const RegRef rt0 = in.operands[0].reg;
    const RegRef rt1 = pair ? in.operands[1].reg : RegRef{};
    bool wb = false;
    RegRef wbreg;
    bool literal = false;
    if (!pair && !store && in.operands[1].kind == OperandKind::kImm) {
        literal = true;
        E.mov_ri(true, RDI, in.operands[1].imm);
    } else {
        emitAddr(in, mo, wb, wbreg);
    }
    if (pair) {
        if (P.hw_mmu) {
            const int cold_abort = E.label();
            if (!store) {
                const std::vector<DirtyReg> snap = rcSnapshotDirty();
                const size_t rip0 = E.cur_pos();
                emitFastLoad(RDI, 0, size, sext, R8);
                const size_t rip1 = E.cur_pos();
                emitFastLoad(RDI, static_cast<int64_t>(size), size, sext, R9);
                hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                hw_ex_recs.push_back(HwExRec{rip1, cold_abort});
                hw_abort_stubs.push_back(HwAbortStub{cold_abort, in.pc, snap});
                rcUnpinAll();
                writeRegRef(rt0, R8);
                writeRegRef(rt1, R9);
            } else {
                const int r0 = rcReadHost(rt0, R8, size == 4);
                const int r1 = rcReadHost(rt1, R9, size == 4);
                const std::vector<DirtyReg> snap = rcSnapshotDirty();
                const size_t rip0 = E.cur_pos();
                E.store_mreg(size, RDI, 0, r0);
                const size_t rip1 = E.cur_pos();
                E.store_mreg(size, RDI, static_cast<int64_t>(size), r1);
                hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                hw_ex_recs.push_back(HwExRec{rip1, cold_abort});
                hw_abort_stubs.push_back(HwAbortStub{cold_abort, in.pc, snap});
                rcUnpinAll();
            }
        } else if (P.mmu_on) {
            const int slow_pair = E.label();
            const int done_pair = E.label();
            if (!store) {
                const std::vector<DirtyReg> snap = rcSnapshotDirty();
                emitMmuProbe(false, false, size * 2u, slow_pair);
                E.mov_rmem(true, R10, RAX, static_cast<int64_t>(kTlbEntryAddendOff));
                E.alu_rr(0, true, RDI, R10);
                emitFastLoad(RDI, 0, size, sext, R8);
                emitFastLoad(RDI, static_cast<int64_t>(size), size, sext, R9);
                pair_slow_ops.push_back(
                    PairSlowOp{slow_pair, done_pair, in.pc, size, sext, false, rt0, rt1, snap});
                E.bind(done_pair);
                rcUnpinAll();
                writeRegRef(rt0, R8);
                writeRegRef(rt1, R9);
            } else {
                const int r0 = rcReadHost(rt0, R8, size == 4);
                const int r1 = rcReadHost(rt1, R9, size == 4);
                const std::vector<DirtyReg> snap = rcSnapshotDirty();
                emitMmuProbe(true, true, size * 2u, slow_pair);
                E.mov_rmem(true, R10, RAX, static_cast<int64_t>(kTlbEntryAddendOff));
                E.alu_rr(0, true, RDI, R10);
                E.store_mreg(size, RDI, 0, r0);
                E.store_mreg(size, RDI, static_cast<int64_t>(size), r1);
                pair_slow_ops.push_back(
                    PairSlowOp{slow_pair, done_pair, in.pc, size, false, true, rt0, rt1, snap});
                E.bind(done_pair);
                rcUnpinAll();
            }
        } else {
            E.mov_mreg(true, RSP, SLOT_ADDR, RDI);
            if (!store) {
                emitMemLoad(in.pc, size, sext, size);
                E.mov_mreg(true, RSP, SLOT_TMP, R8);
                E.mov_rmem(true, RDI, RSP, SLOT_ADDR);
                addImmReg(RDI, static_cast<int64_t>(size));
                emitMemLoad(in.pc, size, sext, size);
                E.mov_mreg(true, RSP, SLOT_SLOW, R8);
                E.mov_rmem(true, RAX, RSP, SLOT_TMP);
                writeRegRef(rt0, RAX);
                E.mov_rmem(true, RAX, RSP, SLOT_SLOW);
                writeRegRef(rt1, RAX);
            } else {
                readRegRef(rt0, R8);
                emitMemStore(in.pc, size, size, true);
                E.mov_rmem(true, RDI, RSP, SLOT_ADDR);
                addImmReg(RDI, static_cast<int64_t>(size));
                readRegRef(rt1, R8);
                emitMemStore(in.pc, size, size, true);
            }
        }
    } else if (!store) {
        emitMemLoad(in.pc, size, sext, size);
        rcUnpinAll();
        writeRegRef(rt0, R8);
    } else {
        const int rval = P.mmu_on ? rcReadHost(rt0, R8, size <= 4) : (readRegRef(rt0, R8), static_cast<int>(R8));
        emitMemStore(in.pc, size, size, true, rval);
        rcUnpinAll();
    }
    if (wb && !literal) {
        E.mov_rmem(true, RAX, RSP, SLOT_WB);
        writeRegRef(wbreg, RAX);
    }
}

static uint32_t fpPrecWidth(uint32_t w)
{
    return w == 8 ? 1u : (w == 2 ? 2u : 0u);
}

void Builder::emitFpFlushNow()
{
    if (P.hw_mmu) {
        callHelperName("xlt_fp_take_flags");
        E.mov_rr(false, RDI, RAX);
        callHelperName("xlt_fpsr_or");
        return;
    }
    uint64_t take = 0;
    uint64_t orf = 0;
    if (!helper("xlt_fp_take_flags", take) || !helper("xlt_fpsr_or", orf)) return;
    callHelper(take);
    E.mov_rr(false, RDI, RAX);
    callHelper(orf);
}

void Builder::emitFp(const Insn &in)
{
    auto readFp = [&](const Operand &o, int dst) {
        const int off = static_cast<int>(kCpuVecOff) + 16 * o.vec + (o.vec_index > 0 ? 8 : 0);
        E.mov_rmem(true, dst, R15, off);
        if (o.vec_width == 2) andImmReg(true, dst, 0xffff);
        else if (o.vec_width == 4) E.mov_rr(false, dst, dst);
    };
    auto writeFp = [&](const Operand &o, int src) {
        if (o.vec_width == 2) andImmReg(true, src, 0xffff);
        else if (o.vec_width == 4) E.mov_rr(false, src, src);
        const int off = static_cast<int>(kCpuVecOff) + 16 * o.vec;
        E.mov_mreg(true, R15, off, src);
        E.mov_ri(true, R10, 0);
        E.mov_mreg(true, R15, off + 8, R10);
    };
    auto loadFpcr = [&](int reg) { E.mov_rmem(false, reg, RSP, SLOT_FPCR); };
    auto flush = [&]() {
        if (!fp_fast_en) emitFpFlushNow();
    };
    Cond cc = in.cond;
    for (int i = 0; i < in.operand_count; ++i) {
        if (in.operands[i].kind == OperandKind::kCond) { cc = in.operands[i].cond; break; }
    }
    switch (in.opcode) {
    case Opcode::kFmov: {
        const Operand &d = in.operands[0];
        const Operand &s = in.operands[1];
        if (d.kind == OperandKind::kReg) {
            readFp(s, RAX);
            writeRegRef(d.reg, RAX);
        } else if (s.kind == OperandKind::kVec) {
            readFp(s, RAX);
            writeFp(d, RAX);
        } else if (s.kind == OperandKind::kReg) {
            readRegRef(s.reg, RAX);
            writeFp(d, RAX);
        } else {
            E.mov_ri(true, RDI, s.imm);
            E.mov_ri(false, RSI, fpPrecWidth(d.vec_width));
            callHelperName("xlt_fp_fmov_imm");
            writeFp(d, RAX);
        }
        return;
    }
    case Opcode::kScvtf:
    case Opcode::kUcvtf: {
        const Operand &d = in.operands[0];
        const Operand &s = in.operands[1];
        const uint64_t fbits = (in.operand_count == 3 && in.operands[2].kind == OperandKind::kImm)
                                   ? in.operands[2].imm
                                   : 0;
        uint32_t srcBits = 0;
        uint32_t toDouble = 0;
        if (s.kind == OperandKind::kVec) {
            const uint32_t bytes = in.access_width ? in.access_width : s.vec_width;
            srcBits = bytes * 8u;
            toDouble = fpPrecWidth(bytes);
            readFp(s, RDI);
        } else {
            readRegRef(s.reg, RDI);
            srcBits = s.reg.width;
            toDouble = fpPrecWidth(d.vec_width);
        }
        E.mov_ri(false, RSI, static_cast<uint64_t>(in.opcode == Opcode::kScvtf ? 1 : 0));
        E.mov_ri(false, RDX, static_cast<uint64_t>(srcBits));
        E.mov_ri(false, RCX, toDouble);
        E.mov_ri(false, R8, fbits);
        callHelperName("xlt_fp_from_fixed");
        writeFp(d, RAX);
        flush();
        return;
    }
    case Opcode::kFcvtzs:
    case Opcode::kFcvtzu: {
        const Operand &d = in.operands[0];
        const Operand &s = in.operands[1];
        const uint64_t fbits = (in.operand_count == 3 && in.operands[2].kind == OperandKind::kImm)
                                   ? in.operands[2].imm
                                   : 0;
        const uint32_t rmode = static_cast<uint32_t>(in.vec_op);
        const uint32_t arg4 = rmode ? rmode : static_cast<uint32_t>(fbits);
        const bool toFp = d.kind == OperandKind::kVec;
        uint32_t srcBytes = 0;
        uint32_t outBits = 0;
        if (toFp) {
            srcBytes = in.access_width ? in.access_width : s.vec_width;
            outBits = srcBytes * 8;
        } else {
            srcBytes = s.vec_width;
            outBits = d.reg.width;
        }
        readFp(s, RDI);
        E.mov_ri(false, RSI, fpPrecWidth(srcBytes));
        E.mov_ri(false, RDX, static_cast<uint64_t>(in.opcode == Opcode::kFcvtzs ? 1 : 0));
        E.mov_ri(false, RCX, outBits);
        E.mov_ri(false, R8, arg4);
        callHelperName(rmode ? "xlt_fp_to_int_rmode" : "xlt_fp_to_fixed");
        if (toFp) writeFp(d, RAX);
        else writeRegRef(d.reg, RAX);
        flush();
        return;
    }
    case Opcode::kFcvt: {
        const uint32_t from_prec = fpPrecWidth(in.operands[1].vec_width);
        const uint32_t to_prec = fpPrecWidth(in.operands[0].vec_width);
        if (fp_sse_en && from_prec != to_prec && from_prec <= 1u && to_prec <= 1u &&
            in.operands[1].vec_index == 0 && in.operands[0].vec_index == 0) {
            const int srcOff = static_cast<int>(kCpuVecOff) + 16 * in.operands[1].vec;
            const int dstOff = static_cast<int>(kCpuVecOff) + 16 * in.operands[0].vec;
            const int slow = E.label();
            const int done = E.label();
            E.test_mem_imm32(RSP, SLOT_FPCR, 0x07c00000u);
            E.jcc(5, slow);
            E.sse_rr(0x00, 0x57, 0, 0); /* xorps xmm0, xmm0 (clears upper bits) */
            if (from_prec == 0u) {
                /* f32 -> f64 */
                E.sse_rmem(0xF3, 0x5A, 0, R15, srcOff); /* cvtss2sd xmm0, [r15+src] */
                E.sse_rr(0x66, 0x2E, 0, 0);             /* ucomisd xmm0, xmm0 */
                E.jcc(10, slow);                        /* jp slow (NaN) */
            } else {
                /* f64 -> f32: fallback on NaN or inexact/underflow so FPSR IXC/UFC matches */
                E.sse_rmem(0xF2, 0x5A, 0, R15, srcOff); /* cvtsd2ss xmm0, [r15+src] */
                E.sse_rr(0x00, 0x2E, 0, 0);             /* ucomiss xmm0, xmm0 */
                E.jcc(10, slow);                        /* jp slow (NaN) */
                E.sse_rr(0xF3, 0x5A, 1, 0);             /* cvtss2sd xmm1, xmm0 */
                E.sse_rmem(0x66, 0x2E, 1, R15, srcOff); /* ucomisd xmm1, [r15+src] */
                E.jcc(5, slow);                         /* jne slow (inexact/underflow) */
            }
            E.sse_rmem(0x00, 0x11, 0, R15, dstOff); /* movups [r15+dst], xmm0 */
            E.bind(done);
            fp_slow_ops.push_back(FpSlowOp{slow, done, 2, static_cast<uint8_t>(to_prec),
                                           static_cast<uint8_t>(from_prec),
                                           static_cast<uint8_t>(in.operands[0].vec),
                                           static_cast<uint8_t>(in.operands[1].vec), 0, in.pc,
                                           rcSnapshotDirty()});
            return;
        }
        readFp(in.operands[1], RDI);
        E.mov_ri(false, RSI, from_prec);
        E.mov_ri(false, RDX, to_prec);
        loadFpcr(RCX);
        callHelperName("xlt_fp_convert");
        writeFp(in.operands[0], RAX);
        flush();
        return;
    }
    case Opcode::kFabs: {
        const uint32_t w = in.operands[0].vec_width;
        if (in.vec_lanes) {
            const uint64_t mask = w == 8 ? 0x7fffffffffffffffULL
                                         : (w == 4 ? 0x7fffffff7fffffffULL
                                                   : 0x7fff7fff7fff7fffULL);
            const bool is128 = ((in.raw >> 30) & 1u) != 0;
            const int soff = static_cast<int>(kCpuVecOff) + 16 * in.operands[1].vec;
            const int doff = static_cast<int>(kCpuVecOff) + 16 * in.operands[0].vec;
            E.mov_ri(true, RCX, mask);
            E.mov_rmem(true, RAX, R15, soff);
            E.alu_rr(4, true, RAX, RCX);
            E.mov_mreg(true, R15, doff, RAX);
            if (is128) {
                E.mov_rmem(true, RAX, R15, soff + 8);
                E.alu_rr(4, true, RAX, RCX);
                E.mov_mreg(true, R15, doff + 8, RAX);
            } else {
                E.mov_ri(true, RAX, 0);
                E.mov_mreg(true, R15, doff + 8, RAX);
            }
            return;
        }
        const uint64_t mask = w == 8 ? 0x7fffffffffffffffULL
                                     : (w == 4 ? 0x7fffffffULL : 0x7fffULL);
        readFp(in.operands[1], RAX);
        andImmReg(true, RAX, mask);
        writeFp(in.operands[0], RAX);
        return;
    }
    case Opcode::kFneg: {
        const uint32_t w = in.operands[0].vec_width;
        if (in.vec_lanes) {
            const uint64_t sign = w == 8 ? 0x8000000000000000ULL
                                         : (w == 4 ? 0x8000000080000000ULL
                                                   : 0x8000800080008000ULL);
            const bool is128 = ((in.raw >> 30) & 1u) != 0;
            const int soff = static_cast<int>(kCpuVecOff) + 16 * in.operands[1].vec;
            const int doff = static_cast<int>(kCpuVecOff) + 16 * in.operands[0].vec;
            E.mov_ri(true, RCX, sign);
            E.mov_rmem(true, RAX, R15, soff);
            E.alu_rr(6, true, RAX, RCX);
            E.mov_mreg(true, R15, doff, RAX);
            if (is128) {
                E.mov_rmem(true, RAX, R15, soff + 8);
                E.alu_rr(6, true, RAX, RCX);
                E.mov_mreg(true, R15, doff + 8, RAX);
            } else {
                E.mov_ri(true, RAX, 0);
                E.mov_mreg(true, R15, doff + 8, RAX);
            }
            return;
        }
        const uint64_t sign = w == 8 ? (1ULL << 63) : (w == 4 ? (1ULL << 31) : (1ULL << 15));
        readFp(in.operands[1], RAX);
        E.mov_ri(true, RCX, sign);
        E.alu_rr(6, true, RAX, RCX);
        writeFp(in.operands[0], RAX);
        return;
    }
    case Opcode::kFsqrt: {
        const uint32_t prec = fpPrecWidth(in.operands[0].vec_width);
        if (fp_sse_en && prec <= 1u && in.operands[1].vec_index == 0 &&
            in.operands[0].vec_index == 0) {
            const int srcOff = static_cast<int>(kCpuVecOff) + 16 * in.operands[1].vec;
            const int dstOff = static_cast<int>(kCpuVecOff) + 16 * in.operands[0].vec;
            const int slow = E.label();
            const int done = E.label();
            const uint8_t pfx = prec == 1u ? 0xF2 : 0xF3;
            E.test_mem_imm32(RSP, SLOT_FPCR, 0x07c00000u);
            E.jcc(5, slow);
            E.sse_rr(0x00, 0x57, 0, 0);                     /* xorps xmm0, xmm0 */
            E.sse_rmem(pfx, 0x51, 0, R15, srcOff);          /* sqrtss/sqrtsd xmm0, [r15+src] */
            E.sse_rr(prec == 1u ? 0x66 : 0x00, 0x2E, 0, 0); /* ucomiss/d xmm0, xmm0 */
            E.jcc(10, slow);                                /* jp slow (NaN / neg sqrt) */
            E.sse_rmem(0x00, 0x11, 0, R15, dstOff);         /* movups [r15+dst], xmm0 */
            E.bind(done);
            fp_slow_ops.push_back(FpSlowOp{slow, done, 1, 0, static_cast<uint8_t>(prec),
                                           static_cast<uint8_t>(in.operands[0].vec),
                                           static_cast<uint8_t>(in.operands[1].vec), 0, in.pc,
                                           rcSnapshotDirty()});
            return;
        }
        readFp(in.operands[1], RSI);
        E.mov_ri(false, RDI, 6);
        E.mov_ri(false, RDX, prec);
        loadFpcr(RCX);
        callHelperName("xlt_fp_unary");
        writeFp(in.operands[0], RAX);
        flush();
        return;
    }
    case Opcode::kFrinta:
    case Opcode::kFrintn:
    case Opcode::kFrintp:
    case Opcode::kFrintm:
    case Opcode::kFrintz:
    case Opcode::kFrintx:
    case Opcode::kFrinti:
    case Opcode::kFrint32z:
    case Opcode::kFrint32x:
    case Opcode::kFrint64z:
    case Opcode::kFrint64x: {
        uint32_t rop = 0;
        switch (in.opcode) {
        case Opcode::kFrinta: rop = 0; break;
        case Opcode::kFrintn: rop = 1; break;
        case Opcode::kFrintp: rop = 2; break;
        case Opcode::kFrintm: rop = 3; break;
        case Opcode::kFrintz: rop = 4; break;
        case Opcode::kFrintx: rop = 5; break;
        case Opcode::kFrinti: rop = 5; break;
        case Opcode::kFrint32z: rop = 6; break;
        case Opcode::kFrint32x: rop = 7; break;
        case Opcode::kFrint64z: rop = 8; break;
        default: rop = 9; break;
        }
        readFp(in.operands[1], RSI);
        E.mov_ri(false, RDI, rop);
        E.mov_ri(false, RDX, fpPrecWidth(in.operands[0].vec_width));
        loadFpcr(RCX);
        callHelperName("xlt_fp_round");
        writeFp(in.operands[0], RAX);
        flush();
        return;
    }
    case Opcode::kFadd:
    case Opcode::kFsub:
    case Opcode::kFmul:
    case Opcode::kFdiv:
    case Opcode::kFmin:
    case Opcode::kFmax:
    case Opcode::kFminnm:
    case Opcode::kFmaxnm: {
        uint32_t fop = 0;
        switch (in.opcode) {
        case Opcode::kFadd: fop = 0; break;
        case Opcode::kFsub: fop = 1; break;
        case Opcode::kFmul: fop = 2; break;
        case Opcode::kFdiv: fop = 3; break;
        case Opcode::kFmin: fop = 7; break;
        case Opcode::kFmax: fop = 8; break;
        case Opcode::kFminnm: fop = 9; break;
        default: fop = 10; break;
        }
        const uint32_t prec = fpPrecWidth(in.operands[0].vec_width);
        if (fp_sse_en && fop <= 3u && prec <= 1u && in.operands[1].vec_index == 0 &&
            in.operands[2].vec_index == 0 && in.operands[0].vec_index == 0) {
            const int src1Off = static_cast<int>(kCpuVecOff) + 16 * in.operands[1].vec;
            const int src2Off = static_cast<int>(kCpuVecOff) + 16 * in.operands[2].vec;
            const int dstOff = static_cast<int>(kCpuVecOff) + 16 * in.operands[0].vec;
            const int slow = E.label();
            const int done = E.label();
            const uint8_t pfx = prec == 1u ? 0xF2 : 0xF3;
            const uint8_t sseOp =
                fop == 0u ? 0x58 : (fop == 1u ? 0x5C : (fop == 2u ? 0x59 : 0x5E));
            E.test_mem_imm32(RSP, SLOT_FPCR, 0x07c00000u);
            E.jcc(5, slow);
            E.sse_rmem(pfx, 0x10, 0, R15, src1Off); /* movss/d xmm0, [r15+rn] (zeros hi) */
            E.sse_rmem(pfx, sseOp, 0, R15, src2Off); /* add/sub/mul/div ss/sd xmm0, [r15+rm] */
            E.sse_rr(prec == 1u ? 0x66 : 0x00, 0x2E, 0, 0); /* ucomiss/d xmm0, xmm0 */
            E.jcc(10, slow);                                /* jp slow (NaN) */
            E.sse_rmem(0x00, 0x11, 0, R15, dstOff);         /* movups [r15+rd], xmm0 */
            E.bind(done);
            fp_slow_ops.push_back(FpSlowOp{slow, done, 0, static_cast<uint8_t>(fop),
                                           static_cast<uint8_t>(prec),
                                           static_cast<uint8_t>(in.operands[0].vec),
                                           static_cast<uint8_t>(in.operands[1].vec),
                                           static_cast<uint8_t>(in.operands[2].vec), in.pc,
                                           rcSnapshotDirty()});
            return;
        }
        readFp(in.operands[1], RSI);
        readFp(in.operands[2], RDX);
        E.mov_ri(false, RDI, fop >= 7 ? fop - 7 : fop);
        E.mov_ri(false, RCX, prec);
        loadFpcr(R8);
        callHelperName(fop >= 7 ? "xlt_fp_minmax" : "xlt_fp_binary");
        writeFp(in.operands[0], RAX);
        flush();
        return;
    }
    case Opcode::kFmadd:
    case Opcode::kFmsub:
    case Opcode::kFnmadd:
    case Opcode::kFnmsub: {
        uint32_t fop = 0;
        switch (in.opcode) {
        case Opcode::kFmadd: fop = 0; break;
        case Opcode::kFmsub: fop = 1; break;
        case Opcode::kFnmadd: fop = 2; break;
        default: fop = 3; break;
        }
        readFp(in.operands[1], RDI);
        readFp(in.operands[2], RSI);
        readFp(in.operands[3], RDX);
        E.mov_ri(false, RCX, fpPrecWidth(in.operands[0].vec_width));
        E.mov_ri(false, R8, fop);
        loadFpcr(R9);
        callHelperName("xlt_fp_fma");
        writeFp(in.operands[0], RAX);
        flush();
        return;
    }
    case Opcode::kFnmul: {
        const uint32_t prec = fpPrecWidth(in.operands[0].vec_width);
        readFp(in.operands[1], RSI);
        readFp(in.operands[2], RDX);
        E.mov_ri(false, RDI, 2);
        E.mov_ri(false, RCX, prec);
        loadFpcr(R8);
        callHelperName("xlt_fp_binary");
        E.mov_rr(true, RSI, RAX);
        E.mov_ri(false, RDI, 5);
        E.mov_ri(false, RDX, prec);
        loadFpcr(RCX);
        callHelperName("xlt_fp_unary");
        writeFp(in.operands[0], RAX);
        flush();
        return;
    }
    case Opcode::kFcmp:
    case Opcode::kFcmpe: {
        const uint32_t prec = fpPrecWidth(in.operands[0].vec_width);
        if (fp_fast_en && prec <= 1u && in.operands[0].vec_index == 0 &&
            (!fpVecOk(in, 1) || in.operands[1].vec_index == 0)) {
            const int off0 = static_cast<int>(kCpuVecOff) + 16 * in.operands[0].vec;
            E.sse_rmem(prec == 1u ? 0xF2 : 0xF3, 0x10, 0, R15, off0);
            if (fpVecOk(in, 1)) {
                const int off1 = static_cast<int>(kCpuVecOff) + 16 * in.operands[1].vec;
                E.sse_rmem(prec == 1u ? 0x66 : 0x00, 0x2E, 0, R15, off1);
            } else {
                E.sse_rr(0x00, 0x57, 1, 1);
                E.sse_rr(prec == 1u ? 0x66 : 0x00, 0x2E, 0, 1);
            }
            E.mov_ri(false, R14, 0x20000000u);
            E.mov_ri(false, RAX, 0x80000000u);
            E.cmovcc(false, 2, R14, RAX);
            E.mov_ri(false, RAX, 0x60000000u);
            E.cmovcc(false, 4, R14, RAX);
            E.mov_ri(false, RAX, 0x30000000u);
            E.cmovcc(false, 10, R14, RAX);
            return;
        }
        readFp(in.operands[0], RDI);
        if (fpVecOk(in, 1)) readFp(in.operands[1], RSI);
        else E.mov_ri(true, RSI, 0);
        E.mov_ri(false, RDX, prec);
        callHelperName("xlt_fp_compare");
        andImmReg(false, RAX, 0xf);
        E.shift_ri(4, false, RAX, 28);
        E.mov_rr(false, R14, RAX);
        return;
    }
    case Opcode::kFccmp:
    case Opcode::kFccmpe: {
        const uint32_t prec = fpPrecWidth(in.operands[0].vec_width);
        if (fp_fast_en && prec <= 1u && in.operands[0].vec_index == 0 &&
            in.operands[1].vec_index == 0) {
            evalCondTo(cc, R9);
            const int off0 = static_cast<int>(kCpuVecOff) + 16 * in.operands[0].vec;
            const int off1 = static_cast<int>(kCpuVecOff) + 16 * in.operands[1].vec;
            E.sse_rmem(prec == 1u ? 0xF2 : 0xF3, 0x10, 0, R15, off0);
            E.sse_rmem(prec == 1u ? 0x66 : 0x00, 0x2E, 0, R15, off1);
            E.mov_ri(false, RDX, 0x20000000u);
            E.mov_ri(false, RAX, 0x80000000u);
            E.cmovcc(false, 2, RDX, RAX);
            E.mov_ri(false, RAX, 0x60000000u);
            E.cmovcc(false, 4, RDX, RAX);
            E.mov_ri(false, RAX, 0x30000000u);
            E.cmovcc(false, 10, RDX, RAX);
            E.mov_ri(false, R8, static_cast<uint64_t>(in.operands[2].imm & 0xf) << 28);
            E.test_rr(false, R9, R9);
            E.cmovcc(false, 4, RDX, R8);
            E.mov_rr(false, R14, RDX);
            return;
        }
        readFp(in.operands[0], RDI);
        readFp(in.operands[1], RSI);
        E.mov_ri(false, RDX, prec);
        callHelperName("xlt_fp_compare");
        E.mov_rr(false, RDX, RAX);
        andImmReg(false, RDX, 0xf);
        evalCondTo(cc, R9);
        E.mov_ri(false, R8, static_cast<uint64_t>(in.operands[2].imm & 0xf));
        E.test_rr(false, R9, R9);
        E.cmovcc(false, 4, RDX, R8);
        E.shift_ri(4, false, RDX, 28);
        E.mov_rr(false, R14, RDX);
        return;
    }
    case Opcode::kFcsel: {
        evalCondTo(cc, R9);
        readFp(in.operands[1], RAX);
        readFp(in.operands[2], RCX);
        E.test_rr(false, R9, R9);
        E.cmovcc(true, 4, RAX, RCX);
        writeFp(in.operands[0], RAX);
        return;
    }
    case Opcode::kFjcvtzs: {
        readFp(in.operands[1], RDI);
        callHelperName("xlt_fp_fjcvtzs");
        E.mov_rr(true, RCX, RAX);
        E.mov_rr(false, RDX, RAX);
        writeRegRef(in.operands[0].reg, RDX);
        E.shift_ri(5, true, RCX, 32);
        andImmReg(false, RCX, 1);
        E.shift_ri(4, false, RCX, 30);
        E.mov_rr(false, R14, RCX);
        flush();
        return;
    }
    default:
        fail("emitFp unsupported opcode");
        return;
    }
}

void Builder::emitVec(const Insn &in)
{
    auto vOff = [](const Operand &o) { return static_cast<int>(kCpuVecOff) + 16 * o.vec; };
    auto loadLo = [&](const Operand &o, int dst) { E.mov_rmem(true, dst, R15, vOff(o)); };
    auto loadHi = [&](const Operand &o, int dst) { E.mov_rmem(true, dst, R15, vOff(o) + 8); };
    auto storeLo = [&](const Operand &o, int src) { E.mov_mreg(true, R15, vOff(o), src); };
    auto storeHi = [&](const Operand &o, int src) { E.mov_mreg(true, R15, vOff(o) + 8, src); };
    const uint64_t pc = in.pc;
    auto sOff = [](int field) { return static_cast<int>(HWMMU_OFF_VEC_SCRATCH) + field * 8; };
    auto sSet = [&](int field, uint64_t val) {
        E.mov_ri(true, RAX, val);
        E.mov_mreg(true, R15, sOff(field), RAX);
    };
    auto sSetLo = [&](int field, const Operand &o) {
        E.mov_rmem(true, RAX, R15, vOff(o));
        E.mov_mreg(true, R15, sOff(field), RAX);
    };
    auto sSetHi = [&](int field, const Operand &o) {
        E.mov_rmem(true, RAX, R15, vOff(o) + 8);
        E.mov_mreg(true, R15, sOff(field), RAX);
    };
    auto sVec = [&](int field, const Operand &o, bool hi) {
        sSetLo(field, o);
        if (hi) sSetHi(field + 1, o);
        else sSet(field + 1, 0);
    };
    auto sRet = [&](const Operand &d, bool zero_hi) {
        E.mov_rmem(true, RAX, R15, sOff(HWMMU_VF_OUTLO));
        storeLo(d, RAX);
        if (zero_hi) {
            E.mov_ri(false, RAX, 0);
            storeHi(d, RAX);
        } else {
            E.mov_rmem(true, RAX, R15, sOff(HWMMU_VF_OUTHI));
            storeHi(d, RAX);
        }
    };
    auto sCall = [&](int fam) {
        sSet(HWMMU_VF_FAMILY, static_cast<uint64_t>(fam));
        E.lea(RDI, R15, static_cast<int64_t>(HWMMU_OFF_VEC_SCRATCH));
        E.mov_rr(true, RSI, R15);
        E.lea(RDX, R15, static_cast<int64_t>(HWMMU_OFF_VEC_MEMBUF));
        E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE));
        E.alu_ri(5, true, RSP, 8);
        E.call_reg(R11);
        E.alu_ri(0, true, RSP, 8);
    };
    switch (in.opcode) {
    case Opcode::kVecMovi:
    case Opcode::kVecMvni:
    case Opcode::kVecFmovImm: {
        const int off = vOff(in.operands[0]);
        uint64_t lo = 0, hi = 0;
        if (in.opcode == Opcode::kVecFmovImm)
            xlt_vec_fmov_imm(&lo, &hi, in.operands[1].imm, in.access_width, in.access_count);
        else
            xlt_vec_movi_imm(&lo, &hi, in.operands[1].imm, in.access_width, in.access_count);
        E.mov_ri(true, RAX, lo);
        E.mov_mreg(true, R15, off, RAX);
        if (hi == lo) {
            E.mov_mreg(true, R15, off + 8, RAX);
        } else {
            E.mov_ri(true, RAX, hi);
            E.mov_mreg(true, R15, off + 8, RAX);
        }
        return;
    }
    case Opcode::kVecCopy: {
        const Operand &s = in.operands[1];
        const Operand &d = in.operands[0];
        loadLo(s, RAX);
        storeLo(d, RAX);
        loadHi(s, RAX);
        storeHi(d, RAX);
        return;
    }
    case Opcode::kVecAnd:
    case Opcode::kVecOrr:
    case Opcode::kVecEor:
    case Opcode::kVecBic:
    case Opcode::kVecOrn: {
        const Operand &d = in.operands[0];
        for (int hi = 0; hi < 2; ++hi) {
            if (hi && in.access_width == 8) {
                E.mov_ri(true, R10, 0);
                storeHi(d, R10);
                break;
            }
            loadLo(in.operands[1], RAX);
            loadLo(in.operands[2], RCX);
            if (hi) {
                loadHi(in.operands[1], RAX);
                loadHi(in.operands[2], RCX);
            }
            if (in.opcode == Opcode::kVecAnd) E.alu_rr(4, true, RAX, RCX);
            else if (in.opcode == Opcode::kVecOrr) E.alu_rr(1, true, RAX, RCX);
            else if (in.opcode == Opcode::kVecEor) E.alu_rr(6, true, RAX, RCX);
            else if (in.opcode == Opcode::kVecBic) {
                E.not_r(true, RCX);
                E.alu_rr(4, true, RAX, RCX);
            } else {
                E.not_r(true, RCX);
                E.alu_rr(1, true, RAX, RCX);
            }
            if (hi) storeHi(d, RAX);
            else storeLo(d, RAX);
        }
        return;
    }
    case Opcode::kVecBsl:
    case Opcode::kVecBit:
    case Opcode::kVecBif: {
        const Operand &d = in.operands[0];
        const Operand &vn = in.operands[1];
        const Operand &vm = in.operands[2];
        for (int hi = 0; hi < 2; ++hi) {
            if (hi && in.access_width == 8) {
                E.mov_ri(true, R10, 0);
                storeHi(d, R10);
                break;
            }
            if (in.opcode == Opcode::kVecBsl) {
                if (hi) { loadHi(d, RDX); loadHi(vn, RAX); loadHi(vm, RCX); }
                else { loadLo(d, RDX); loadLo(vn, RAX); loadLo(vm, RCX); }
            } else if (in.opcode == Opcode::kVecBit) {
                if (hi) { loadHi(vm, RDX); loadHi(vn, RAX); loadHi(d, RCX); }
                else { loadLo(vm, RDX); loadLo(vn, RAX); loadLo(d, RCX); }
            } else {
                if (hi) { loadHi(vm, RDX); loadHi(d, RAX); loadHi(vn, RCX); }
                else { loadLo(vm, RDX); loadLo(d, RAX); loadLo(vn, RCX); }
            }
            E.alu_rr(4, true, RAX, RDX);
            E.not_r(true, RDX);
            E.alu_rr(4, true, RCX, RDX);
            E.alu_rr(1, true, RAX, RCX);
            if (hi) storeHi(d, RAX);
            else storeLo(d, RAX);
        }
        return;
    }
    case Opcode::kVecExt: {
        const unsigned width = in.access_width == 8 ? 8u : 16u;
        const int d = vOff(in.operands[0]);
        const uint8_t idx = static_cast<uint8_t>(in.operands[3].imm & (width - 1u));
        if (width == 16u) {
            E.sse_rmem(0xF3, 0x6F, 0, R15, vOff(in.operands[2])); /* xmm0 = Vm (high) */
            E.sse_rmem(0xF3, 0x6F, 1, R15, vOff(in.operands[1])); /* xmm1 = Vn (low) */
            E.sse_palignr(0, 1, idx);                             /* xmm0 = (Vm:Vn) >> (idx*8) */
            E.sse_rmem(0xF3, 0x7F, 0, R15, d);                    /* Vd = xmm0 */
        } else {
            loadLo(in.operands[1], RAX);
            if (idx != 0u) {
                loadLo(in.operands[2], RDX);
                E.shift_ri(5 /* shr */, true, RAX, static_cast<uint8_t>(idx * 8u));
                E.shift_ri(4 /* shl */, true, RDX, static_cast<uint8_t>((8u - idx) * 8u));
                E.alu_rr(1 /* or */, true, RAX, RDX);
            }
            E.mov_mreg(true, R15, d, RAX);
            E.mov_ri(true, R10, 0);
            E.mov_mreg(true, R15, d + 8, R10);
        }
        return;
    }
    case Opcode::kIns: {
        const Operand &d = in.operands[0];
        const Operand &s = in.operands[1];
        const unsigned w = d.vec_width;
        const int dst_off = vOff(d) + static_cast<int>(d.vec_index) * static_cast<int>(w);
        if (s.kind == OperandKind::kVec) {
            const int src_off = vOff(s) + static_cast<int>(s.vec_index) * static_cast<int>(w);
            emitFastLoad(R15, src_off, w, false, RAX);
        } else {
            readRegRef(s.reg, RAX);
        }
        E.store_mreg(w, R15, dst_off, RAX);
        return;
    }
    case Opcode::kUmov:
    case Opcode::kSmov: {
        const Operand &d = in.operands[0];
        const Operand &s = in.operands[1];
        const unsigned w = s.vec_width;
        const int src_off = vOff(s) + static_cast<int>(s.vec_index) * static_cast<int>(w);
        emitFastLoad(R15, src_off, w, in.opcode == Opcode::kSmov, RAX);
        writeRegRef(d.reg, RAX);
        return;
    }
    case Opcode::kDup: {
        const Operand &d = in.operands[0];
        if (in.vec_op == 1) {
            const Operand &s = in.operands[1];
            if (P.hw_mmu) {
                sSet(HWMMU_VF_EB, in.access_width);
                sSet(HWMMU_VF_LANES, in.access_count);
                sSet(HWMMU_VF_ELEM, static_cast<uint64_t>(s.vec_index));
                sVec(HWMMU_VF_ALO, s, true);
                sCall(HWMMU_VEC_DUP_ELEM);
                sRet(d, in.access_count * in.access_width <= 8);
                return;
            }
            E.mov_ri(false, RDI, in.access_width);
            E.mov_ri(false, RSI, in.access_count);
            E.mov_ri(false, RDX, static_cast<unsigned>(s.vec_index));
            loadLo(s, RCX);
            loadHi(s, R8);
            const int off = vOff(d);
            E.lea(R9, R15, off);
            E.lea(RAX, R15, off + 8);
            E.mov_mreg(true, RSP, 0, RAX);
            callHelperName("xlt_vec_dup_elem");
            return;
        }
        const unsigned eb = in.access_width;
        const unsigned lanes = in.access_count;
        if (eb == 0 || lanes == 0 || lanes * eb > 16) return;
        readRegRef(in.operands[1].reg, RAX);
        const uint64_t mask = eb == 8 ? ~0ULL : ((1ULL << (eb * 8)) - 1ULL);
        andImmReg(true, RAX, mask);
        if (eb == 1) {
            E.mov_ri(true, RCX, 0x0101010101010101ULL);
            E.imul_rr(true, RAX, RCX);
        } else if (eb == 2) {
            E.mov_rr(true, RCX, RAX);
            E.shift_ri(4, true, RAX, 16);
            E.alu_rr(1, true, RAX, RCX);
            E.mov_rr(true, RCX, RAX);
            E.shift_ri(4, true, RAX, 32);
            E.alu_rr(1, true, RAX, RCX);
        } else if (eb == 4) {
            E.mov_rr(true, RCX, RAX);
            E.shift_ri(4, true, RAX, 32);
            E.alu_rr(1, true, RAX, RCX);
        }
        storeLo(d, RAX);
        if (lanes * eb > 8) storeHi(d, RAX);
        else {
            E.mov_ri(true, R10, 0);
            storeHi(d, R10);
        }
        return;
    }
    case Opcode::kVecLdrLit: {
        if (!P.hw_mmu) {
            fail("vecldrlit without hw_mmu");
            break;
        }
        const Operand &d = in.operands[0];
        uint64_t addr = 0;
        bool found = false;
        for (unsigned i = 1; i < in.operand_count; i++) {
            if (in.operands[i].kind == OperandKind::kImm) {
                addr = in.operands[i].imm;
                found = true;
                break;
            }
        }
        if (!found) {
            fail("vecldrlit missing address");
            break;
        }
        const unsigned width = in.access_width ? in.access_width : 16;
        const int cold_abort = E.label();
        const std::vector<DirtyReg> snap = rcSnapshotDirty();
        E.mov_ri(true, RDI, addr);
        if (width == 16) {
            const size_t rip0 = E.cur_pos();
            E.sse_rmem(0xF3, 0x6F, 0, RDI, 0);
            hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
            E.sse_rmem(0xF3, 0x7F, 0, R15, vOff(d));
        } else {
            const size_t rip0 = E.cur_pos();
            emitFastLoad(RDI, 0, width, false, R8);
            hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
            storeLo(d, R8);
            E.mov_ri(true, R10, 0);
            storeHi(d, R10);
        }
        hw_abort_stubs.push_back(HwAbortStub{cold_abort, pc, snap});
        rcUnpinAll();
        break;
    }
    case Opcode::kVecLd:
    case Opcode::kVecSt: {
        const bool store = in.opcode == Opcode::kVecSt;
        const bool pair = in.access_count == 2;
        const Operand &mo = in.operands[pair ? 2 : 1];
        const unsigned width = in.access_width ? in.access_width : 16;
        bool wb = false;
        RegRef wbreg;
        emitAddr(in, mo, wb, wbreg);
        if (P.hw_mmu) {
            const int cold_abort = E.label();
            const std::vector<DirtyReg> snap = rcSnapshotDirty();
            if (!store) {
                if (!pair) {
                    const Operand &d = in.operands[0];
                    if (width == 16) {
                        const size_t rip0 = E.cur_pos();
                        E.sse_rmem(0xF3, 0x6F, 0, RDI, 0); /* movdqu xmm0, [rdi] */
                        hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                        E.sse_rmem(0xF3, 0x7F, 0, R15, vOff(d)); /* movdqu [r15+d], xmm0 */
                    } else {
                        const size_t rip0 = E.cur_pos();
                        emitFastLoad(RDI, 0, width, false, R8);
                        hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                        storeLo(d, R8);
                        E.mov_ri(true, R10, 0);
                        storeHi(d, R10);
                    }
                } else {
                    const Operand &d0 = in.operands[0];
                    const Operand &d1 = in.operands[1];
                    if (width == 16) {
                        const size_t rip0 = E.cur_pos();
                        E.sse_rmem(0xF3, 0x6F, 0, RDI, 0);
                        const size_t rip1 = E.cur_pos();
                        E.sse_rmem(0xF3, 0x6F, 1, RDI, 16);
                        hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                        hw_ex_recs.push_back(HwExRec{rip1, cold_abort});
                        E.sse_rmem(0xF3, 0x7F, 0, R15, vOff(d0));
                        E.sse_rmem(0xF3, 0x7F, 1, R15, vOff(d1));
                    } else {
                        const size_t rip0 = E.cur_pos();
                        emitFastLoad(RDI, 0, width, false, R8);
                        const size_t rip1 = E.cur_pos();
                        emitFastLoad(RDI, static_cast<int64_t>(width), width, false, R9);
                        hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                        hw_ex_recs.push_back(HwExRec{rip1, cold_abort});
                        storeLo(d0, R8);
                        E.mov_ri(true, R10, 0);
                        storeHi(d0, R10);
                        storeLo(d1, R9);
                        storeHi(d1, R10);
                    }
                }
            } else {
                if (!pair) {
                    const Operand &s = in.operands[0];
                    if (width == 16) {
                        E.sse_rmem(0xF3, 0x6F, 0, R15, vOff(s));
                        const size_t rip0 = E.cur_pos();
                        E.sse_rmem(0xF3, 0x7F, 0, RDI, 0); /* movdqu [rdi], xmm0 */
                        hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                    } else {
                        loadLo(s, R8);
                        const size_t rip0 = E.cur_pos();
                        E.store_mreg(width, RDI, 0, R8);
                        hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                    }
                } else {
                    for (int i = 0; i < 2; ++i) {
                        const Operand &s = in.operands[i];
                        const int64_t off = i * static_cast<int64_t>(width);
                        if (width == 16) {
                            E.sse_rmem(0xF3, 0x6F, 0, R15, vOff(s));
                            const size_t rip_i = E.cur_pos();
                            E.sse_rmem(0xF3, 0x7F, 0, RDI, off);
                            hw_ex_recs.push_back(HwExRec{rip_i, cold_abort});
                        } else {
                            loadLo(s, R8);
                            const size_t rip_i = E.cur_pos();
                            E.store_mreg(width, RDI, off, R8);
                            hw_ex_recs.push_back(HwExRec{rip_i, cold_abort});
                        }
                    }
                }
            }
            hw_abort_stubs.push_back(HwAbortStub{cold_abort, pc, snap});
            rcUnpinAll();
            if (wb) {
                E.mov_rmem(true, RAX, RSP, SLOT_WB);
                writeRegRef(wbreg, RAX);
            }
            return;
        }
        E.mov_mreg(true, RSP, SLOT_ADDR, RDI);
        const unsigned total = pair ? width * 2 : width;
        const int slow = E.label();
        const int done = E.label();
        /* One TLB probe/range check covers the whole instruction; the fast
         * path accesses a contiguous same-page range, while faults and
         * cross-page spans go to a per-part slow stub that preserves P2's
         * commit order. */
        if (P.mmu_on) {
            emitMmuProbe(store, store, total, slow);
            E.mov_rmem(true, R10, RAX, static_cast<int64_t>(kTlbEntryAddendOff));
            E.alu_rr(0, true, RDI, R10);
        } else {
            emitFlatProbe(store, store, total, slow);
            E.mov_rr(true, RDI, R10);
        }
        if (!store) {
            if (!pair) {
                const Operand &d = in.operands[0];
                if (width == 16) {
                    emitFastLoad(RDI, 0, 8, false, RAX);
                    emitFastLoad(RDI, 8, 8, false, R8);
                    storeLo(d, RAX);
                    storeHi(d, R8);
                } else {
                    emitFastLoad(RDI, 0, width, false, R8);
                    storeLo(d, R8);
                    E.mov_ri(true, R10, 0);
                    storeHi(d, R10);
                }
            } else {
                const Operand &d0 = in.operands[0];
                const Operand &d1 = in.operands[1];
                if (width == 16) {
                    emitFastLoad(RDI, 0, 8, false, RAX);
                    emitFastLoad(RDI, 8, 8, false, R8);
                    storeLo(d0, RAX);
                    storeHi(d0, R8);
                    emitFastLoad(RDI, 16, 8, false, RAX);
                    emitFastLoad(RDI, 24, 8, false, R8);
                    storeLo(d1, RAX);
                    storeHi(d1, R8);
                } else {
                    emitFastLoad(RDI, 0, width, false, R8);
                    storeLo(d0, R8);
                    E.mov_ri(true, R10, 0);
                    storeHi(d0, R10);
                    emitFastLoad(RDI, static_cast<int64_t>(width), width, false, R8);
                    storeLo(d1, R8);
                    storeHi(d1, R10);
                }
            }
        } else {
            if (!pair) {
                const Operand &s = in.operands[0];
                if (width == 16) {
                    loadLo(s, RAX);
                    loadHi(s, R8);
                    E.store_mreg(8, RDI, 0, RAX);
                    E.store_mreg(8, RDI, 8, R8);
                } else {
                    loadLo(s, R8);
                    E.store_mreg(width, RDI, 0, R8);
                }
            } else {
                for (int i = 0; i < 2; ++i) {
                    const Operand &s = in.operands[i];
                    const int64_t off = i * static_cast<int64_t>(width);
                    if (width == 16) {
                        loadLo(s, RAX);
                        loadHi(s, R8);
                        E.store_mreg(8, RDI, off, RAX);
                        E.store_mreg(8, RDI, off + 8, R8);
                    } else {
                        loadLo(s, R8);
                        E.store_mreg(width, RDI, off, R8);
                    }
                }
            }
        }
        vec_slow_ops.push_back(VecSlowOp{slow, done, pc, width, pair, store,
                                         in.operands[0].vec,
                                         pair ? in.operands[1].vec : 0u,
                                         rcSnapshotDirty()});
        E.bind(done);
        rcUnpinAll();
        if (wb) {
            E.mov_rmem(true, RAX, RSP, SLOT_WB);
            writeRegRef(wbreg, RAX);
        }
        if (!store && P.mmu_on && vecld_shadow) {
            rcFlushAll();
            const uint64_t meta = static_cast<uint64_t>(width) |
                                  (pair ? (1ULL << 8) : 0ULL) |
                                  (static_cast<uint64_t>(in.operands[0].vec) << 16) |
                                  (static_cast<uint64_t>(pair ? in.operands[1].vec : 0u) << 24);
            E.mov_rr(true, RDI, R15);
            E.mov_ri(true, RSI, pc);
            E.mov_rmem(true, RDX, RSP, SLOT_ADDR);
            E.mov_ri(true, RCX, meta);
            E.mov_rmem(true, R8, RSP, SLOT_EP_LO);
            E.mov_rmem(true, R9, RSP, SLOT_EP_HI);
            callHelperName("xlt_vecld_shadow_check");
        }
        return;
    }

    case Opcode::kVecReduce:
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, in.access_count);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sCall(HWMMU_VEC_REDUCE);
        sRet(in.operands[0], true);
        return;
    case Opcode::kVecCmp: {
        const bool zero = in.operands[2].kind == OperandKind::kImm;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_FLAGS, zero ? 1u : 0u);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        if (zero) {
            sSet(HWMMU_VF_BLO, 0);
            sSet(HWMMU_VF_BHI, 0);
        } else {
            sVec(HWMMU_VF_BLO, in.operands[1 + 1], true);
        }
        sCall(HWMMU_VEC_CMP);
        sRet(in.operands[0], in.access_width * in.access_count <= 8);
        return;
    }
    case Opcode::kVecAdd:
    case Opcode::kVecSub: {
        const bool scalar = in.operands[0].vas == 0 && in.access_count == 1;
        const Operand &d = in.operands[0];
        const Operand &n = in.operands[1];
        const Operand &m = in.operands[2];
        const bool is_add = in.opcode == Opcode::kVecAdd;
        if (!scalar) {
            const uint8_t opc = is_add
                ? (in.access_width == 1 ? 0xFC : in.access_width == 2 ? 0xFD
                   : in.access_width == 4 ? 0xFE : 0xD4)
                : (in.access_width == 1 ? 0xF8 : in.access_width == 2 ? 0xF9
                   : in.access_width == 4 ? 0xFA : 0xFB);
            E.sse_rmem(0xF3, 0x6F, 0, R15, vOff(n));
            E.sse_rmem(0xF3, 0x6F, 1, R15, vOff(m));
            E.sse_rr(0x66, opc, 0, 1);
            E.sse_rmem(0xF3, 0x7F, 0, R15, vOff(d));
            if (vec_is_64(d.vas)) {
                E.mov_ri(true, RAX, 0);
                storeHi(d, RAX);
            }
            return;
        }
        if (in.access_width == 4 || in.access_width == 8) {
            const bool q = in.access_width == 8;
            E.mov_rmem(q, RAX, R15, vOff(n));
            E.mov_rmem(q, RCX, R15, vOff(m));
            E.alu_rr(is_add ? 0 : 5, q, RAX, RCX);
            storeLo(d, RAX);
            E.mov_ri(true, RAX, 0);
            storeHi(d, RAX);
            return;
        }
        sSet(HWMMU_VF_OP, in.opcode == Opcode::kVecAdd ? 0u : 1u);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_FLAGS, scalar ? 1u : 0u);
        sVec(HWMMU_VF_ALO, in.operands[1], !scalar);
        sVec(HWMMU_VF_BLO, in.operands[2], !scalar);
        sCall(HWMMU_VEC_ARITH);
        sRet(in.operands[0], scalar || vec_is_64(in.operands[0].vas));
        return;
    }
    case Opcode::kVecNeg:
    case Opcode::kVecAbs:
        sSet(HWMMU_VF_OP, in.opcode == Opcode::kVecNeg ? 0u : 1u);
        sSet(HWMMU_VF_EB, in.access_width);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sCall(HWMMU_VEC_UNARY);
        sRet(in.operands[0], in.access_width * in.access_count <= 8);
        return;
    case Opcode::kVecMinMax:
    case Opcode::kVecMinMaxP:
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, in.access_count);
        sSet(HWMMU_VF_FLAGS, in.opcode == Opcode::kVecMinMaxP ? 1u : 0u);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sCall(HWMMU_VEC_MINMAX);
        sRet(in.operands[0], vec_is_64(in.operands[0].vas));
        return;
    case Opcode::kVecShiftImm: {
        const unsigned deb = vec_elem_size(in.operands[0].vas);
        const unsigned seb = vec_elem_size(in.operands[1].vas);
        const bool narrow = seb > deb;
        const unsigned lanes = narrow ? 16u / seb : 16u / deb;
        const unsigned doff = (narrow && in.vec_upper) ? (16u / deb) / 2u : 0u;
        const Operand &sd = in.operands[0];
        const Operand &sn = in.operands[1];
        const unsigned shift = static_cast<unsigned>(in.operands[2].imm);
        const unsigned out_bytes = lanes * deb;
        const unsigned vop = in.vec_op;
        const bool sse_shape = !narrow && doff == 0 && deb == seb &&
                               (deb == 2 || deb == 4 || deb == 8) &&
                               (out_bytes == 8 || out_bytes == 16);
        if (sse_shape && (vop == 0 || vop == 1 || vop == 2 || vop == 8 || vop == 9)) {
            const bool zero_hi = vec_is_64(sd.vas);
            if ((vop == 2 || vop == 8) && deb == 8) {
                const uint8_t amt = static_cast<uint8_t>(shift >= 64 ? 63 : shift);
                E.mov_rmem(true, RAX, R15, vOff(sn));
                E.shift_ri(7, true, RAX, amt);
                if (lanes > 1) {
                    E.mov_rmem(true, RCX, R15, vOff(sn) + 8);
                    E.shift_ri(7, true, RCX, amt);
                }
                if (vop == 8) {
                    E.mov_rmem(true, RDX, R15, vOff(sd));
                    E.alu_rr(0, true, RAX, RDX);
                    if (lanes > 1) {
                        E.mov_rmem(true, RDX, R15, vOff(sd) + 8);
                        E.alu_rr(0, true, RCX, RDX);
                    }
                }
                storeLo(sd, RAX);
                if (zero_hi) {
                    E.mov_ri(true, RAX, 0);
                    storeHi(sd, RAX);
                } else if (lanes > 1) {
                    storeHi(sd, RCX);
                } else {
                    E.mov_ri(true, RAX, 0);
                    storeHi(sd, RAX);
                }
                return;
            }
            E.sse_rmem(0xF3, 0x6F, 0, R15, vOff(sn));
            if (vop == 0) {
                const uint8_t opc = deb == 2 ? 0x71 : deb == 4 ? 0x72 : 0x73;
                E.sse_shift_imm(opc, 6, 0, static_cast<uint8_t>(shift));
            } else if (vop == 1 || vop == 9) {
                const uint8_t opc = deb == 2 ? 0x71 : deb == 4 ? 0x72 : 0x73;
                E.sse_shift_imm(opc, 2, 0, static_cast<uint8_t>(shift));
            } else {
                const uint8_t opc = deb == 2 ? 0x71 : 0x72;
                E.sse_shift_imm(opc, 4, 0, static_cast<uint8_t>(shift));
            }
            if (vop == 8 || vop == 9) {
                const uint8_t padd = deb == 1 ? 0xFC : deb == 2 ? 0xFD : deb == 4 ? 0xFE : 0xD4;
                E.sse_rmem(0xF3, 0x6F, 1, R15, vOff(sd));
                E.sse_rr(0x66, padd, 0, 1);
            }
            E.sse_rmem(0xF3, 0x7F, 0, R15, vOff(sd));
            if (zero_hi) {
                E.mov_ri(true, RAX, 0);
                storeHi(sd, RAX);
            }
            return;
        }
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, deb);
        sSet(HWMMU_VF_LANES, seb);
        sSet(HWMMU_VF_ELEM, lanes);
        sSet(HWMMU_VF_FLAGS, doff);
        sSet(HWMMU_VF_X0, static_cast<uint64_t>(in.operands[2].imm));
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_OLDLO, in.operands[0], true);
        sCall(HWMMU_VEC_SHIFT_IMM);
        sRet(in.operands[0], vec_is_64(in.operands[0].vas));
        return;
    }
    case Opcode::kVecShiftReg: {
        const unsigned eb = vec_elem_size(in.operands[0].vas);
        const unsigned lanes = (vec_is_64(in.operands[0].vas) ? 8u : 16u) / eb;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, eb);
        sSet(HWMMU_VF_LANES, lanes);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sCall(HWMMU_VEC_SHIFT_REG);
        sRet(in.operands[0], vec_is_64(in.operands[0].vas));
        return;
    }
    case Opcode::kVecSat: {
        const bool scalar = in.operands[0].vas == 0 && in.access_count == 1;
        const unsigned eb = scalar ? in.access_width : vec_elem_size(in.operands[0].vas);
        const unsigned lanes = scalar ? 1u : (vec_is_64(in.operands[0].vas) ? 8u : 16u) / eb;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, eb);
        sSet(HWMMU_VF_LANES, lanes);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sCall(HWMMU_VEC_SAT);
        sRet(in.operands[0], scalar || vec_is_64(in.operands[0].vas));
        return;
    }
    case Opcode::kVecMul: {
        const unsigned eb = in.operands[0].vas != 0 ? vec_elem_size(in.operands[0].vas)
                                                      : in.access_width;
        const unsigned lanes = in.access_count;
        const int elem = in.operands[2].vec_index >= 0 ? in.operands[2].vec_index : -1;
        const bool fast64 = elem < 0 && in.vec_op <= 2 && (eb == 1 || eb == 2 || eb == 4) &&
                            lanes * eb == 8;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, eb);
        sSet(HWMMU_VF_LANES, lanes);
        sSet(HWMMU_VF_ELEM, static_cast<uint64_t>(static_cast<int64_t>(elem)));
        sVec(HWMMU_VF_ALO, in.operands[1], !fast64);
        sVec(HWMMU_VF_BLO, in.operands[2], !fast64);
        sVec(HWMMU_VF_OLDLO, in.operands[0], !fast64);
        sCall(HWMMU_VEC_MUL);
        sRet(in.operands[0], fast64);
        return;
    }
    case Opcode::kVecMulWide: {
        const bool scalar = in.operands[0].vas == 0;
        const unsigned deb = scalar ? in.operands[0].vec_width : vec_elem_size(in.operands[0].vas);
        const unsigned seb = scalar ? in.operands[1].vec_width : vec_elem_size(in.operands[1].vas);
        const unsigned lanes = scalar ? 1u : 16u / deb;
        const unsigned so = (!scalar && in.vec_upper) ? (16u / seb) / 2u : 0u;
        const int elem = in.operands[2].vec_index >= 0 ? in.operands[2].vec_index : -1;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, deb);
        sSet(HWMMU_VF_LANES, seb);
        sSet(HWMMU_VF_ELEM, lanes);
        sSet(HWMMU_VF_FLAGS, 0);
        sSet(HWMMU_VF_X0, so);
        sSet(HWMMU_VF_X1, static_cast<uint64_t>(static_cast<int64_t>(elem)));
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sVec(HWMMU_VF_OLDLO, in.operands[0], true);
        sCall(HWMMU_VEC_MUL_WIDE);
        sRet(in.operands[0], false);
        return;
    }
    case Opcode::kVecWideAddSub: {
        const unsigned deb = vec_elem_size(in.operands[0].vas);
        const unsigned seb = vec_elem_size(in.operands[2].vas);
        const unsigned lanes = 16u / deb;
        const unsigned so = in.vec_upper ? (16u / seb) / 2u : 0u;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, deb);
        sSet(HWMMU_VF_LANES, seb);
        sSet(HWMMU_VF_ELEM, lanes);
        sSet(HWMMU_VF_FLAGS, 0);
        sSet(HWMMU_VF_X0, so);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sCall(HWMMU_VEC_WIDE_ADDSUB);
        sRet(in.operands[0], false);
        return;
    }
    case Opcode::kVecWidenShift: {
        const unsigned deb = vec_elem_size(in.operands[0].vas);
        const unsigned seb = vec_elem_size(in.operands[1].vas);
        const unsigned lanes = 16u / deb;
        const unsigned so = in.vec_upper ? (16u / seb) / 2u : 0u;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, deb);
        sSet(HWMMU_VF_LANES, seb);
        sSet(HWMMU_VF_ELEM, lanes);
        sSet(HWMMU_VF_FLAGS, 0);
        sSet(HWMMU_VF_X0, so);
        sSet(HWMMU_VF_X1, static_cast<uint64_t>(in.operands[2].imm));
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sCall(HWMMU_VEC_WIDEN_SHIFT);
        sRet(in.operands[0], false);
        return;
    }
    case Opcode::kVecNarrow: {
        const unsigned deb = vec_elem_size(in.operands[0].vas);
        const unsigned seb = vec_elem_size(in.operands[1].vas);
        const unsigned lanes = 16u / seb;
        const unsigned doff = in.vec_upper ? (16u / deb) / 2u : 0u;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, deb);
        sSet(HWMMU_VF_LANES, seb);
        sSet(HWMMU_VF_ELEM, lanes);
        sSet(HWMMU_VF_FLAGS, doff);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_OLDLO, in.operands[0], true);
        sCall(HWMMU_VEC_NARROW);
        sRet(in.operands[0], vec_is_64(in.operands[0].vas));
        return;
    }
    case Opcode::kVecAddhn: {
        const unsigned deb = vec_elem_size(in.operands[0].vas);
        const unsigned seb = vec_elem_size(in.operands[1].vas);
        const unsigned lanes = 16u / seb;
        const unsigned doff = in.vec_upper ? (16u / deb) / 2u : 0u;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, deb);
        sSet(HWMMU_VF_LANES, seb);
        sSet(HWMMU_VF_ELEM, lanes);
        sSet(HWMMU_VF_FLAGS, doff);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sVec(HWMMU_VF_OLDLO, in.operands[0], true);
        sCall(HWMMU_VEC_ADDHN);
        sRet(in.operands[0], vec_is_64(in.operands[0].vas));
        return;
    }
    case Opcode::kVecTbl: {
        const unsigned n = in.operand_count;
        const unsigned width = in.access_width != 0 ? in.access_width : 16u;
        const unsigned count = n - 2u;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, width);
        sSet(HWMMU_VF_LANES, count);
        sVec(HWMMU_VF_ALO, in.operands[n - 1], true);
        sVec(HWMMU_VF_OLDLO, in.operands[0], true);
        for (unsigned k = 0; k < 4; ++k) {
            if (k < count) {
                sSetLo(static_cast<int>(HWMMU_VF_X0) + 2 * static_cast<int>(k), in.operands[1 + k]);
                sSetHi(static_cast<int>(HWMMU_VF_X0) + 2 * static_cast<int>(k) + 1, in.operands[1 + k]);
            } else {
                sSet(static_cast<int>(HWMMU_VF_X0) + 2 * static_cast<int>(k), 0);
                sSet(static_cast<int>(HWMMU_VF_X0) + 2 * static_cast<int>(k) + 1, 0);
            }
        }
        sCall(HWMMU_VEC_TBL);
        sRet(in.operands[0], width == 8);
        return;
    }
    case Opcode::kVecZip:
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, in.access_count);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sCall(HWMMU_VEC_ZIP);
        sRet(in.operands[0], false);
        return;
    case Opcode::kVecRev: {
        const unsigned width = in.access_count * in.access_width;
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, width);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sCall(HWMMU_VEC_REV);
        sRet(in.operands[0], width == 8);
        return;
    }
    case Opcode::kVecCnt:
    case Opcode::kVecRbit:
        sSet(HWMMU_VF_OP, in.opcode == Opcode::kVecCnt ? 0u : 1u);
        sSet(HWMMU_VF_EB, in.access_count);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sCall(HWMMU_VEC_CNT_RBIT);
        sRet(in.operands[0], in.access_count == 8);
        return;
    case Opcode::kVecSqUnary:
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, in.access_count);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sCall(HWMMU_VEC_SQ_UNARY);
        sRet(in.operands[0], in.access_width * in.access_count <= 8);
        return;
    case Opcode::kVecAbdAba:
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, in.access_count);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sVec(HWMMU_VF_OLDLO, in.operands[0], true);
        sCall(HWMMU_VEC_ABD);
        sRet(in.operands[0], vec_is_64(in.operands[0].vas));
        return;
    case Opcode::kVecAdalp:
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, in.access_count);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_OLDLO, in.operands[0], true);
        sCall(HWMMU_VEC_ADALP);
        sRet(in.operands[0], false);
        return;
    case Opcode::kVecAddp: {
        if (in.vec_op == 1) {
            sSet(HWMMU_VF_FLAGS, 1);
            sSet(HWMMU_VF_EB, in.access_width);
            sVec(HWMMU_VF_ALO, in.operands[1], true);
            sCall(HWMMU_VEC_ADDP);
            sRet(in.operands[0], true);
            return;
        }
        sSet(HWMMU_VF_FLAGS, 0);
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, in.access_count);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sCall(HWMMU_VEC_ADDP);
        sRet(in.operands[0], false);
        return;
    }
    case Opcode::kVecCrypto: {
        const unsigned n = in.operand_count;
        sSet(HWMMU_VF_OP, in.vec_op);
        sVec(HWMMU_VF_OLDLO, in.operands[0], true);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[n == 2 ? 1 : 2], true);
        sCall(HWMMU_VEC_CRYPTO);
        sRet(in.operands[0], false);
        return;
    }
    case Opcode::kVecCrypto4:
        sSet(HWMMU_VF_OP, in.vec_op);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sVec(HWMMU_VF_CLO, in.operands[3], true);
        sCall(HWMMU_VEC_CRYPTO4);
        sRet(in.operands[0], false);
        return;
    case Opcode::kVecPmull:
        sSet(HWMMU_VF_OP, in.vec_op);
        sSet(HWMMU_VF_EB, in.access_width);
        sVec(HWMMU_VF_ALO, in.operands[1], true);
        sVec(HWMMU_VF_BLO, in.operands[2], true);
        sCall(HWMMU_VEC_PMULL);
        sRet(in.operands[0], false);
        return;
    case Opcode::kVecOrrImm:
    case Opcode::kVecBicImm:
        sSet(HWMMU_VF_EB, in.access_width);
        sSet(HWMMU_VF_LANES, in.access_count);
        sSet(HWMMU_VF_ELEM, in.operands[1].shift_amount);
        sSet(HWMMU_VF_X0, static_cast<uint64_t>(in.operands[1].imm));
        sVec(HWMMU_VF_ALO, in.operands[0], true);
        sCall(in.opcode == Opcode::kVecOrrImm ? HWMMU_VEC_ORR_IMM : HWMMU_VEC_BIC_IMM);
        sRet(in.operands[0], false);
        return;
    case Opcode::kVecLdStruct:
    case Opcode::kVecStStruct: {
        if (!P.hw_mmu) {
            fail("struct vector load/store requires hw_mmu");
            return;
        }
        const bool load = in.opcode == Opcode::kVecLdStruct;
        unsigned memidx = in.operand_count;
        for (unsigned i = 0; i < in.operand_count; ++i)
            if (in.operands[i].kind == OperandKind::kMem) { memidx = i; break; }
        if (memidx < 1 || memidx >= in.operand_count) {
            fail("struct vector load/store shape");
            return;
        }
        const unsigned nvec = memidx;
        const Operand &mo = in.operands[memidx];
        bool wb = false;
        RegRef wbreg;
        emitAddr(in, mo, wb, wbreg);
        int lane = -1;
        uint64_t idxpack = 0;
        for (unsigned i = 0; i < nvec; ++i) {
            idxpack |= static_cast<uint64_t>(in.operands[i].vec) << (8u * i);
            if (in.operands[i].vec_index >= 0) lane = in.operands[i].vec_index;
        }
        const unsigned eb = in.access_width;
        const unsigned lanes = in.access_count;
        const unsigned nbytes = (in.vec_replicate || lane >= 0)
                                    ? nvec * eb
                                    : nvec * lanes * eb;
        const int cold_abort = E.label();
        const std::vector<DirtyReg> snap = rcSnapshotDirty();
        auto setStructScratch = [&]() {
            sSet(HWMMU_VF_OP, in.vec_op);
            sSet(HWMMU_VF_EB, eb);
            sSet(HWMMU_VF_LANES, lanes);
            sSet(HWMMU_VF_ELEM, nvec);
            sSet(HWMMU_VF_FLAGS, in.vec_replicate ? 1u : 0u);
            sSet(HWMMU_VF_X0, idxpack);
            sSet(HWMMU_VF_X1, lane >= 0 ? static_cast<uint64_t>(lane) : 0xffffffffULL);
        };
        if (load) {
            unsigned off = 0;
            while (off < nbytes) {
                unsigned chunk = 8;
                while (chunk > nbytes - off) chunk >>= 1;
                const size_t rip0 = E.cur_pos();
                emitFastLoad(RDI, static_cast<int64_t>(off), chunk, false, R8);
                hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                E.store_mreg(chunk, R15, static_cast<int64_t>(HWMMU_OFF_VEC_MEMBUF) + off, R8);
                off += chunk;
            }
            setStructScratch();
            sCall(HWMMU_VEC_LDSTRUCT);
        } else {
            /* sCall clobbers RDI (helper arg0); preserve the guest base address across it. */
            E.mov_mreg(true, RSP, SLOT_ADDR, RDI);
            setStructScratch();
            sCall(HWMMU_VEC_STSTRUCT);
            E.mov_rmem(true, RDI, RSP, SLOT_ADDR);
            unsigned off = 0;
            while (off < nbytes) {
                unsigned chunk = 8;
                while (chunk > nbytes - off) chunk >>= 1;
                emitFastLoad(R15, static_cast<int64_t>(HWMMU_OFF_VEC_MEMBUF) + off, chunk, false, R8);
                const size_t rip0 = E.cur_pos();
                E.store_mreg(chunk, RDI, static_cast<int64_t>(off), R8);
                hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                off += chunk;
            }
        }
        hw_abort_stubs.push_back(HwAbortStub{cold_abort, pc, snap});
        rcUnpinAll();
        if (wb) {
            E.mov_rmem(true, RAX, RSP, SLOT_WB);
            writeRegRef(wbreg, RAX);
        }
        return;
    }
    default:
        fail("emitVec unsupported opcode");
        return;
    }
}

void Builder::emitHwmmuSvcEret(const Insn &in)
{
    rcFlushAndInvalidateAll();
    /* Commit live NZCV to CpuRegs so the exception helper can pack SPSR/restore NZCV. */
    E.mov_mreg(false, R15, static_cast<int>(kCpuNzcvOff), R14);
    E.lea(RDI, R15, static_cast<int64_t>(HWMMU_OFF_CTRL));
    E.mov_ri(true, RSI, in.pc);
    int hcall_off = 72;
    if (in.opcode == Opcode::kSvc) {
        E.mov_ri(true, RDX, static_cast<uint64_t>((in.raw >> 5) & 0xffffu));
        hcall_off = 64;
    } else if (in.opcode == Opcode::kGxfEnter) {
        E.mov_ri(true, RDX, static_cast<uint64_t>(in.raw & 0x1fu));
        hcall_off = 80;
    } else if (in.opcode == Opcode::kGxfExit) {
        hcall_off = 88;
    }
    E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + hcall_off));
    E.alu_ri(5, true, RSP, 8);
    E.call_reg(R11);
    E.alu_ri(0, true, RSP, 8);
    /* Reload the target RIP from the helper, switch the shadow root (CR3/PCID), then
     * tail-jump into the chain trampoline with RAX=target and fresh NZCV in R14. */
    E.mov_mreg(true, RSP, SLOT_WB, RAX);
    E.mov_ri(false, RAX, 1);
    E.int80();
    E.mov_rmem(true, RAX, RSP, SLOT_WB);
    E.mov_rmem(false, R14, R15, static_cast<int>(kCpuNzcvOff));
    {
        const int lNoSync = E.label();
        const int off = static_cast<int>(HWMMU_OFF_CTRL +
                                         offsetof(KvmVcpuCtrl, sync_tlbi_pending));
        E.mov_rmem(false, R10, R15, off);
        E.test_rr(false, R10, R10);
        E.jcc(4, lNoSync);
        E.mov_ri(false, R10, 0);
        E.mov_mreg(false, R15, off, R10);
        E.mov_rr(true, RSI, RAX);
        E.mov_ri(false, RDI, HWMMU_EXIT_NORMAL);
        E.mov_ri(false, RAX, HWMMU_SYS_EXIT_HOST);
        E.int80();
        E.bind(lNoSync);
    }
    E.jmp(has_chain ? lab_chain : lab_ret);
    emitted_term_jump = true;
}

void Builder::emitSystem(const Insn &in)
{
    if (P.hw_mmu && P.mmu_on && hwmmuSysregFormOk(in) &&
        ((in.opcode == Opcode::kMsr && !hwmmuMsrInline(in)) ||
         (in.opcode == Opcode::kMrs && !hwmmuMrsInline(in)))) {
        rcFlushAndInvalidateAll();
        E.mov_ri(true, RAX, in.pc);
        E.jmp(lab_hwmmu_abort_tramp);
        emitted_term_jump = true;
        return;
    }
    rcFlushAll();
    if (in.opcode == Opcode::kMrs) {
        const uint32_t sr = static_cast<uint32_t>(in.operands[1].sysreg);
        if (sr == 0xda10) {
            E.mov_rr(false, RAX, R14);
            writeRegRef(in.operands[0].reg, RAX);
            return;
        }
        if (P.hw_mmu) {
            if (sr == 0xda16u) { /* SSBS */
                E.mov_rmem(false, RAX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL +
                                           offsetof(KvmVcpuCtrl, pstate)));
                E.shift_ri(5, false, RAX, 12);
                E.alu_ri(4, false, RAX, 1);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr == 0xdf02u) { /* CNTVCT_EL0: TSC-based virtual counter helper */
                E.lea(RDI, R15, static_cast<int64_t>(HWMMU_OFF_CTRL));
                E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + 8));
                E.alu_ri(5, true, RSP, 8);
                E.call_reg(R11);
                E.alu_ri(0, true, RSP, 8);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr == 0xdf19u) { /* CNTV_CTL_EL0: helper computes ISTATUS from ctrl fields */
                E.lea(RDI, R15, static_cast<int64_t>(HWMMU_OFF_CTRL));
                E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + 24));
                E.alu_ri(5, true, RSP, 8);
                E.call_reg(R11);
                E.alu_ri(0, true, RSP, 8);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr == 0xda15u) { /* DIT: pstate bit 24 */
                E.mov_rmem(false, RAX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, pstate)));
                E.shift_ri(5, false, RAX, 24);
                E.alu_ri(4, false, RAX, 1);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr == 0xc213u) { /* PAN: host returns bit 22 encoded */
                E.mov_rmem(false, RAX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, pstate)));
                E.alu_ri(4, false, RAX, static_cast<int32_t>(0x400000u));
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr == 0xc214u) { /* UAO unmodeled on host */
                E.mov_ri(false, RAX, 0);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr == 0xc608u) { /* ISR_EL1: host sync mirror */
                E.mov_rmem(true, RAX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, isr_el1)));
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr >= 0xf7d0u && sr <= 0xf7d7u) {
                static const int ung[8] = {
                    static_cast<int>(offsetof(KvmVcpuCtrl, sp_el1)),
                    static_cast<int>(offsetof(KvmVcpuCtrl, tpidr_el1)),
                    static_cast<int>(offsetof(KvmVcpuCtrl, vbar_el1)),
                    static_cast<int>(offsetof(KvmVcpuCtrl, spsr_el1)),
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 9 * 8),
                    static_cast<int>(offsetof(KvmVcpuCtrl, esr_el1)),
                    static_cast<int>(offsetof(KvmVcpuCtrl, elr_el1)),
                    static_cast<int>(offsetof(KvmVcpuCtrl, far_el1)),
                };
                static const int gd[8] = {
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 10 * 8),
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 11 * 8),
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 12 * 8),
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 13 * 8),
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 9 * 8),
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 14 * 8),
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 15 * 8),
                    static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 16 * 8),
                };
                const unsigned k = sr - 0xf7d0u;
                E.mov_rmem(false, RCX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL) +
                               static_cast<int>(offsetof(KvmVcpuCtrl, cur_guarded)));
                E.mov_rmem(true, RAX, R15, static_cast<int>(HWMMU_OFF_CTRL) + ung[k]);
                E.mov_rmem(true, RDX, R15, static_cast<int>(HWMMU_OFF_CTRL) + gd[k]);
                E.test_rr(false, RCX, RCX);
                E.cmovcc(true, 5, RAX, RDX);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            int gxf_idx = -1;
            switch (sr) {
            case 0xf788u: gxf_idx = 7; break;
            case 0xf78au: gxf_idx = 1; break;
            case 0xf78du: gxf_idx = 0; break;
            case 0xf78eu: gxf_idx = 6; break;
            case 0xf798u: case 0xf799u: gxf_idx = 5; break;
            case 0xf7c1u: gxf_idx = 3; break;
            case 0xf7c2u: gxf_idx = 4; break;
            default: break;
            }
            if (gxf_idx >= 0) {
                E.mov_rmem(true, RAX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, gxf_regs)) +
                               gxf_idx * 8);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            int off = -1;
            bool is32 = false;
            switch (sr) {
            case 0xde82u: off = static_cast<int>(offsetof(KvmVcpuCtrl, tpidr_el0)); break;
            case 0xde83u: off = static_cast<int>(offsetof(KvmVcpuCtrl, tpidrro_el0)); break;
            case 0xc684u: off = static_cast<int>(offsetof(KvmVcpuCtrl, tpidr_el1)); break;
            case 0xc201u: off = static_cast<int>(offsetof(KvmVcpuCtrl, elr_el1)); break;
            case 0xc200u: off = static_cast<int>(offsetof(KvmVcpuCtrl, spsr_el1)); break;
            case 0xc681u: off = static_cast<int>(offsetof(KvmVcpuCtrl, contextidr_el1)); break;
            case 0xc290u: off = static_cast<int>(offsetof(KvmVcpuCtrl, esr_el1)); break;
            case 0xc300u: off = static_cast<int>(offsetof(KvmVcpuCtrl, far_el1)); break;
            case 0xc3a0u: off = static_cast<int>(offsetof(KvmVcpuCtrl, par_el1)); break;
            case 0xc005u: off = static_cast<int>(offsetof(KvmVcpuCtrl, mpidr_el1)); break;
            case 0xc600u: off = static_cast<int>(offsetof(KvmVcpuCtrl, vbar_el1)); break;
            case 0xc080u: off = static_cast<int>(offsetof(KvmVcpuCtrl, sctlr_el1)); break;
            case 0xc100u: off = static_cast<int>(offsetof(KvmVcpuCtrl, ttbr0_el1)); break;
            case 0xc101u: off = static_cast<int>(offsetof(KvmVcpuCtrl, ttbr1_el1)); break;
            case 0xc102u: off = static_cast<int>(offsetof(KvmVcpuCtrl, tcr_el1)); break;
            case 0xc510u: off = static_cast<int>(offsetof(KvmVcpuCtrl, mair_el1)); break;
            case 0xdf00u: off = static_cast<int>(offsetof(KvmVcpuCtrl, cntfrq_el0)); break;
            case 0xd801u: off = static_cast<int>(offsetof(KvmVcpuCtrl, ctr_el0)); break;
            case 0xd807u: off = static_cast<int>(offsetof(KvmVcpuCtrl, dczid_el0)); break;
            case 0xf7c0u: off = static_cast<int>(offsetof(KvmVcpuCtrl, gxf_status_el1)); break;
            case 0xda20u: off = static_cast<int>(offsetof(KvmVcpuCtrl, cached_fpcr)); is32 = true; break;
            case 0xda21u: off = static_cast<int>(offsetof(KvmVcpuCtrl, cached_fpsr)); is32 = true; break;
            default: break;
            }
            if (off >= 0) {
                E.mov_rmem(!is32, RAX, R15, static_cast<int>(HWMMU_OFF_CTRL) + off);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr == 0xc208u) { /* SP_EL0: SPSel==1 -> ctrl->sp_el0, SPSel==0 (EL1t) -> regs->sp */
                E.mov_rmem(true, RAX, R15, static_cast<int>(kCpuSpOff));
                E.mov_rmem(true, RDX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, sp_el0)));
                E.test_mem_imm32(R15,
                                 static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, pstate)),
                                 1u);
                E.cmovcc(true, 5 /* cmovne: SPSel==1 */, RAX, RDX);
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
            if (sr == 0xc212u || sr == 0xda11u || sr == 0xc210u) {
                E.mov_rmem(false, RAX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, pstate)));
                const uint32_t mask = (sr == 0xc212u) ? 0x0cu : ((sr == 0xda11u) ? 0x3c0u : 1u);
                E.alu_ri(4, false, RAX, static_cast<int32_t>(mask));
                writeRegRef(in.operands[0].reg, RAX);
                return;
            }
        }
        if (sr == 0xda21 && fp_flags_possible) emitFpFlushNow();
        E.mov_ri(false, RDI, sr);
        E.mov_ri(true, RSI, in.pc);
        callHelperName("xlt_sysreg_read");
        E.mov_mreg(true, RSP, SLOT_WB, RAX);
        if (sr == 0xd922 || sr == 0xd923) {
            E.mov_ri(false, R14, 0);
            E.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
        }
        callHelperName("xlt_sysreg_trapped");
        E.test_rr(false, RAX, RAX);
        const int cont = E.label();
        E.jcc(4, cont);
        E.mov_rmem(true, RAX, R15, static_cast<int>(kCpuPcOff));
        E.jmp(lab_ret);
        E.bind(cont);
        E.mov_rmem(true, RAX, RSP, SLOT_WB);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    const Operand &dst = in.operands[0];
    if (dst.kind == OperandKind::kPstate) {
        const uint64_t val = (in.operands[1].kind == OperandKind::kImm) ? in.operands[1].imm : 0;
        if (P.hw_mmu && (dst.pstate == 0x1eu || dst.pstate == 0x1fu ||
                         dst.pstate == 0x04u || dst.pstate == 0x1au ||
                         dst.pstate == 0x05u)) {
            if (dst.pstate == 0x05u) {
                rcFlushAndInvalidateAll();
                E.mov_rr(true, RDI, R15);
                E.mov_ri(true, RSI, val);
                E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + 16));
                E.alu_ri(5, true, RSP, 8);
                E.call_reg(R11);
                E.alu_ri(0, true, RSP, 8);
                return;
            }
            const int psoff = static_cast<int>(HWMMU_OFF_CTRL) +
                              static_cast<int>(offsetof(KvmVcpuCtrl, pstate));
            E.mov_rmem(false, RAX, R15, psoff);
            if (dst.pstate == 0x1eu) {
                const uint32_t mask = (static_cast<uint32_t>(val) & 0xfu) << 6;
                if (mask != 0) E.alu_ri(1, false, RAX, static_cast<int32_t>(mask));
            } else if (dst.pstate == 0x1fu) {
                const uint32_t mask = (static_cast<uint32_t>(val) & 0xfu) << 6;
                if (mask != 0) E.alu_ri(4, false, RAX, static_cast<int32_t>(~mask));
            } else if (dst.pstate == 0x04u) {
                const uint32_t bit = 1u << 22;
                E.mov_rr(false, RDX, RAX); /* old pstate for change check */
                if (val & 1u) E.alu_ri(1, false, RAX, static_cast<int32_t>(bit));
                else E.alu_ri(4, false, RAX, static_cast<int32_t>(~bit));
            } else {
                const uint32_t bit = 1u << 24;
                if (val & 1u) E.alu_ri(1, false, RAX, static_cast<int32_t>(bit));
                else E.alu_ri(4, false, RAX, static_cast<int32_t>(~bit));
            }
            E.mov_mreg(false, R15, psoff, RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            if (dst.pstate == 0x04u) {
                /* PAN change: switch shadow CR3 root inside KVM via INT 0x80. */
                E.alu_rr(6, false, RDX, RAX); /* xor old,new */
                E.bt_ri(false, RDX, 22);
                const int lNoSwitch = E.label();
                E.jcc(3 /* jnc */, lNoSwitch);
                E.mov_ri(false, RAX, 1); /* HWMMU_SYS_SWITCH_VIEW */
                E.int80();
                E.bind(lNoSwitch);
            }
            return;
        }
        E.mov_ri(false, RDI, dst.pstate);
        E.mov_ri(true, RSI, val);
        callHelperName("xlt_pstate_write");
        emitReloadTlbEpochs();
        return;
    }
    const uint32_t sr = static_cast<uint32_t>(dst.sysreg);
    if (P.hw_mmu) {
        if (sr == 0xda10u) {
            readRegRef(in.operands[1].reg, RAX);
            E.alu_ri(4, false, RAX, static_cast<int32_t>(0xf0000000u));
            E.mov_rr(false, R14, RAX);
            return;
        }
        if (sr == 0xda20u) {
            readRegRef(in.operands[1].reg, RAX);
            E.mov_mreg(false, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, cached_fpcr)),
                       RAX);
            if (fp_needs_fpcr)
                E.mov_mreg(false, RSP, SLOT_FPCR, RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            8);
            return;
        }
        if (sr == 0xda11u) {
            const int psoff = static_cast<int>(HWMMU_OFF_CTRL) +
                              static_cast<int>(offsetof(KvmVcpuCtrl, pstate));
            readRegRef(in.operands[1].reg, RAX);
            E.alu_ri(4, false, RAX, static_cast<int32_t>(0x3c0u));
            E.mov_rmem(false, RDX, R15, psoff);
            E.alu_ri(4, false, RDX, static_cast<int32_t>(~0x3c0u));
            E.alu_rr(1, false, RDX, RAX);
            E.mov_mreg(false, R15, psoff, RDX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            return;
        }
        if (sr == 0xda16u) { /* SSBS: pstate bit 12 */
            const int psoff = static_cast<int>(HWMMU_OFF_CTRL) +
                              static_cast<int>(offsetof(KvmVcpuCtrl, pstate));
            readRegRef(in.operands[1].reg, RAX);
            E.alu_ri(4, false, RAX, 1);
            E.shift_ri(4, false, RAX, 12);
            E.mov_rmem(false, RDX, R15, psoff);
            E.alu_ri(4, false, RDX, static_cast<int32_t>(~0x1000u));
            E.alu_rr(1, false, RDX, RAX);
            E.mov_mreg(false, R15, psoff, RDX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            return;
        }
        if (sr == 0xda15u) { /* DIT: pstate bit 24 */
            const int psoff = static_cast<int>(HWMMU_OFF_CTRL) +
                              static_cast<int>(offsetof(KvmVcpuCtrl, pstate));
            readRegRef(in.operands[1].reg, RAX);
            E.alu_ri(4, false, RAX, 1);
            E.shift_ri(4, false, RAX, 24);
            E.mov_rmem(false, RDX, R15, psoff);
            E.alu_ri(4, false, RDX, static_cast<int32_t>(~0x1000000u));
            E.alu_rr(1, false, RDX, RAX);
            E.mov_mreg(false, R15, psoff, RDX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            return;
        }
        if (sr == 0xc213u || sr == 0xda13u) { /* PAN: pstate bit 22 */
            const int psoff = static_cast<int>(HWMMU_OFF_CTRL) +
                              static_cast<int>(offsetof(KvmVcpuCtrl, pstate));
            readRegRef(in.operands[1].reg, RAX);
            E.alu_ri(4, false, RAX, static_cast<int32_t>(0x400000u));
            E.mov_rmem(false, RDX, R15, psoff);
            E.mov_rr(false, RCX, RDX); /* old pstate */
            E.alu_ri(4, false, RDX, static_cast<int32_t>(~0x400000u));
            E.alu_rr(1, false, RDX, RAX);
            E.mov_mreg(false, R15, psoff, RDX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            E.alu_rr(6, false, RCX, RDX); /* xor old,new */
            E.bt_ri(false, RCX, 22);
            const int lNoSwitchPan = E.label();
            E.jcc(3 /* jnc */, lNoSwitchPan);
            E.mov_ri(false, RAX, 1); /* HWMMU_SYS_SWITCH_VIEW */
            E.int80();
            E.bind(lNoSwitchPan);
            return;
        }
        if (sr == 0xc214u) { /* UAO: no-op, matches host */
            return;
        }
        if (sr == 0xc201u) { /* ELR_EL1 */
            readRegRef(in.operands[1].reg, RAX);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, elr_el1)),
                       RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            return;
        }
        if (sr == 0xc200u) { /* SPSR_EL1: mask like host */
            readRegRef(in.operands[1].reg, RAX);
            E.alu_ri(4, false, RAX, static_cast<int32_t>(0xf05013cfu));
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, spsr_el1)),
                       RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            return;
        }
        if (sr == 0xc208u) { /* SP_EL0: always store sp_el0; update active SP if EL1t */
            readRegRef(in.operands[1].reg, RAX);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, sp_el0)),
                       RAX);
            E.test_mem_imm32(R15,
                             static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, pstate)),
                             1u);
            const int sp_done = E.label();
            E.jcc(5, sp_done); /* SPSel==1: active SP is SP_ELx, not SP_EL0 */
            E.mov_mreg(true, R15, static_cast<int>(kCpuSpOff), RAX);
            E.bind(sp_done);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            return;
        }
        if (sr == 0xda21u) { /* FPSR */
            readRegRef(in.operands[1].reg, RAX);
            E.mov_mreg(false, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, cached_fpsr)),
                       RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            return;
        }
        if (sr == 0xdf18u) { /* CNTV_TVAL_EL0: helper converts to CVAL and marks dirty */
            readRegRef(in.operands[1].reg, RSI);
            E.lea(RDI, R15, static_cast<int64_t>(HWMMU_OFF_CTRL));
            E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + 32));
            E.alu_ri(5, true, RSP, 8);
            E.call_reg(R11);
            E.alu_ri(0, true, RSP, 8);
            return;
        }
        if (sr >= 0xf7d0u && sr <= 0xf7d7u) { /* guarded/unguarded alias writes */
            static const int ung[8] = {
                static_cast<int>(offsetof(KvmVcpuCtrl, sp_el1)),
                static_cast<int>(offsetof(KvmVcpuCtrl, tpidr_el1)),
                static_cast<int>(offsetof(KvmVcpuCtrl, vbar_el1)),
                static_cast<int>(offsetof(KvmVcpuCtrl, spsr_el1)),
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 9 * 8),
                static_cast<int>(offsetof(KvmVcpuCtrl, esr_el1)),
                static_cast<int>(offsetof(KvmVcpuCtrl, elr_el1)),
                static_cast<int>(offsetof(KvmVcpuCtrl, far_el1)),
            };
            static const int gd[8] = {
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 10 * 8),
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 11 * 8),
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 12 * 8),
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 13 * 8),
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 9 * 8),
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 14 * 8),
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 15 * 8),
                static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs) + 16 * 8),
            };
            const unsigned k = sr - 0xf7d0u;
            readRegRef(in.operands[1].reg, RAX);
            E.mov_rmem(false, RCX, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, cur_guarded)));
            E.test_rr(false, RCX, RCX);
            const int gd_lab = E.label();
            const int done = E.label();
            E.jcc(5, gd_lab);
            if (k == 3u) E.alu_ri(4, false, RAX, static_cast<int32_t>(0xf05013cfu));
            E.mov_mreg(true, R15, static_cast<int>(HWMMU_OFF_CTRL) + ung[k], RAX);
            E.jmp(done);
            E.bind(gd_lab);
            E.mov_mreg(true, R15, static_cast<int>(HWMMU_OFF_CTRL) + gd[k], RAX);
            E.bind(done);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            16);
            return;
        }
        if (sr == 0xc681u) { /* CONTEXTIDR_EL1: KVM-native store + host mirror */
            const int lSame = E.label();
            readRegRef(in.operands[1].reg, RAX);
            E.mov_rmem(true, RCX, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, contextidr_el1)));
            E.alu_rr(7, true, RCX, RAX); /* cmp old, new */
            E.jcc(4 /* JE: unchanged */, lSame);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, contextidr_el1)),
                       RAX);
            E.alu_rmem_imm32(1, false, R15,
                             static_cast<int>(HWMMU_OFF_CTRL) +
                                 static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                             128);
            /* EL0 chain epochs include the ASID: force the next ERET helper to
             * publish the poison epoch so the host recomputes epochs on exit. */
            E.mov_ri(true, R8, static_cast<int64_t>(kChainForceInvalidEpoch));
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, chain_epochs) + 16),
                       R8);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, chain_epochs) + 24),
                       R8);
            E.bind(lSame);
            return;
        }
        if (sr == 0xf798u || sr == 0xf799u) {
            readRegRef(in.operands[1].reg, RAX);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, gxf_regs) + 5 * 8),
                       RAX);
            E.alu_rmem_imm32(1, false, R15,
                             static_cast<int>(HWMMU_OFF_CTRL +
                                              offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                             65536);
            return;
        }
        if (sr == 0xf78du || sr == 0xf78eu || sr == 0xf788u) {
            const int idx = (sr == 0xf78du) ? 0 : ((sr == 0xf78eu) ? 6 : 7);
            const int32_t dbit = (sr == 0xf78du) ? 512 : ((sr == 0xf78eu) ? 1024 : 2048);
            const int done = E.label();
            readRegRef(in.operands[1].reg, RAX);
            E.mov_rmem(true, RCX, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs)) + idx * 8);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, gxf_regs)) + idx * 8,
                       RAX);
            if (sr == 0xf78du) {
                E.mov_mreg(true, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, sprr_uperm_el0)),
                           RAX);
            } else if (sr == 0xf78eu) {
                E.mov_mreg(true, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, sprr_uperm_el1)),
                           RAX);
            } else {
                E.mov_mreg(true, R15,
                           static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, sprr_config_el1)),
                           RAX);
            }
            E.alu_rmem_imm32(1, false, R15,
                             static_cast<int>(HWMMU_OFF_CTRL) +
                                 static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                             dbit);
            if (sr == 0xf788u) {
                /* Only the enable bit (bit 0) participates in the shadow root key. */
                E.mov_rr(true, RDX, RAX);
                E.alu_rr(6, true, RDX, RCX);
                E.bt_ri(true, RDX, 0);
                E.jcc(3 /* JNC: enable unchanged */, done);
                E.mov_ri(false, RAX, 1); /* HWMMU_SYS_SWITCH_VIEW */
                E.int80();
            } else {
                E.alu_rr(7, true, RCX, RAX); /* cmp old, new */
                E.jcc(4 /* JE: equal */, done);
                E.test_mem_imm32(R15,
                                 static_cast<int>(HWMMU_OFF_CTRL +
                                                   offsetof(KvmVcpuCtrl, sprr_config_el1)),
                                 1u);
                E.jcc(4 /* JE: sprr disabled */, done);
                E.mov_ri(false, RAX, 1); /* HWMMU_SYS_SWITCH_VIEW */
                E.int80();
            }
            E.bind(done);
            return;
        }
        if (sr == 0xc101u) { /* TTBR1_EL1: KVM-native store, shadow root switch, base-change chain flush */
            const int lDone = E.label();
            const int lNoBase = E.label();
            const int lSame = E.label();
            readRegRef(in.operands[1].reg, RAX);
            E.mov_rmem(true, RCX, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, ttbr1_el1)));
            E.alu_rr(7, true, RCX, RAX);
            E.jcc(4 /* JE: unchanged */, lSame);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, ttbr1_el1)),
                       RAX);
            E.alu_rmem_imm32(1, false, R15,
                             static_cast<int>(HWMMU_OFF_CTRL) +
                                 static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                             256);
            /* TTBR1 changes alter the EL0 high-half (and possibly low-half)
             * chain epochs: poison cached EL0 epochs for helpers. */
            E.mov_ri(true, R8, static_cast<int64_t>(kChainForceInvalidEpoch));
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, chain_epochs) + 16),
                       R8);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, chain_epochs) + 24),
                       R8);
            E.mov_rr(true, RDX, RCX);
            E.alu_rr(6, true, RDX, RAX); /* old ^ new */
            E.mov_ri(true, R8, 0x0000FFFFFFFFF000ULL);
            E.alu_rr(4, true, RDX, R8);
            E.test_rr(true, RDX, RDX);
            E.jcc(4 /* JE: ASID-only change */, lNoBase);
            E.mov_ri(true, R8, static_cast<int64_t>(kChainForceInvalidEpoch));
            E.mov_mreg(true, R15, static_cast<int>(HWMMU_OFF_CHAIN_STATE), R8);
            E.mov_mreg(true, R15, static_cast<int>(HWMMU_OFF_CHAIN_STATE + 56), R8);
            E.bind(lNoBase);
            E.mov_ri(false, RAX, 1); /* HWMMU_SYS_SWITCH_VIEW */
            E.int80();
            E.jmp(lDone);
            E.bind(lSame);
            E.bind(lDone);
            return;
        }
        int off = -1;
        uint32_t dbit = 0;
        if (sr == 0xde82u) { off = static_cast<int>(offsetof(KvmVcpuCtrl, tpidr_el0)); dbit = 1u; }
        else if (sr == 0xde83u) { off = static_cast<int>(offsetof(KvmVcpuCtrl, tpidrro_el0)); dbit = 2u; }
        else if (sr == 0xc684u) { off = static_cast<int>(offsetof(KvmVcpuCtrl, tpidr_el1)); dbit = 4u; }
        if (off >= 0) {
            readRegRef(in.operands[1].reg, RAX);
            E.mov_mreg(true, R15, static_cast<int>(HWMMU_OFF_CTRL) + off, RAX);
            E.alu_rmem_imm8(1 /* or */, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            static_cast<int8_t>(dbit));
            return;
        }
    }
    if (sr == 0xda21 && fp_flags_possible) emitFpFlushNow();
    E.mov_ri(false, RDI, sr);
    if (in.operands[1].kind == OperandKind::kReg) readRegRef(in.operands[1].reg, RSI);
    else E.mov_ri(true, RSI, 0);
    E.mov_ri(true, RDX, in.pc);
    callHelperName("xlt_sysreg_write");
    callHelperName("xlt_sysreg_trapped");
    E.test_rr(false, RAX, RAX);
    const int cont = E.label();
    E.jcc(4, cont);
    E.mov_rmem(true, RAX, R15, static_cast<int>(kCpuPcOff));
    E.jmp(lab_ret);
    E.bind(cont);
    if (sr == 0xda10) E.mov_rmem(false, R14, R15, static_cast<int>(kCpuNzcvOff));
    /* xlt_sysreg_write may switch SPRR permission slots, ASID, or TLB epochs; refresh
     * R12/R13 immediately so subsequent loads/stores and fast-chained blocks stay hot. */
    emitReloadTlbEpochs();
    if (!msrEndsBlock(in) && fp_needs_fpcr && (!fp_fast_en || sr == 0xda20)) {
        emitLoadFpcrToSlot(in.pc);
    }
}

void Builder::emitExclusiveLse(const Insn &in)
{
    rcFlushAll();
    if (in.opcode == Opcode::kClrex) {
        if (P.hw_mmu) {
            E.mov_ri(false, RAX, 0);
            E.mov_mreg(false, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_valid)),
                       RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            32);
        } else {
            callHelperName("xlt_excl_clrex");
        }
        return;
    }
    const Operand *mo = nullptr;
    for (int i = 0; i < in.operand_count; ++i) {
        if (in.operands[i].kind == OperandKind::kMem) { mo = &in.operands[i]; break; }
    }
    if (mo == nullptr) {
        fail("exclusive without memory operand");
        return;
    }
    unsigned size = in.access_width;
    if (size == 0) {
        if (in.operand_count > 1 && in.operands[1].kind == OperandKind::kReg)
            size = in.operands[1].reg.width == 32 ? 4 : 8;
        else if (in.operand_count > 0 && in.operands[0].kind == OperandKind::kReg)
            size = in.operands[0].reg.width == 32 ? 4 : 8;
        else size = 8;
    }
    auto computeAddr = [&]() {
        readRegRef(mo->base, RDI);
        if (mo->disp != 0) addImmReg(RDI, mo->disp);
        E.mov_mreg(true, RSP, SLOT_ADDR, RDI);
    };
    auto loadAddr = [&](int dst) { E.mov_rmem(true, dst, RSP, SLOT_ADDR); };
    auto alignCheck = [&](unsigned align, bool isWrite) {
        if (align <= 1) return;
        const int ok = E.label();
        E.mov_rr(true, RAX, RDI);
        E.alu_ri(4, false, RAX, static_cast<int32_t>(align - 1));
        E.test_rr(false, RAX, RAX);
        E.jcc(4, ok);
        E.mov_rr(true, RSI, RDI);
        E.mov_ri(true, RDI, in.pc);
        E.mov_ri(false, RDX, isWrite ? 1 : 0);
        callHelperName("xlt_record_align_fault");
        E.mov_ri(true, RAX, in.pc);
        E.jmp(lab_ret);
        E.bind(ok);
    };
    auto fence = [&](unsigned order) {
        if (order == 0) return;
        E.mov_ri(false, RDI, order);
        callHelperName("xlt_lse_fence");
    };
    auto faultExit = [&]() {
        const int ok = E.label();
        E.test_rr(false, RAX, RAX);
        E.jcc(4, ok);
        E.mov_ri(true, RAX, in.pc);
        E.jmp(lab_ret);
        E.bind(ok);
    };
    auto stxrStatus = [&]() {
        const int ok = E.label();
        E.alu_ri(7, false, RAX, 2);
        E.jcc(5, ok);
        E.mov_ri(true, RAX, in.pc);
        E.jmp(lab_ret);
        E.bind(ok);
        E.mov_rr(false, RAX, RAX);
    };
    switch (in.opcode) {
    case Opcode::kLdxr:
    case Opcode::kLdaxr: {
        if (P.hw_mmu) {
            const int cold_abort = E.label();
            computeAddr();
            if (size > 1) {
                E.mov_rr(true, RAX, RDI);
                E.alu_ri(4, false, RAX, static_cast<int32_t>(size - 1));
                E.test_rr(false, RAX, RAX);
                E.jcc(5, cold_abort);
            }
            const size_t rip0 = E.cur_pos();
            emitFastLoad(RDI, 0, size, false, R8);
            hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_addr)),
                       RDI);
            E.mov_ri(false, RAX, size);
            E.mov_mreg(false, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_size)),
                       RAX);
            E.mov_mreg(true, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_val)),
                       R8);
            E.mov_ri(false, RAX, 1);
            E.mov_mreg(false, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_valid)),
                       RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            32);
            hw_abort_stubs.push_back(HwAbortStub{cold_abort, in.pc, rcSnapshotDirty()});
            writeRegRef(in.operands[0].reg, R8);
            return;
        }
        computeAddr();
        alignCheck(size, false);
        loadAddr(RDI);
        emitMemLoad(in.pc, size, false, size);
        E.mov_mreg(true, RSP, SLOT_TMP, R8);
        loadAddr(RDI);
        E.mov_ri(false, RSI, size);
        E.mov_rmem(true, RDX, RSP, SLOT_TMP);
        E.mov_ri(false, RCX, 0);
        callHelperName("xlt_mmu_excl_reserve_val");
        E.mov_rmem(true, RAX, RSP, SLOT_TMP);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kLdxp:
    case Opcode::kLdaxp: {
        computeAddr();
        E.mov_ri(true, RDI, in.pc);
        loadAddr(RSI);
        E.mov_ri(false, RDX, size);
        E.lea(RCX, RSP, SLOT_TMP);
        E.lea(R8, RSP, SLOT_INV_A);
        callHelperName("xlt_mmu_ldxp");
        faultExit();
        E.mov_rmem(true, RAX, RSP, SLOT_TMP);
        writeRegRef(in.operands[0].reg, RAX);
        E.mov_rmem(true, RAX, RSP, SLOT_INV_A);
        writeRegRef(in.operands[1].reg, RAX);
        return;
    }
    case Opcode::kStxr:
    case Opcode::kStlxr: {
        if (P.hw_mmu) {
            const int cold_abort = E.label();
            const int done = E.label();
            computeAddr();
            readRegRef(in.operands[1].reg, R8);
            const std::vector<DirtyReg> snap = rcSnapshotDirty();
            if (size > 1) {
                E.mov_rr(true, RAX, RDI);
                E.alu_ri(4, false, RAX, static_cast<int32_t>(size - 1));
                E.test_rr(false, RAX, RAX);
                E.jcc(5, cold_abort);
            }
            E.mov_ri(false, RCX, 1);
            E.test_mem_imm32(R15,
                             static_cast<int>(HWMMU_OFF_CTRL) +
                                 static_cast<int>(offsetof(KvmVcpuCtrl, excl_valid)),
                             1u);
            E.jcc(4 /* jz: no reservation */, done);
            E.mov_rmem(true, RAX, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_addr)));
            E.alu_rr(7 /* cmp */, true, RAX, RDI);
            E.jcc(5 /* jne: different address */, done);
            E.mov_rmem(false, RAX, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_size)));
            E.alu_ri(7, false, RAX, static_cast<int32_t>(size));
            E.jcc(5, done);
            E.mov_rmem(true, RAX, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_val)));
            const size_t rip0 = E.cur_pos();
            E.lock_cmpxchg(size, RDI, R8);
            hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
            E.jcc(5, done);
            if (in.opcode == Opcode::kStlxr) E.mfence();
            E.mov_ri(false, RCX, 0);
            E.bind(done);
            E.mov_ri(false, RAX, 0);
            E.mov_mreg(false, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_valid)),
                       RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            32);
            hw_abort_stubs.push_back(HwAbortStub{cold_abort, in.pc, snap});
            writeRegRef(in.operands[0].reg, RCX);
            return;
        }
        computeAddr();
        E.mov_ri(true, RDI, in.pc);
        loadAddr(RSI);
        E.mov_ri(false, RDX, size);
        readRegRef(in.operands[1].reg, RCX);
        callHelperName("xlt_mmu_stxr");
        stxrStatus();
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kStxp:
    case Opcode::kStlxp: {
        computeAddr();
        E.mov_ri(true, RDI, in.pc);
        loadAddr(RSI);
        E.mov_ri(false, RDX, size);
        readRegRef(in.operands[1].reg, RCX);
        readRegRef(in.operands[2].reg, R8);
        callHelperName("xlt_mmu_stxp");
        stxrStatus();
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kLdar:
    case Opcode::kLdapr: {
        computeAddr();
        loadAddr(RDI);
        emitMemLoad(in.pc, size, false, size);
        writeRegRef(in.operands[0].reg, R8);
        return;
    }
    case Opcode::kStlr: {
        computeAddr();
        readRegRef(in.operands[0].reg, R8);
        loadAddr(RDI);
        emitMemStore(in.pc, size, size, true);
        E.mfence();
        return;
    }
    case Opcode::kClrex: {
        if (P.hw_mmu) {
            E.mov_ri(false, RAX, 0);
            E.mov_mreg(false, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, excl_valid)),
                       RAX);
            E.alu_rmem_imm8(1, false, R15,
                            static_cast<int>(HWMMU_OFF_CTRL) +
                                static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                            32);
            return;
        }
        callHelperName("xlt_excl_clrex");
        return;
    }
    case Opcode::kLseAt: {
        if (P.hw_mmu) {
            const int cold_abort = E.label();
            computeAddr();
            readRegRef(in.operands[0].reg, R8);
            const std::vector<DirtyReg> snap = rcSnapshotDirty();
            if (size > 1) {
                E.mov_rr(true, RAX, RDI);
                E.alu_ri(4, false, RAX, static_cast<int32_t>(size - 1));
                E.test_rr(false, RAX, RAX);
                E.jcc(5, cold_abort);
            }
            if (in.lse_op == 0u || in.lse_op == 8u) {
                const size_t rip0 = E.cur_pos();
                if (in.lse_op == 0u)
                    E.lock_xadd(size, RDI, R8);
                else
                    E.xchg_mem(size, RDI, R8);
                hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                hw_abort_stubs.push_back(HwAbortStub{cold_abort, in.pc, snap});
                if (in.operands[2].kind == OperandKind::kReg && in.operands[2].reg.valid() &&
                    !in.operands[2].reg.is_zero()) {
                    extendLoadedReg(R8, size, false);
                    writeRegRef(in.operands[2].reg, R8);
                }
            } else {
                /* LDCLR(1)/LDEOR(2)/LDSET(3)/LDSMAX(4)/LDSMIN(5)/LDUMAX(6)/LDUMIN(7)
                 * Native Ring-3 lock cmpxchg loop with ExTable on both load & CAS! */
                const size_t rip0 = E.cur_pos();
                emitFastLoad(RDI, 0, size, false, RAX);
                hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
                const int lRetry = E.label();
                E.bind(lRetry);
                E.mov_rr(true, R9, RAX);
                if (in.lse_op == 1u) { /* LDCLR: old & ~src */
                    E.mov_rr(true, R10, R8);
                    E.not_r(true, R10);
                    E.alu_rr(4 /* and */, true, R9, R10);
                } else if (in.lse_op == 2u) { /* LDEOR */
                    E.alu_rr(6 /* xor */, true, R9, R8);
                } else if (in.lse_op == 3u) { /* LDSET */
                    E.alu_rr(1 /* or */, true, R9, R8);
                } else {
                    const bool is_signed = (in.lse_op == 4u || in.lse_op == 5u);
                    const bool is_max = (in.lse_op == 4u || in.lse_op == 6u);
                    E.mov_rr(true, R10, R8);
                    extendLoadedReg(R9, size, is_signed);
                    extendLoadedReg(R10, size, is_signed);
                    E.alu_rr(7 /* cmp r9, r10 */, true, R9, R10);
                    const uint8_t cc = is_signed ? (is_max ? 12u : 15u) : (is_max ? 2u : 7u);
                    E.cmovcc(true, cc, R9, R10);
                }
                const size_t rip1 = E.cur_pos();
                E.lock_cmpxchg(size, RDI, R9);
                hw_ex_recs.push_back(HwExRec{rip1, cold_abort});
                E.jcc(5 /* jne */, lRetry);
                hw_abort_stubs.push_back(HwAbortStub{cold_abort, in.pc, snap});
                if (in.operands[2].kind == OperandKind::kReg && in.operands[2].reg.valid() &&
                    !in.operands[2].reg.is_zero()) {
                    extendLoadedReg(RAX, size, false);
                    writeRegRef(in.operands[2].reg, RAX);
                }
            }
            return;
        }
        const unsigned order = in.lse_order;
        computeAddr();
        alignCheck(size, false);
        fence(order);
        readRegRef(in.operands[0].reg, R8);
        loadAddr(RDI);
        E.mov_ri(false, RSI, size);
        E.mov_ri(false, RDX, in.lse_op);
        E.mov_ri(false, RCX, order);
        E.mov_ri(true, R9, in.pc);
        E.lea(RAX, RSP, SLOT_TMP);
        E.mov_mreg(true, RSP, 0, RAX);
        callHelperName("xlt_lse_atomic_rmw");
        faultExit();
        if (in.operands[2].kind == OperandKind::kReg && in.operands[2].reg.valid() &&
            !in.operands[2].reg.is_zero()) {
            E.mov_rmem(true, RAX, RSP, SLOT_TMP);
            writeRegRef(in.operands[2].reg, RAX);
        }
        fence(order);
        return;
    }
    case Opcode::kLseCas: {
        if (P.hw_mmu) {
            const int cold_abort = E.label();
            computeAddr();
            readRegRef(in.operands[0].reg, RAX);
            readRegRef(in.operands[1].reg, R8);
            const std::vector<DirtyReg> snap = rcSnapshotDirty();
            if (size > 1) {
                E.mov_rr(true, RCX, RDI);
                E.alu_ri(4, false, RCX, static_cast<int32_t>(size - 1));
                E.test_rr(false, RCX, RCX);
                E.jcc(5, cold_abort);
            }
            const size_t rip0 = E.cur_pos();
            E.lock_cmpxchg(size, RDI, R8);
            hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
            hw_abort_stubs.push_back(HwAbortStub{cold_abort, in.pc, snap});
            extendLoadedReg(RAX, size, false);
            writeRegRef(in.operands[0].reg, RAX);
            return;
        }
        const unsigned order = in.lse_order;
        computeAddr();
        alignCheck(size, false);
        fence(order);
        readRegRef(in.operands[0].reg, RCX);
        readRegRef(in.operands[1].reg, R8);
        loadAddr(RDI);
        E.mov_ri(false, RSI, size);
        E.mov_ri(false, RDX, order);
        E.mov_ri(true, R9, in.pc);
        E.lea(RAX, RSP, SLOT_TMP);
        E.mov_mreg(true, RSP, 0, RAX);
        callHelperName("xlt_lse_atomic_cas");
        faultExit();
        E.mov_rmem(true, RAX, RSP, SLOT_TMP);
        writeRegRef(in.operands[0].reg, RAX);
        fence(order);
        return;
    }
    case Opcode::kLseCasP: {
        const unsigned order = in.lse_order;
        if (P.hw_mmu) {
            const int cold_abort = E.label();
            computeAddr();
            rcFlushAndInvalidateAll();
            /* Keep regcache disabled while loading the 4 CASP operands into fixed
             * x86 registers (RAX/RDX/RBX/RCX): otherwise readRegRef() can allocate
             * slot 3 (RBX) on the 4th operand and overwrite the low new value held
             * in RBX for LOCK CMPXCHG16B (or let shift_ri clobber a live rc_slot). */
            const bool saved_rc = regcache_active;
            regcache_active = false;
            if (size * 2 > 1) {
                E.mov_rr(true, RAX, RDI);
                E.alu_ri(4, false, RAX, static_cast<int32_t>(size * 2 - 1));
                E.test_rr(false, RAX, RAX);
                E.jcc(5, cold_abort);
            }
            if (order != 0) E.mfence();
            auto loadGuest = [&](const RegRef &rr, int dst) {
                /* Respect the operand width: W operands must be read as zero-extended
                 * 32-bit values.  A raw 64-bit load leaked the upper half of the low
                 * register into the packed high word of a CASP W pair. */
                readRegRef(rr, dst);
            };
            /* compare pair: low -> RAX, high -> RDX */
            loadGuest(in.operands[0].reg, RAX);
            loadGuest(in.operands[1].reg, RDX);
            if (size == 4) {
                /* m64 cmpxchg compares RAX, new in RCX; pack both 32-bit pairs. */
                loadGuest(in.operands[2].reg, RCX);
                loadGuest(in.operands[3].reg, R9);
                E.shift_ri(4, true, RDX, 32);
                E.alu_rr(1, true, RAX, RDX);
                E.shift_ri(4, true, R9, 32);
                E.alu_rr(1, true, RCX, R9);
            } else {
                /* cmpxchg16b: new pair is RCX (high) : RBX (low). */
                loadGuest(in.operands[2].reg, RBX);
                loadGuest(in.operands[3].reg, RCX);
            }
            loadAddr(RDI);
            const size_t rip0 = E.cur_pos();
            if (size == 8) {
                E.lock_cmpxchg16b(RDI);
            } else {
                E.lock_cmpxchg(8, RDI, RCX);
            }
            hw_ex_recs.push_back(HwExRec{rip0, cold_abort});
            if (size == 4) {
                E.mov_rr(true, R8, RAX);
                E.mov_rr(false, RAX, RAX);
                E.shift_ri(5, true, R8, 32);
            } else {
                E.mov_rr(true, R8, RDX);
            }
            regcache_active = saved_rc;
            writeRegRef(in.operands[0].reg, RAX);
            writeRegRef(in.operands[1].reg, R8);
            if (order != 0) E.mfence();
            hw_abort_stubs.push_back(HwAbortStub{cold_abort, in.pc, {}});
            return;
        }
        computeAddr();
        alignCheck(size * 2, false);
        fence(order);
        readRegRef(in.operands[0].reg, RCX);
        readRegRef(in.operands[1].reg, R8);
        readRegRef(in.operands[2].reg, R9);
        readRegRef(in.operands[3].reg, RAX);
        E.mov_mreg(true, RSP, 0, RAX);
        E.mov_ri(true, RAX, in.pc);
        E.mov_mreg(true, RSP, 8, RAX);
        E.lea(RAX, RSP, SLOT_TMP);
        E.mov_mreg(true, RSP, 16, RAX);
        E.lea(RAX, RSP, SLOT_INV_A);
        E.mov_mreg(true, RSP, 24, RAX);
        loadAddr(RDI);
        E.mov_ri(false, RSI, size);
        E.mov_ri(false, RDX, order);
        callHelperName("xlt_lse_atomic_casp");
        faultExit();
        E.mov_rmem(true, RAX, RSP, SLOT_TMP);
        writeRegRef(in.operands[0].reg, RAX);
        E.mov_rmem(true, RAX, RSP, SLOT_INV_A);
        writeRegRef(in.operands[1].reg, RAX);
        fence(order);
        return;
    }
    default:
        fail("emitExclusiveLse unsupported opcode");
        return;
    }
}

void Builder::emitInst(const Insn &in)
{
    Cond cc = in.cond;
    for (int i = 0; i < in.operand_count; ++i) {
        if (in.operands[i].kind == OperandKind::kCond) { cc = in.operands[i].cond; break; }
    }
    switch (in.opcode) {
    case Opcode::kNop:
    case Opcode::kYield:
        return;
    case Opcode::kSev:
    case Opcode::kSevl:
        if (P.hw_mmu) {
            E.mov_ri(false, RAX, 1);
            E.mov_mreg(false, R15,
                       static_cast<int>(HWMMU_OFF_CTRL) +
                           static_cast<int>(offsetof(KvmVcpuCtrl, event_flag)),
                       RAX);
            E.alu_rmem_imm32(1, false, R15,
                             static_cast<int>(HWMMU_OFF_CTRL) +
                                 static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                             8192);
        }
        return;
    case Opcode::kDsb:
    case Opcode::kDmb: {
        const unsigned crm = (in.raw >> 8) & 3;
        if (crm != 1 && crm != 2) E.mfence();
        if (P.hw_mmu && in.opcode == Opcode::kDsb)
            emitHwmmuFlushPendingIc(in.pc + 4);
        return;
    }
    case Opcode::kWfe:
    case Opcode::kWfi:
        if (P.hw_mmu) {
            rcFlushAndInvalidateAll();
            if (in.opcode == Opcode::kWfe) {
                const int lHaveEvent = E.label();
                E.mov_rmem(false, RAX, R15,
                           static_cast<int>(HWMMU_OFF_CTRL) +
                               static_cast<int>(offsetof(KvmVcpuCtrl, event_flag)));
                E.test_rr(false, RAX, RAX);
                E.jcc(5, lHaveEvent);
                E.mov_ri(true, RAX, in.pc);
                E.jmp(lab_hwmmu_abort_tramp);
                E.bind(lHaveEvent);
                E.mov_ri(false, RAX, 0);
                E.mov_mreg(false, R15,
                           static_cast<int>(HWMMU_OFF_CTRL) +
                               static_cast<int>(offsetof(KvmVcpuCtrl, event_flag)),
                           RAX);
                E.alu_rmem_imm32(1, false, R15,
                                 static_cast<int>(HWMMU_OFF_CTRL) +
                                     static_cast<int>(offsetof(KvmVcpuCtrl, dirty_sysreg_mask)),
                                 8192);
                E.mov_ri(true, RAX, in.pc + 4);
                E.jmp(has_chain ? lab_chain : lab_ret);
            } else {
                E.mov_ri(true, RAX, in.pc);
                E.jmp(lab_hwmmu_abort_tramp);
            }
            emitted_term_jump = true;
            return;
        }
        rcFlushAndInvalidateAll();
        if (P.mmu_on) callHelperName("xlt_request_p2_step");
        return;
    case Opcode::kSvc:
    case Opcode::kEret:
    case Opcode::kGxfEnter:
    case Opcode::kGxfExit:
        if (P.hw_mmu) {
            emitHwmmuSvcEret(in);
            return;
        }
        rcFlushAndInvalidateAll();
        callHelperName("xlt_request_p2_step");
        return;
    case Opcode::kBrk:
    case Opcode::kAt:
        if (P.hw_mmu && in.opcode == Opcode::kAt) {
            rcFlushAndInvalidateAll();
            if (in.operand_count > 1 && in.operands[1].kind == OperandKind::kReg &&
                in.operands[1].reg.valid())
                readRegRef(in.operands[1].reg, RSI);
            else {
                const unsigned rt = in.raw & 0x1fu;
                if (rt == 31u)
                    E.mov_ri(true, RSI, 0);
                else
                    readRegRef(RegRef{static_cast<Gpr>(rt), 64}, RSI);
            }
            E.mov_ri(true, RDX, static_cast<uint32_t>(in.at_op));
            E.mov_ri(false, RAX, HWMMU_SYS_AT);
            E.int80();
            return;
        }
        rcFlushAndInvalidateAll();
        callHelperName("xlt_request_p2_step");
        return;
    case Opcode::kTlbi:
        if (P.hw_mmu) {
            rcFlushAndInvalidateAll();
            E.lea(RDI, R15, static_cast<int64_t>(HWMMU_OFF_CTRL));
            E.mov_ri(true, RSI, static_cast<uint32_t>(in.raw));
            const unsigned rt = in.raw & 0x1fu;
            if (rt == 31u)
                E.mov_ri(true, RDX, 0);
            else
                readRegRef(RegRef{static_cast<Gpr>(rt), 64}, RDX);
            E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + 96));
            E.alu_ri(5, true, RSP, 8);
            E.call_reg(R11);
            E.alu_ri(0, true, RSP, 8);
            {
                const int lNoSync = E.label();
                const int off = static_cast<int>(HWMMU_OFF_CTRL +
                                                 offsetof(KvmVcpuCtrl, sync_tlbi_pending));
                E.mov_rmem(false, R10, R15, off);
                E.test_rr(false, R10, R10);
                E.jcc(4, lNoSync);
                E.mov_ri(false, R10, 0);
                E.mov_mreg(false, R15, off, R10);
                E.mov_mreg(false, R15, static_cast<int>(kCpuNzcvOff), R14);
                E.mov_ri(true, RSI, in.pc + 4);
                E.mov_ri(false, RDI, HWMMU_EXIT_NORMAL);
                E.mov_ri(false, RAX, HWMMU_SYS_EXIT_HOST);
                E.int80();
                E.bind(lNoSync);
            }
            return;
        }
        rcFlushAll();
        E.mov_ri(false, RDI, static_cast<uint32_t>(in.raw));
        callHelperName("xlt_tlbi_op");
        emitReloadTlbEpochs();
        return;
    case Opcode::kIc:
        rcFlushAll();
        if (P.hw_mmu) {
            rcFlushAndInvalidateAll();
            E.lea(RDI, R15, static_cast<int64_t>(HWMMU_OFF_CTRL));
            if ((in.raw & 0xffffffe0u) == 0xd50b7520u) {
                const unsigned rt = in.raw & 0x1fu;
                if (rt == 31u)
                    E.mov_ri(true, RSI, 0);
                else
                    readRegRef(RegRef{static_cast<Gpr>(rt), 64}, RSI);
                E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + 48));
            } else {
                E.mov_ri(true, RSI, 0);
                E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + 56));
            }
            E.alu_ri(5, true, RSP, 8);
            E.call_reg(R11);
            E.alu_ri(0, true, RSP, 8);
            {
                const int lNoSync = E.label();
                const int off = static_cast<int>(HWMMU_OFF_CTRL +
                                                 offsetof(KvmVcpuCtrl, sync_tlbi_pending));
                E.mov_rmem(false, R10, R15, off);
                E.test_rr(false, R10, R10);
                E.jcc(4, lNoSync);
                E.mov_ri(false, R10, 0);
                E.mov_mreg(false, R15, off, R10);
                E.mov_mreg(false, R15, static_cast<int>(kCpuNzcvOff), R14);
                E.mov_ri(true, RSI, in.pc + 4);
                E.mov_ri(false, RDI, HWMMU_EXIT_NORMAL);
                E.mov_ri(false, RAX, HWMMU_SYS_EXIT_HOST);
                E.int80();
                E.bind(lNoSync);
            }
            return;
        }
        if ((in.raw & 0xffffffe0u) == 0xd50b7520u) {
            const unsigned rt = in.raw & 0x1fu;
            if (rt == 31u)
                E.mov_ri(true, RDI, 0);
            else
                readRegRef(RegRef{static_cast<Gpr>(rt), 64}, RDI);
            callHelperName("xlt_ic_ivau");
        } else {
            callHelperName("xlt_ic_invalidate");
        }
        return;
    case Opcode::kDc: {
        if ((in.raw & 0xffffffe0u) != 0xd50b7420u) return;
        RegRef rr{};
        bool found = false;
        for (int i = 0; i < in.operand_count; ++i) {
            if (in.operands[i].kind == OperandKind::kReg && in.operands[i].reg.valid()) {
                rr = in.operands[i].reg;
                found = true;
                break;
            }
        }
        if (!found) {
            const unsigned rt = in.raw & 0x1fu;
            if (rt != 31u) {
                rr = RegRef{static_cast<Gpr>(rt), 64};
                found = true;
            }
        }
        if (!found) return;
        readRegRef(rr, RAX);
        andImmReg(true, RAX, ~63ULL);
        E.mov_mreg(true, RSP, SLOT_ADDR, RAX);
        for (unsigned off = 0; off < 64; off += 8) {
            E.mov_rmem(true, RDI, RSP, SLOT_ADDR);
            if (off != 0) E.alu_ri(0, true, RDI, static_cast<int32_t>(off));
            E.mov_ri(true, R8, 0);
            emitMemStore(in.pc, 8, 8, true);
        }
        return;
    }
    case Opcode::kPacga:
        if (P.hw_mmu) {
            readRegRef(in.operands[1].reg, RDI);
            readRegRef(in.operands[2].reg, RSI);
            E.mov_rmem(true, R11, R15, static_cast<int64_t>(HWMMU_OFF_HCALL_TABLE + 40));
            E.alu_ri(5, true, RSP, 8);
            E.call_reg(R11);
            E.alu_ri(0, true, RSP, 8);
            writeRegRef(in.operands[0].reg, RAX);
            return;
        }
        readRegRef(in.operands[1].reg, RDI);
        readRegRef(in.operands[2].reg, RSI);
        callHelperName("xlt_pacga");
        writeRegRef(in.operands[0].reg, RAX);
        return;
    case Opcode::kRbit: {
        const bool q = in.operands[0].reg.width != 32;
        readRegRef(in.operands[1].reg, RAX);
        static const uint64_t kMasks64[3] = {0x5555555555555555ULL, 0x3333333333333333ULL,
                                             0x0f0f0f0f0f0f0f0fULL};
        static const uint64_t kMasks32[3] = {0x55555555ULL, 0x33333333ULL, 0x0f0f0f0fULL};
        static const uint8_t kShifts[3] = {1, 2, 4};
        for (int i = 0; i < 3; ++i) {
            const uint64_t mask = q ? kMasks64[i] : kMasks32[i];
            E.mov_rr(q, RCX, RAX);
            E.shift_ri(5, q, RAX, kShifts[i]);
            andImmReg(q, RAX, mask);
            andImmReg(q, RCX, mask);
            E.shift_ri(4, q, RCX, kShifts[i]);
            E.alu_rr(1, q, RAX, RCX);
        }
        E.bswap(q, RAX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kMov: {
        const bool w = in.operands[0].reg.width == 32;
        uint64_t cv = 0;
        if (regcache_active && evalOpConst(in.operands[1], w, &cv)) {
            rcSetConst(in.operands[0].reg, cv);
            return;
        }
        if (regcache_active && in.operands[1].kind == OperandKind::kReg &&
            in.operands[1].extend == ExtendType::kNone &&
            in.operands[1].shift == ShiftType::kNone) {
            const int hsrc = rcReadHost(in.operands[1].reg, RAX, w);
            writeRegRef(in.operands[0].reg, hsrc);
            rcUnpinAll();
            return;
        }
        emitOpValue(in.operands[1], w, RAX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kMovz:
    case Opcode::kMovn: {
        const bool w = in.operands[0].reg.width == 32;
        uint64_t imm = 0;
        if (in.operands[1].kind == OperandKind::kImm) imm = in.operands[1].imm << in.operands[1].shift_amount;
        const uint64_t mask = w ? 0xffffffffULL : ~0ULL;
        const uint64_t v = (in.opcode == Opcode::kMovz) ? (imm & mask) : ((~imm) & mask);
        rcSetConst(in.operands[0].reg, v);
        return;
    }
    case Opcode::kMovk: {
        const bool w = in.operands[0].reg.width == 32;
        const unsigned sh = in.operands[1].shift_amount;
        const uint64_t imm = (in.operands[1].kind == OperandKind::kImm ? in.operands[1].imm : 0) << sh;
        const uint64_t mask = w ? 0xffffffffULL : ~0ULL;
        const uint64_t keep = ~(0xffffULL << sh) & mask;
        const uint64_t im = imm & mask;
        uint64_t cur_c = 0;
        if (regcache_active && rcTryGetConst(in.operands[0].reg, &cur_c)) {
            rcSetConst(in.operands[0].reg, (cur_c & keep) | im);
            return;
        }
        readRegRef(in.operands[0].reg, RAX);
        truncReg(RAX, w);
        andImmReg(true, RAX, keep);
        if (im != 0) {
            E.mov_ri(true, RCX, im);
            E.alu_rr(1, true, RAX, RCX);
        }
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kAdd:
    case Opcode::kSub: {
        const bool w = in.operands[0].reg.valid() && in.operands[0].reg.width == 32;
        const bool is64 = !w;
        const bool sub = (in.opcode == Opcode::kSub);
        const bool need_flags = in.sets_flags && !suppress_flags;
        uint64_t c1 = 0, c2 = 0;
        const bool k1 = regcache_active && rcTryGetConst(in.operands[1].reg, &c1);
        const bool k2 = regcache_active && evalOpConst(in.operands[2], w, &c2);
        if (k1 && k2 && !need_flags) {
            const uint64_t res = sub ? (c1 - c2) : (c1 + c2);
            rcSetConst(in.operands[0].reg, w ? (res & 0xffffffffULL) : res);
            return;
        }
        const int gd = guestIdx(in.operands[0].reg);
        const int g1 = guestIdx(in.operands[1].reg);
        if (regcache_active && !need_flags && gd >= 0 && g1 >= 0 && !k1) {
            const bool plain_reg2 =
                in.operands[2].kind == OperandKind::kReg &&
                in.operands[2].extend == ExtendType::kNone &&
                in.operands[2].shift == ShiftType::kNone;
            if (gd == g1 && k2 && fitsImm32(is64, c2)) {
                const int h = rcReadHost(in.operands[1].reg, RAX, w);
                if (h != RAX) {
                    const int si = rcFindSlot(gd);
                    if (si >= 0) {
                        if (c2 != 0) E.alu_ri(sub ? 5 : 0, is64, h, static_cast<int32_t>(c2));
                        else if (w) E.mov_rr(false, h, h);
                        rc_slots[si].dirty = true;
                        rc_slots[si].zero_ext32 = w;
                        if (gd == 31) sp_written = true;
                        rcUnpinAll();
                        return;
                    }
                }
                rcUnpinAll();
            } else if (gd != g1 && is64 && k2 && fitsImm32(true, sub ? (0ULL - c2) : c2)) {
                const int64_t delta = sub ? -static_cast<int64_t>(c2) : static_cast<int64_t>(c2);
                if (delta >= INT32_MIN && delta <= INT32_MAX) {
                    const int h1 = rcReadHost(in.operands[1].reg, RAX, false);
                    if (h1 != RAX) {
                        const int hd = rcPrepareWriteHost(in.operands[0].reg, false);
                        if (hd >= 0) {
                            E.lea(hd, h1, delta);
                            rcUnpinAll();
                            return;
                        }
                    }
                }
                rcUnpinAll();
            } else if (gd == g1 && plain_reg2 && !k2) {
                const int h1 = rcReadHost(in.operands[1].reg, RAX, w);
                const int h2 = rcReadHost(in.operands[2].reg, RCX, w);
                const int si = rcFindSlot(gd);
                if (h1 != RAX && si >= 0) {
                    E.alu_rr(sub ? 5 : 0, is64, h1, h2);
                    rc_slots[si].dirty = true;
                    rc_slots[si].zero_ext32 = w;
                    if (gd == 31) sp_written = true;
                    rcUnpinAll();
                    return;
                }
                rcUnpinAll();
            }
        }
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        if (k2 && fitsImm32(is64, c2)) {
            E.alu_ri(sub ? 5 : 0, is64, RAX, static_cast<int32_t>(c2));
        } else {
            emitOpValue(in.operands[2], w, RCX);
            truncReg(RCX, w);
            E.alu_rr(sub ? 5 : 0, is64, RAX, RCX);
        }
        writeRegRef(in.operands[0].reg, RAX);
        if (in.sets_flags) saveFlags(sub);
        return;
    }
    case Opcode::kCmp:
    case Opcode::kCmn: {
        const bool w = in.operands[0].reg.valid() && in.operands[0].reg.width == 32;
        const bool is64 = !w;
        const bool sub = (in.opcode == Opcode::kCmp);
        uint64_t c2 = 0;
        const bool k2 = regcache_active && evalOpConst(in.operands[1], w, &c2);
        if (sub && regcache_active && k2 && fitsImm32(is64, c2)) {
            const int h0 = rcReadHost(in.operands[0].reg, RAX, w);
            E.alu_ri(7, is64, h0, static_cast<int32_t>(c2));
            rcUnpinAll();
            saveFlags(true);
            return;
        }
        if (sub && regcache_active && in.operands[1].kind == OperandKind::kReg &&
            in.operands[1].extend == ExtendType::kNone &&
            in.operands[1].shift == ShiftType::kNone && !k2) {
            const int h0 = rcReadHost(in.operands[0].reg, RAX, w);
            const int h1 = rcReadHost(in.operands[1].reg, RCX, w);
            E.alu_rr(7, is64, h0, h1);
            rcUnpinAll();
            saveFlags(true);
            return;
        }
        readRegRef(in.operands[0].reg, RAX);
        truncReg(RAX, w);
        if (k2 && fitsImm32(is64, c2)) {
            E.alu_ri(sub ? 5 : 0, is64, RAX, static_cast<int32_t>(c2));
        } else {
            emitOpValue(in.operands[1], w, RCX);
            truncReg(RCX, w);
            E.alu_rr(sub ? 5 : 0, is64, RAX, RCX);
        }
        saveFlags(sub);
        return;
    }
    case Opcode::kNeg: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        emitOpValue(in.operands[1], w, RAX);
        truncReg(RAX, w);
        E.neg_r(is64, RAX);
        writeRegRef(in.operands[0].reg, RAX);
        if (in.sets_flags) saveFlags(true);
        return;
    }
    case Opcode::kAdc:
    case Opcode::kSbc: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        readRegRef(in.operands[2].reg, RCX);
        truncReg(RCX, w);
        E.bt_ri(false, R14, 29);
        if (in.opcode == Opcode::kSbc) E.cmc();
        E.alu_rr(in.opcode == Opcode::kSbc ? 3 : 2, is64, RAX, RCX);
        writeRegRef(in.operands[0].reg, RAX);
        if (in.sets_flags) saveFlags(in.opcode == Opcode::kSbc);
        return;
    }
    case Opcode::kMul:
    case Opcode::kMadd:
    case Opcode::kMsub: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        readRegRef(in.operands[2].reg, RCX);
        truncReg(RCX, w);
        if (!w && in.mul_signed && in.operands[1].reg.width == 32 && in.operands[2].reg.width == 32) {
            E.movsxd64_r32(RAX, RAX);
            E.movsxd64_r32(RCX, RCX);
        }
        E.imul_rr(is64, RAX, RCX);
        if (in.opcode == Opcode::kMadd) {
            readRegRef(in.operands[3].reg, RDX);
            truncReg(RDX, w);
            E.alu_rr(0, is64, RAX, RDX);
        } else if (in.opcode == Opcode::kMsub) {
            readRegRef(in.operands[3].reg, RDX);
            truncReg(RDX, w);
            E.mov_rr(true, RCX, RAX);
            E.mov_rr(is64, RAX, RDX);
            E.alu_rr(5, is64, RAX, RCX);
        }
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kSmulh:
    case Opcode::kUmulh: {
        readRegRef(in.operands[1].reg, RAX);
        readRegRef(in.operands[2].reg, RCX);
        if (in.opcode == Opcode::kSmulh) E.imul1(true, RCX);
        else E.mul1(true, RCX);
        E.mov_rr(true, RAX, RDX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kUdiv: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        readRegRef(in.operands[2].reg, RCX);
        truncReg(RCX, w);
        const int lZero = E.label();
        const int lDone = E.label();
        E.test_rr(is64, RCX, RCX);
        E.jcc(4, lZero);
        E.alu_rr(6, false, RDX, RDX);
        E.div1(is64, RCX);
        E.jmp(lDone);
        E.bind(lZero);
        E.mov_ri(false, RAX, 0);
        E.bind(lDone);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kSdiv: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        readRegRef(in.operands[2].reg, RCX);
        truncReg(RCX, w);
        const int lZero = E.label();
        const int lDiv = E.label();
        const int lDone = E.label();
        E.test_rr(is64, RCX, RCX);
        E.jcc(4, lZero);
        E.alu_ri(7, is64, RCX, -1);
        E.jcc(5, lDiv);
        E.neg_r(is64, RAX);
        E.jmp(lDone);
        E.bind(lDiv);
        if (is64) E.cqo();
        else E.cdq();
        E.idiv1(is64, RCX);
        E.jmp(lDone);
        E.bind(lZero);
        E.mov_ri(false, RAX, 0);
        E.bind(lDone);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kAnd:
    case Opcode::kOrr:
    case Opcode::kEor:
    case Opcode::kOrn:
    case Opcode::kBic:
    case Opcode::kEon: {
        const bool w = in.operands[0].reg.valid() ? (in.operands[0].reg.width == 32)
                                                   : (in.operands[1].reg.valid() && in.operands[1].reg.width == 32);
        const bool is64 = !w;
        const bool invert = (in.opcode == Opcode::kOrn || in.opcode == Opcode::kBic || in.opcode == Opcode::kEon);
        uint8_t op = 4;
        if (in.opcode == Opcode::kOrr || in.opcode == Opcode::kOrn) op = 1;
        else if (in.opcode == Opcode::kEor || in.opcode == Opcode::kEon) op = 6;
        const bool need_flags = in.sets_flags && !suppress_flags;
        uint64_t c1 = 0, c2 = 0;
        const bool k1 = regcache_active && rcTryGetConst(in.operands[1].reg, &c1);
        const bool k2 = regcache_active && evalOpConst(in.operands[2], w, &c2);
        const uint64_t wmask = w ? 0xffffffffULL : ~0ULL;
        if (k1 && k2 && !need_flags) {
            const uint64_t rhs = invert ? ((~c2) & wmask) : (c2 & wmask);
            const uint64_t res = (op == 4) ? (c1 & rhs) : (op == 1 ? (c1 | rhs) : (c1 ^ rhs));
            rcSetConst(in.operands[0].reg, res & wmask);
            return;
        }
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        const uint64_t eff_c2 = invert ? ((~c2) & wmask) : (c2 & wmask);
        if (k2 && fitsImm32(is64, eff_c2)) {
            E.alu_ri(op, is64, RAX, static_cast<int32_t>(eff_c2));
        } else {
            emitOpValue(in.operands[2], w, RCX);
            truncReg(RCX, w);
            if (invert) E.not_r(is64, RCX);
            E.alu_rr(op, is64, RAX, RCX);
        }
        writeRegRef(in.operands[0].reg, RAX);
        if (in.sets_flags) saveFlags(false);
        return;
    }
    case Opcode::kMvn: {
        if (in.operands[0].kind == OperandKind::kVec &&
            in.operands[1].kind == OperandKind::kVec) {
            const bool is128 = ((in.raw >> 30) & 1u) != 0;
            const int soff = static_cast<int>(kCpuVecOff) + 16 * in.operands[1].vec;
            const int doff = static_cast<int>(kCpuVecOff) + 16 * in.operands[0].vec;
            E.mov_rmem(true, RAX, R15, soff);
            E.not_r(true, RAX);
            E.mov_mreg(true, R15, doff, RAX);
            if (is128) {
                E.mov_rmem(true, RAX, R15, soff + 8);
                E.not_r(true, RAX);
                E.mov_mreg(true, R15, doff + 8, RAX);
            } else {
                E.mov_ri(true, RAX, 0);
                E.mov_mreg(true, R15, doff + 8, RAX);
            }
            return;
        }
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        E.not_r(is64, RAX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kTst: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[0].reg, RAX);
        truncReg(RAX, w);
        emitOpValue(in.operands[1], w, RCX);
        truncReg(RCX, w);
        E.alu_rr(4, is64, RAX, RCX);
        saveFlags(false);
        return;
    }
    case Opcode::kLsl:
    case Opcode::kLsr:
    case Opcode::kAsr:
    case Opcode::kRor: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        uint8_t ext = 4;
        if (in.opcode == Opcode::kLsr) ext = 5;
        else if (in.opcode == Opcode::kAsr) ext = 7;
        else if (in.opcode == Opcode::kRor) ext = 1;
        if (in.operands[2].kind == OperandKind::kImm) {
            const unsigned amt = static_cast<unsigned>(in.operands[2].imm) & (is64 ? 63u : 31u);
            E.shift_ri(ext, is64, RAX, static_cast<uint8_t>(amt));
        } else {
            readRegRef(in.operands[2].reg, RCX);
            truncReg(RCX, w);
            E.alu_ri(4, false, RCX, static_cast<int32_t>(is64 ? 63 : 31));
            E.shift_cl(ext, is64, RAX);
        }
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kUbfm:
    case Opcode::kSbfm:
    case Opcode::kBfm:
    case Opcode::kUbfx:
    case Opcode::kSbfx:
    case Opcode::kBfxil: {
        const bool w = in.operands[0].reg.width == 32;
        const unsigned bits = w ? 32u : 64u;
        const uint64_t wmask = w ? 0xffffffffULL : ~0ULL;
        readRegRef(in.operands[1].reg, RAX);
        if (w) truncReg(RAX, true);
        const unsigned lsb = static_cast<unsigned>(in.operands[2].imm) & (bits - 1);
        const unsigned width = static_cast<unsigned>(in.operands[3].imm);
        const uint64_t vmask = (width >= bits ? ~0ULL : ((1ULL << width) - 1ULL)) & wmask;
        const bool sign = (in.opcode == Opcode::kSbfx || in.opcode == Opcode::kSbfm);
        const bool bfxil = (in.opcode == Opcode::kBfxil);
        const bool bfm = (bfxil || in.opcode == Opcode::kBfm);
        auto signExtend = [&](int reg) {
            if (sign && width > 0 && width < 64) {
                E.shift_ri(4, true, reg, static_cast<uint8_t>(64 - width));
                E.shift_ri(7, true, reg, static_cast<uint8_t>(64 - width));
            }
        };
        if (in.bitfield_insert && !bfm) {
            if (vmask != ~0ULL) andImmReg(true, RAX, vmask);
            signExtend(RAX);
            if (lsb != 0) E.shift_ri(4, true, RAX, static_cast<uint8_t>(lsb));
            if (w) truncReg(RAX, true);
        } else if (!bfm) {
            if (lsb != 0) E.shift_ri(5, true, RAX, static_cast<uint8_t>(lsb));
            if (vmask != ~0ULL) andImmReg(true, RAX, vmask);
            signExtend(RAX);
            if (w) truncReg(RAX, true);
        } else if (bfxil) {
            readRegRef(in.operands[0].reg, RCX);
            if (w) truncReg(RCX, true);
            if (lsb != 0) E.shift_ri(5, true, RAX, static_cast<uint8_t>(lsb));
            if (vmask != ~0ULL) andImmReg(true, RAX, vmask);
            const uint64_t keep = (~vmask) & wmask;
            if (keep != ~0ULL) andImmReg(true, RCX, keep);
            E.alu_rr(1, true, RAX, RCX);
            if (w) truncReg(RAX, true);
        } else {
            readRegRef(in.operands[0].reg, RCX);
            if (w) truncReg(RCX, true);
            if (vmask != ~0ULL) andImmReg(true, RAX, vmask);
            if (lsb != 0) E.shift_ri(4, true, RAX, static_cast<uint8_t>(lsb));
            const uint64_t keep = (~(vmask << lsb)) & wmask;
            if (keep != ~0ULL) andImmReg(true, RCX, keep);
            E.alu_rr(1, true, RAX, RCX);
            if (w) truncReg(RAX, true);
        }
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kExtr: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        readRegRef(in.operands[2].reg, RCX);
        truncReg(RCX, w);
        const unsigned lsb = static_cast<unsigned>(in.operands[3].imm) & (is64 ? 63u : 31u);
        E.shrd(is64, RCX, RAX, static_cast<uint8_t>(lsb));
        E.mov_rr(is64, RAX, RCX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kClz: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        emitClzCore(RAX, is64, w ? 32u : 64u);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kCls: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        E.mov_rr(true, RCX, RAX);
        E.shift_ri(7, is64, RCX, 1);
        E.alu_rr(6, is64, RAX, RCX);
        E.shift_ri(4, is64, RAX, 1);
        if (w) truncReg(RAX, true);
        emitClzCore(RAX, is64, w ? 31u : 63u);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kRev: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        readRegRef(in.operands[1].reg, RAX);
        if (is64) E.bswap(true, RAX);
        else E.bswap(false, RAX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kRev16: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        const uint64_t mask = w ? 0x00ff00ffULL : 0x00ff00ff00ff00ffULL;
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        E.mov_rr(true, RCX, RAX);
        andImmReg(is64, RAX, mask);
        E.shift_ri(4, is64, RAX, 8);
        E.shift_ri(5, is64, RCX, 8);
        andImmReg(is64, RCX, mask);
        E.alu_rr(1, is64, RAX, RCX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kRev32: {
        const bool w = in.operands[0].reg.width == 32;
        readRegRef(in.operands[1].reg, RAX);
        if (w) {
            E.bswap(false, RAX);
        } else {
            E.bswap(true, RAX);
            E.shift_ri(1, true, RAX, 32);
        }
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kCsel:
    case Opcode::kCsinc:
    case Opcode::kCsinv:
    case Opcode::kCsneg: {
        const bool w = in.operands[0].reg.width == 32;
        evalCondTo(cc, R9);
        readRegRef(in.operands[1].reg, RAX);
        truncReg(RAX, w);
        readRegRef(in.operands[2].reg, RCX);
        truncReg(RCX, w);
        E.mov_rr(true, RDX, RCX);
        if (in.opcode == Opcode::kCsinc) E.alu_ri(0, true, RDX, 1);
        else if (in.opcode == Opcode::kCsinv) E.not_r(true, RDX);
        else if (in.opcode == Opcode::kCsneg) E.neg_r(true, RDX);
        E.test_rr(false, R9, R9);
        E.cmovcc(true, 4, RAX, RDX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kCset:
    case Opcode::kCsetm: {
        const bool w = in.operands[0].reg.width == 32;
        evalCondTo(cc, R9);
        E.test_rr(false, R9, R9);
        if (in.opcode == Opcode::kCset) {
            E.setcc(5, RAX);
            E.movzx8_r32(RAX, RAX);
        } else {
            E.mov_ri(true, RAX, w ? 0xffffffffULL : ~0ULL);
            E.mov_ri(false, RCX, 0);
            E.cmovcc(true, 4, RAX, RCX);
        }
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kCinc:
    case Opcode::kCinv:
    case Opcode::kCneg: {
        const bool w = in.operands[0].reg.width == 32;
        evalCondTo(cc, R9);
        readRegRef(in.operands[1].reg, RCX);
        truncReg(RCX, w);
        E.mov_rr(true, RAX, RCX);
        if (in.opcode == Opcode::kCinc) E.alu_ri(0, true, RAX, 1);
        else if (in.opcode == Opcode::kCinv) E.not_r(true, RAX);
        else E.neg_r(true, RAX);
        E.test_rr(false, R9, R9);
        E.cmovcc(true, 4, RAX, RCX);
        writeRegRef(in.operands[0].reg, RAX);
        return;
    }
    case Opcode::kCcmp:
    case Opcode::kCcmn: {
        const bool w = in.operands[0].reg.width == 32;
        const bool is64 = !w;
        evalCondTo(cc, R9);
        readRegRef(in.operands[0].reg, RAX);
        truncReg(RAX, w);
        emitOpValue(in.operands[1], w, RCX);
        truncReg(RCX, w);
        const bool sub = (in.opcode == Opcode::kCcmp);
        E.alu_rr(sub ? 5 : 0, is64, RAX, RCX);
        saveFlags(sub);
        const uint32_t imm4 = static_cast<uint32_t>(in.operands[2].imm) & 0xfu;
        E.mov_ri(false, RAX, imm4 << 28);
        E.test_rr(false, R9, R9);
        E.cmovcc(true, 4, R14, RAX);
        return;
    }
    case Opcode::kAdr:
    case Opcode::kAdrp: {
        rcSetConst(in.operands[0].reg, in.operands[1].imm);
        return;
    }
    case Opcode::kB:
    case Opcode::kBl:
    case Opcode::kBCond:
    case Opcode::kBr:
    case Opcode::kBlr:
    case Opcode::kRet:
    case Opcode::kCbz:
    case Opcode::kCbnz:
    case Opcode::kTbz:
    case Opcode::kTbnz:
        return;
    case Opcode::kIsb:
        if (P.hw_mmu)
            emitHwmmuFlushPendingIc(in.pc + 4);
        return;
    case Opcode::kLdr:
    case Opcode::kStr:
    case Opcode::kLdur:
    case Opcode::kStur:
    case Opcode::kLdrb:
    case Opcode::kStrb:
    case Opcode::kLdrh:
    case Opcode::kStrh:
    case Opcode::kLdrsb:
    case Opcode::kLdrsh:
    case Opcode::kLdrsw:
    case Opcode::kLdp:
    case Opcode::kStp:
    case Opcode::kLdpsw:
    case Opcode::kLdurb:
    case Opcode::kSturb:
    case Opcode::kLdurh:
    case Opcode::kSturh:
    case Opcode::kLdursb:
    case Opcode::kLdursh:
    case Opcode::kLdursw:
        emitLoadStore(in);
        return;
    case Opcode::kMrs:
    case Opcode::kMsr:
        emitSystem(in);
        return;
    case Opcode::kLdxr:
    case Opcode::kLdaxr:
    case Opcode::kStxr:
    case Opcode::kStlxr:
    case Opcode::kLdxp:
    case Opcode::kLdaxp:
    case Opcode::kStxp:
    case Opcode::kStlxp:
    case Opcode::kLdar:
    case Opcode::kLdapr:
    case Opcode::kStlr:
    case Opcode::kClrex:
    case Opcode::kLseAt:
    case Opcode::kLseCas:
    case Opcode::kLseCasP:
        emitExclusiveLse(in);
        return;
    case Opcode::kVecLd:
    case Opcode::kVecLdrLit:
    case Opcode::kVecSt:
    case Opcode::kVecMovi:
    case Opcode::kVecMvni:
    case Opcode::kVecFmovImm:
    case Opcode::kVecCopy:
    case Opcode::kVecAnd:
    case Opcode::kVecOrr:
    case Opcode::kVecEor:
    case Opcode::kVecBic:
    case Opcode::kVecOrn:
    case Opcode::kVecBsl:
    case Opcode::kVecBit:
    case Opcode::kVecBif:
    case Opcode::kVecExt:
    case Opcode::kVecAdd:
    case Opcode::kVecSub:
    case Opcode::kVecMinMax:
    case Opcode::kVecMinMaxP:
    case Opcode::kVecMul:
    case Opcode::kVecWideAddSub:
    case Opcode::kVecAddhn:
    case Opcode::kVecShiftReg:
    case Opcode::kVecSat:
    case Opcode::kVecAbdAba:
    case Opcode::kVecZip:
    case Opcode::kVecPmull:
    case Opcode::kVecNeg:
    case Opcode::kVecAbs:
    case Opcode::kVecNarrow:
    case Opcode::kVecReduce:
    case Opcode::kVecAdalp:
    case Opcode::kVecCnt:
    case Opcode::kVecRbit:
    case Opcode::kVecSqUnary:
    case Opcode::kVecRev:
    case Opcode::kVecShiftImm:
    case Opcode::kVecWidenShift:
    case Opcode::kVecMulWide:
    case Opcode::kVecCmp:
    case Opcode::kVecTbl:
    case Opcode::kVecAddp:
    case Opcode::kVecCrypto:
    case Opcode::kVecCrypto4:
    case Opcode::kVecOrrImm:
    case Opcode::kVecBicImm:
    case Opcode::kVecLdStruct:
    case Opcode::kVecStStruct:
    case Opcode::kDup:
    case Opcode::kIns:
    case Opcode::kUmov:
    case Opcode::kSmov:
        emitVec(in);
        return;
    case Opcode::kFmov:
    case Opcode::kScvtf:
    case Opcode::kUcvtf:
    case Opcode::kFcvtzs:
    case Opcode::kFcvtzu:
    case Opcode::kFcvt:
    case Opcode::kFadd:
    case Opcode::kFsub:
    case Opcode::kFmin:
    case Opcode::kFmax:
    case Opcode::kFminnm:
    case Opcode::kFmaxnm:
    case Opcode::kFmul:
    case Opcode::kFnmul:
    case Opcode::kFmadd:
    case Opcode::kFmsub:
    case Opcode::kFnmadd:
    case Opcode::kFnmsub:
    case Opcode::kFdiv:
    case Opcode::kFabs:
    case Opcode::kFneg:
    case Opcode::kFsqrt:
    case Opcode::kFrinta:
    case Opcode::kFrintn:
    case Opcode::kFrintp:
    case Opcode::kFrintm:
    case Opcode::kFrintz:
    case Opcode::kFrintx:
    case Opcode::kFrinti:
    case Opcode::kFrint32z:
    case Opcode::kFrint32x:
    case Opcode::kFrint64z:
    case Opcode::kFrint64x:
    case Opcode::kFjcvtzs:
    case Opcode::kFcmp:
    case Opcode::kFcmpe:
    case Opcode::kFccmp:
    case Opcode::kFccmpe:
    case Opcode::kFcsel:
        emitFp(in);
        return;
    default:
        fail("emitInst unsupported opcode");
        return;
    }
}

void Builder::emitGoEdge(const Edge &e, uint64_t from_pc)
{
    (void)from_pc;
    if (e.is_exit) {
        emitExitTo(e.target, e.chainable);
        return;
    }
    if (e.backedge) {
        if (!has_chain) {
            E.mov_ri(true, RAX, e.target);
            E.jmp(lab_ret);
            return;
        }
        uint32_t loop_insns = 0;
        int lo = e.bb;
        int hi = cur_bb >= 0 ? cur_bb : e.bb;
        if (lo > hi) std::swap(lo, hi);
        for (int bi = lo; bi <= hi && static_cast<size_t>(bi) < bbs.size(); ++bi) {
            if (bi < 0) continue;
            const size_t cnt = bbs[static_cast<size_t>(bi)].insns.size();
            loop_insns += static_cast<uint32_t>(cnt > 1000000u ? 1000000u : cnt);
        }
        if (loop_insns == 0) loop_insns = 1;
        const int lCont = E.label();
        E.mov_rmem(false, R10, RSP, SLOT_LOOP);
        E.alu_ri(5, false, R10, 1);
        E.store_mreg(4, RSP, SLOT_LOOP, R10);
        for (uint32_t left = loop_insns; left > 0;) {
            const uint32_t chunk = left > 120u ? 120u : left;
            E.alu_rmem_imm8(0, false, RSP, SLOT_DYN, static_cast<int8_t>(chunk));
            left -= chunk;
        }
        E.test_rr(false, R10, R10);
        E.jcc(5, lCont);
        if (P.hw_mmu) {
            /* Loop budget expired inside KVM: check pending IRQ first, then
             * consume the slice/chain budget and refill the loop counter
             * instead of bouncing back to the host every ~8K instructions. */
            const int lNoLoopIrq = E.label();
            const int lLoopBudgetFail = E.label();
            E.mov_rmem(false, R10, R15,
                        static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, hw_irq_pending)));
            E.mov_rmem(false, R11, R15,
                        static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, pstate)));
            E.shift_ri(5, false, R11, 6);
            E.alu_ri(6, false, R11, 3);
            E.test_rr(false, R10, R11);
            E.jcc(4, lNoLoopIrq);
            E.mov_ri(false, R10, 2);
            E.mov_mreg(false, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, dbg_exit_cause)), R10);
            E.mov_ri(true, RAX, e.target);
            E.jmp(lab_ret);
            E.bind(lNoLoopIrq);
            uint32_t refill_block_insns = 0;
            for (const BB &b : bbs) {
                const size_t n = b.insns.size();
                refill_block_insns += static_cast<uint32_t>(n > 1000000u ? 1000000u : n);
            }
            uint32_t refill_loop_budget = refill_block_insns != 0 ? (8192u / refill_block_insns) : 4096u;
            if (refill_loop_budget < 64u) refill_loop_budget = 64u;
            if (refill_loop_budget > 4096u) refill_loop_budget = 4096u;
            uint64_t refill_insns = static_cast<uint64_t>(refill_loop_budget) * loop_insns;
            uint64_t chunk_units64 = (refill_insns + 7ULL) / 8ULL;
            if (chunk_units64 == 0) chunk_units64 = 1;
            if (chunk_units64 > 2048ULL) chunk_units64 = 2048ULL;
            const uint32_t chunk_units = static_cast<uint32_t>(chunk_units64);
            E.mov_rmem(true, R11, R15, static_cast<int>(HWMMU_OFF_CHAIN_STATE + 8));
            E.test_rr(true, R11, R11);
            E.jcc(4, lLoopBudgetFail);
            E.alu_ri(5, true, R11, chunk_units);
            E.jcc(2, lLoopBudgetFail);
            E.mov_mreg(true, R15, static_cast<int>(HWMMU_OFF_CHAIN_STATE + 8), R11);
            E.mov_ri(false, R10, refill_loop_budget);
            E.store_mreg(4, RSP, SLOT_LOOP, R10);
            E.jmp(lCont);
            E.bind(lLoopBudgetFail);
            E.mov_ri(false, R10, 1);
            E.mov_mreg(false, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, dbg_exit_cause)), R10);
            E.mov_ri(true, RAX, e.target);
            E.jmp(lab_ret);
        } else {
            E.mov_ri(true, RAX, e.target);
            E.jmp(lab_ret);
        }
        E.bind(lCont);
        E.jmp(bb_label[static_cast<size_t>(e.bb)]);
    } else {
        E.jmp(bb_label[static_cast<size_t>(e.bb)]);
    }
}

void Builder::emitExitTo(uint64_t target, bool chainable)
{
    if (chainable && has_chain && chain_miss_stats) {
        const uint32_t kind = ((target & ~0xfffULL) != entry_page) ? 3u : 4u;
        E.mov_ri(false, R10, kind);
        E.mov_mreg(false, RSP, SLOT_MISS_KIND, R10);
    }
    E.mov_ri(true, RAX, target);
    if (P.hw_mmu && !chainable) {
        E.mov_ri(false, R10, 4);
        E.mov_mreg(false, R15, static_cast<int>(HWMMU_OFF_CTRL + offsetof(KvmVcpuCtrl, dbg_exit_cause)), R10);
    }
    E.jmp((chainable && has_chain) ? lab_chain : lab_ret);
}

void Builder::emitCondBranch(const Insn &in, const BB &bb)
{
    rcFlushAll();
    Cond cc = in.cond;
    for (int i = 0; i < in.operand_count; ++i) {
        if (in.operands[i].kind == OperandKind::kCond) { cc = in.operands[i].cond; break; }
    }
    const int lFalse = E.label();
    if (in.opcode == Opcode::kBCond) {
        int bit = -1;
        bool jnc_false = true;
        switch (cc) {
        case Cond::kEq: bit = 30; jnc_false = true;  break;
        case Cond::kNe: bit = 30; jnc_false = false; break;
        case Cond::kHs: bit = 29; jnc_false = true;  break;
        case Cond::kLo: bit = 29; jnc_false = false; break;
        case Cond::kMi: bit = 31; jnc_false = true;  break;
        case Cond::kPl: bit = 31; jnc_false = false; break;
        case Cond::kVs: bit = 28; jnc_false = true;  break;
        case Cond::kVc: bit = 28; jnc_false = false; break;
        default: break;
        }
        if (bit >= 0) {
            E.bt_ri(false, R14, static_cast<uint8_t>(bit));
            E.jcc(jnc_false ? 3 /* jnc */ : 2 /* jc */, lFalse);
        } else {
            evalCondTo(cc, R9);
            E.test_rr(false, R9, R9);
            E.jcc(4, lFalse);
        }
    } else if (in.opcode == Opcode::kCbz || in.opcode == Opcode::kCbnz) {
        const bool w = in.operands[0].reg.width == 32;
        const int h = rcReadHost(in.operands[0].reg, R9, w);
        E.test_rr(!w, h, h);
        E.jcc(in.opcode == Opcode::kCbz ? 5 : 4, lFalse);
    } else {
        const bool w = in.operands[0].reg.width == 32;
        const int h = rcReadHost(in.operands[0].reg, R9, w);
        const unsigned bit = static_cast<unsigned>(in.operands[1].imm) & 63u;
        E.bt_ri(true, h, static_cast<uint8_t>(bit));
        E.jcc(in.opcode == Opcode::kTbz ? 2 : 3, lFalse);
    }
    rcInvalidateAll();
    emitGoEdge(bb.e0, in.pc);
    E.bind(lFalse);
    emitGoEdge(bb.e1, in.pc);
}

void Builder::emitDynamicBranch(const Insn &in)
{
    RegRef rt;
    if (in.opcode == Opcode::kRet) {
        if (in.operand_count > 0 && in.operands[0].kind == OperandKind::kReg && in.operands[0].reg.valid())
            rt = in.operands[0].reg;
        else
            rt = RegRef{Gpr::k30, 64};
    } else {
        rt = in.operands[0].reg;
    }
    readRegRef(rt, RAX);
    if (in.pac_auth) pacLowerReg(RAX);
    if (in.opcode == Opcode::kBlr) {
        rcSetConst(RegRef{Gpr::k30, 64}, in.pc + 4);
    }
    rcFlushAndInvalidateAll();
    if (has_chain && chain_miss_stats) {
        const uint32_t kind = (in.opcode == Opcode::kRet) ? 0u : (in.opcode == Opcode::kBr ? 1u : 2u);
        E.mov_ri(false, R10, kind);
        E.mov_mreg(false, RSP, SLOT_MISS_KIND, R10);
    }
    E.jmp(has_chain ? lab_chain : lab_ret);
}

void Builder::emitTerm(const Insn &in, const BB &bb)
{
    switch (bb.term) {
    case TermKind::kIsb:
        rcFlushAndInvalidateAll();
        E.mov_ri(true, RAX, in.pc + 4);
        E.jmp(has_chain ? lab_chain : lab_ret);
        return;
    case TermKind::kJmp:
        if (in.opcode == Opcode::kBl) {
            rcSetConst(RegRef{Gpr::k30, 64}, in.pc + 4);
        }
        rcFlushAndInvalidateAll();
        emitGoEdge(bb.e0, in.pc);
        return;
    case TermKind::kCond:
        emitCondBranch(in, bb);
        return;
    case TermKind::kDynamic:
        emitDynamicBranch(in);
        return;
    case TermKind::kExit:
    default:
        if (P.hw_mmu) {
            bool cold = (in.opcode == Opcode::kAt);
            if (in.opcode == Opcode::kMsr && hwmmuSysregFormOk(in) && !hwmmuMsrInline(in))
                cold = true;
            if (in.opcode == Opcode::kMrs && hwmmuSysregFormOk(in) && !hwmmuMrsInline(in))
                cold = true;
            if (cold) {
                rcFlushAndInvalidateAll();
                E.mov_ri(true, RAX, in.pc);
                E.jmp(lab_hwmmu_abort_tramp);
                return;
            }
        }
        rcFlushAndInvalidateAll();
        emitExitTo(bb.exit_pc, bb.exit_chainable);
        return;
    }
}

void Builder::emitBB(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(bbs.size())) return;
    cur_bb = idx;
    emitted_term_jump = false;
    E.bind(bb_label[static_cast<size_t>(idx)]);
    const BB &bb = bbs[static_cast<size_t>(idx)];
    const bool has_term = (bb.term != TermKind::kExit);
    const size_t n = bb.insns.size();
    const size_t limit = (has_term && n > 0) ? (n - 1) : n;
    /* Conservative intra-BB dead-flag elimination: skip 16-insn saveFlags() when a pure
     * flag-setting ALU op is strictly overwritten before any flag reader, faulting op,
     * or BB exit. */
    std::vector<uint8_t> skip_flags(limit, 0);
    auto writesAllFlags = [](const Insn &x) {
        if (x.opcode == Opcode::kCmp || x.opcode == Opcode::kCmn || x.opcode == Opcode::kTst)
            return true;
        return x.sets_flags && (x.opcode == Opcode::kAdd || x.opcode == Opcode::kSub ||
                                x.opcode == Opcode::kNeg || x.opcode == Opcode::kAnd ||
                                x.opcode == Opcode::kBic);
    };
    auto mayReadOrFaultFlags = [](const Insn &x) {
        switch (x.opcode) {
        case Opcode::kMov:
        case Opcode::kMovz:
        case Opcode::kMovn:
        case Opcode::kMovk:
        case Opcode::kAdd:
        case Opcode::kSub:
        case Opcode::kNeg:
        case Opcode::kAnd:
        case Opcode::kOrr:
        case Opcode::kEor:
        case Opcode::kBic:
        case Opcode::kOrn:
        case Opcode::kEon:
        case Opcode::kCmp:
        case Opcode::kCmn:
        case Opcode::kTst:
        case Opcode::kLsl:
        case Opcode::kLsr:
        case Opcode::kAsr:
        case Opcode::kRor:
        case Opcode::kAdr:
        case Opcode::kAdrp:
        case Opcode::kNop:
            return false;
        default:
            return true;
        }
    };
    bool live_flags = true;
    if (has_term && n > 0) {
        const Insn &t = bb.insns.back();
        if (t.opcode == Opcode::kCbz || t.opcode == Opcode::kCbnz ||
            t.opcode == Opcode::kTbz || t.opcode == Opcode::kTbnz ||
            t.opcode == Opcode::kB || t.opcode == Opcode::kBl ||
            t.opcode == Opcode::kRet || t.opcode == Opcode::kBr ||
            t.opcode == Opcode::kBlr) {
            live_flags = true;
        }
    }
    for (size_t i = limit; i-- > 0;) {
        const Insn &in = bb.insns[i];
        const bool wr = writesAllFlags(in);
        if (wr && !live_flags)
            skip_flags[i] = 1;
        if (mayReadOrFaultFlags(in))
            live_flags = true;
        else if (wr)
            live_flags = false;
    }
    rcReset();
    regcache_active = regcache_en;
    if (regcache_active) {
        auto noteRef = [&](const RegRef &rr, uint16_t ii) {
            const int g = guestIdx(rr);
            if (g >= 0) {
                rc_use_count[g]++;
                rc_last_use[g] = ii;
            }
        };
        for (size_t i = 0; i < n; ++i) {
            const uint16_t ii = static_cast<uint16_t>(i);
            const Insn &in = bb.insns[i];
            for (int k = 0; k < in.operand_count; ++k) {
                const Operand &o = in.operands[k];
                if (o.kind == OperandKind::kReg) noteRef(o.reg, ii);
                else if (o.kind == OperandKind::kMem) {
                    noteRef(o.base, ii);
                    noteRef(o.index, ii);
                }
            }
            if (in.opcode == Opcode::kRet && in.operand_count == 0) {
                rc_use_count[30]++;
                rc_last_use[30] = ii;
            } else if (in.opcode == Opcode::kBl || in.opcode == Opcode::kBlr) {
                rc_use_count[30]++;
                rc_last_use[30] = ii;
            }
        }
    }
    for (size_t i = 0; i < limit && !failed; ++i) {
        cur_insn_idx = static_cast<uint16_t>(i);
        rcUnpinAll();
        suppress_flags = (skip_flags[i] != 0);
        if (P.hw_mmu && P.hwmmu_vm != nullptr)
            hw_marks.push_back(std::make_pair(E.cur_pos(), bb.insns[i].pc));
        emitInst(bb.insns[i]);
    }
    cur_insn_idx = static_cast<uint16_t>(n > 0 ? n - 1 : 0);
    rcUnpinAll();
    suppress_flags = false;
    if (failed) {
        regcache_active = false;
        return;
    }
    if (has_term && n > 0) emitTerm(bb.insns.back(), bb);
    else if (!emitted_term_jump) {
        rcFlushAndInvalidateAll();
        emitExitTo(bb.exit_pc, bb.exit_chainable);
    }
    regcache_active = false;
}

// __PART2_C__
void Builder::emitPrologue()
{
    if (use_dual_split) {
        /* WP-D1b: Hot body begins directly at fast_code (offset 0, 16-byte aligned).
         * Register save, frame allocation, and TLB epoch reload live in shared
         * g_enter_pic_trampoline[mode] in the first 4 KiB of g_hot_arena. */
        E.bind(lab_fast_entry);
        fast_entry_off = E.cur_pos();
        has_fast_entry = true;
    } else {
        if (P.pic_mode && P.mmu_on) {
            E.bind(lab_pic_entry);
        }
        E.push_r(RBP);
        E.push_r(RBX);
        E.push_r(R12);
        E.push_r(R13);
        E.push_r(R14);
        E.push_r(R15);
        E.alu_ri(5, true, RSP, kFrameSize);
        E.mov_rr(true, R15, RDI);
        if (P.pic_mode && P.mmu_on) {
            /* DirectPicFn(CpuRegs *regs, void *tlb_table): RSI is already tlb_table,
             * and CpuRegs already holds sp/x0..x3 (skip 5 redundant stores). */
            E.mov_rr(true, RBX, RSI);
            E.mov_rmem(false, R14, R15, static_cast<int>(kCpuNzcvOff));
            emitReloadTlbEpochs();
            if (E.buf.size() & 1u) E.u8(0x90);
            fast_entry_off = E.buf.size();
            has_fast_entry = true;
        } else {
            E.mov_mreg(true, R15, static_cast<int>(kCpuSpOff), RSI);
            E.mov_mreg(true, R15, 0, RDX);
            E.mov_mreg(true, R15, 8, RCX);
            E.mov_mreg(true, R15, 16, R8);
            E.mov_mreg(true, R15, 24, R9);
            E.mov_rmem(false, R14, R15, static_cast<int>(kCpuNzcvOff));
            if (P.mmu_on) {
                emitReloadTlbEpochs();
                E.mov_ri(true, RBX, reinterpret_cast<uint64_t>(P.tlb_table));
                if (E.buf.size() & 1u) E.u8(0x90);
                fast_entry_off = E.buf.size();
                has_fast_entry = true;
            } else {
                if (P.ram_host_const != nullptr) {
                    E.mov_ri(true, RBX, reinterpret_cast<uint64_t>(P.ram_host_const));
                } else if (P.ram_region_index >= 0) {
                    uint64_t regions = 0;
                    if (helper("xlt_sym_ram_regions", regions)) {
                        E.mov_ri(true, R10, regions);
                        E.mov_rmem(true, RBX, R10, P.ram_region_index * 8);
                    }
                } else if (P.ram != nullptr) {
                    E.mov_ri(true, RBX, reinterpret_cast<uint64_t>(P.ram));
                } else {
                    fail("flat direct jit without ram");
                }
                E.mov_ri(true, R12, P.ram_base);
                E.mov_ri(true, R13, P.ram_size);
            }
        }
    }
    if (fp_needs_fpcr) {
        emitLoadFpcrToSlot(first_fp_pc);
    }
    if (has_backedge) {
        uint32_t block_insns = 0;
        for (const BB &b : bbs) {
            const size_t n = b.insns.size();
            block_insns += static_cast<uint32_t>(n > 1000000u ? 1000000u : n);
        }
        uint32_t loop_budget = block_insns != 0 ? (8192u / block_insns) : 4096u;
        if (loop_budget < 64u) loop_budget = 64u;
        if (loop_budget > 4096u) loop_budget = 4096u;
        E.mov_ri(false, R10, 0);
        E.mov_mreg(false, RSP, SLOT_DYN, R10);
        E.mov_ri(false, RAX, loop_budget);
        E.mov_mreg(false, RSP, SLOT_LOOP, RAX);
    }
}

void Builder::emitExitStubs()
{
    if (failed) return;
    auto emitSpSync = [&]() {
        if (!sp_written) return;
        if (P.pic_mode && P.mmu_on) {
            const int lSkip = E.label();
            E.mov_rmem(true, R11, RBX, tlbStateDisp(kTlbActiveSpSlotOff));
            E.test_rr(true, R11, R11);
            E.jcc(4, lSkip);
            E.mov_rmem(true, R10, R15, static_cast<int>(kCpuSpOff));
            E.mov_mreg(true, R11, 0, R10);
            E.bind(lSkip);
            return;
        }
        if (P.tlb_state != nullptr) {
            const auto *st = static_cast<const JitTlbState *>(P.tlb_state);
            const uint64_t slot_addr = reinterpret_cast<uint64_t>(&st->active_sp_slot);
            const int lSkip = E.label();
            E.mov_ri(true, R11, slot_addr);
            E.mov_rmem(true, R11, R11, 0);
            E.test_rr(true, R11, R11);
            E.jcc(4, lSkip);
            E.mov_rmem(true, R10, R15, static_cast<int>(kCpuSpOff));
            E.mov_mreg(true, R11, 0, R10);
            E.bind(lSkip);
            return;
        }
        uint64_t spw = 0;
        if (helper("xlt_sp_write", spw)) {
            E.mov_mreg(true, RSP, SLOT_WB, RAX);
            E.mov_rmem(true, RDI, R15, static_cast<int>(kCpuSpOff));
            E.mov_ri(true, R11, spw);
            E.call_reg(R11);
            E.mov_rmem(true, RAX, RSP, SLOT_WB);
        }
    };
    auto emitDynFlush = [&]() {
        if (!has_backedge || !has_chain) return;
        const int lSkip = E.label();
        E.mov_rmem(false, R10, RSP, SLOT_DYN);
        E.test_rr(false, R10, R10);
        E.jcc(4, lSkip);
        if (P.hw_mmu) {
            E.lea(R11, R15, static_cast<int64_t>(HWMMU_OFF_CHAIN_STATE));
        } else if (P.pic_mode && P.mmu_on) {
            E.mov_rmem(true, R11, RBX, tlbStateDisp(kTlbChainStateOff));
            E.test_rr(true, R11, R11);
            E.jcc(4, lSkip);
        } else {
            const uint64_t cs = reinterpret_cast<uint64_t>(P.chain_state);
            E.mov_ri(true, R11, cs);
        }
        E.mov_rmem(true, RDX, R11, 24);
        E.alu_rr(0, true, RDX, R10);
        E.mov_mreg(true, R11, 24, RDX);
        E.bind(lSkip);
    };
    if (use_dual_split) {
        if (P.hw_mmu) {
            const uintptr_t epi_target = dual_seg->hwmmu_epi_tramp;
            const uintptr_t chain_target =
                has_chain ? dual_seg->hwmmu_chain_tramp : dual_seg->hwmmu_epi_tramp;
            E.bind_external(lab_after, epi_target);
            if (!has_backedge) {
                E.bind_external(lab_chain, chain_target);
                E.bind_external(lab_ret, epi_target);
            } else {
                const int lChainTramp = E.ext_label(chain_target);
                const int lEpiTramp = E.ext_label(epi_target);
                E.setCold(false);
                E.bind(lab_chain);
                emitDynFlush();
                E.jmp(lChainTramp);
                E.setCold(true);
                E.bind(lab_ret);
                emitDynFlush();
                E.jmp(lEpiTramp);
            }
            return;
        }
        const unsigned mi = (P.mmu_mode >= 1u && P.mmu_mode <= 3u) ? (P.mmu_mode - 1u) : 0u;
        const uintptr_t epi_target =
            sp_written ? dual_seg->sp_epilogue_tramp[mi] : dual_seg->epilogue_tramp;
        const uintptr_t chain_target =
            has_chain ? (sp_written ? dual_seg->sp_chain_tramp[mi] : dual_seg->chain_tramp[mi])
                      : epi_target;
        E.bind_external(lab_after, dual_seg->epilogue_tramp);
        if (!has_backedge && !fp_flags_possible) {
            /* Zero exit-stub bytes in g_hot_arena: jump straight to L1i-pinned trampolines! */
            E.bind_external(lab_chain, chain_target);
            E.bind_external(lab_ret, epi_target);
        } else {
            const int lChainTramp = E.ext_label(chain_target);
            const int lEpiTramp = E.ext_label(epi_target);
            /* Hot chain tail for the minority of blocks with backedges or deferred FPSR. */
            E.setCold(false);
            E.bind(lab_chain);
            emitDynFlush();
            if (fp_flags_possible) {
                E.mov_mreg(true, RSP, SLOT_WB, RAX);
                emitFpFlushNow();
                E.mov_rmem(true, RAX, RSP, SLOT_WB);
            }
            E.jmp(lChainTramp);
            /* Fault/non-chain exit tail goes into g_cold_arena. */
            E.setCold(true);
            E.bind(lab_ret);
            emitDynFlush();
            if (fp_flags_possible) {
                E.mov_mreg(true, RSP, SLOT_WB, RAX);
                emitFpFlushNow();
                E.mov_rmem(true, RAX, RSP, SLOT_WB);
            }
            E.jmp(lEpiTramp);
        }
        /* Cold DirectPicFn (12B) and BlockFn compatibility adapters live in g_cold_arena. */
        E.setCold(true);
        const int lEnterTramp = E.ext_label(dual_seg->enter_pic_tramp[mi]);
        pic_stub_off = E.cur_pos();
        has_pic_stub = true;
        E.bind(lab_pic_entry);
        E.lea_rip_lab(RDX, lab_fast_entry);
        E.jmp(lEnterTramp);

        uint64_t get_tlb_fn = 0;
        if (P.resolve_symbol && P.resolve_symbol("xlt_current_tlb_table", &get_tlb_fn) &&
            get_tlb_fn != 0) {
            block_entry_off = E.cur_pos();
            has_block_entry = true;
            E.mov_mreg(true, RDI, static_cast<int>(kCpuSpOff), RSI);
            E.mov_mreg(true, RDI, 0, RDX);
            E.mov_mreg(true, RDI, 8, RCX);
            E.mov_mreg(true, RDI, 16, R8);
            E.mov_mreg(true, RDI, 24, R9);
            E.push_r(RDI);
            E.mov_ri(false, RDI, P.mmu_mode);
            E.mov_ri(true, R11, get_tlb_fn);
            E.call_reg(R11);
            E.pop_r(RDI);
            E.mov_rr(true, RSI, RAX);
            E.jmp(lab_pic_entry);
        }
        E.setCold(false);
        return;
    }
    if (has_chain) {
        const uint64_t cs = reinterpret_cast<uint64_t>(P.chain_state);
        const int64_t slots_off = static_cast<int64_t>(offsetof(JitChainState, slots));
        E.bind(lab_chain);
        emitDynFlush();
        if (fp_flags_possible) {
            E.mov_mreg(true, RSP, SLOT_WB, RAX);
            emitFpFlushNow();
            E.mov_rmem(true, RAX, RSP, SLOT_WB);
        }
        emitSpSync();
        if (P.pic_mode && P.mmu_on) {
            E.mov_rmem(true, RSI, RBX, tlbStateDisp(kTlbChainStateOff));
            E.test_rr(true, RSI, RSI);
            E.jcc(4, lab_after);
        } else {
            E.mov_ri(true, RSI, cs);
        }
        E.mov_rmem(true, R8, RSI, 8);
        E.test_rr(true, R8, R8);
        E.jcc(4, lab_after);
        E.mov_rmem(true, R9, RSI, 0);
        E.mov_rr(true, R10, RAX);
        E.shift_ri(5, true, R10, 2);
        E.mov_rr(true, R11, RAX);
        E.shift_ri(5, true, R11, 16);
        E.alu_rr(6, true, R10, R11);
        E.alu_ri(4, false, R10, 8191);
        E.shift_ri(4, true, R10, 6);
        E.alu_ri(0, true, R10, slots_off);
        E.alu_rr(0, true, R10, RSI);
        const int lHit = E.label();
        const int lMiss = E.label();
        E.mov_rmem(true, R11, R10, 0);
        E.alu_rr(6, true, R11, RAX);
        E.mov_rmem(true, RDX, R10, 8);
        E.alu_rr(6, true, RDX, R9);
        E.alu_rr(1, true, R11, RDX);
        E.jcc(4, lHit);
        E.alu_ri(0, true, R10, 32);
        E.mov_rmem(true, R11, R10, 0);
        E.alu_rr(6, true, R11, RAX);
        E.mov_rmem(true, RDX, R10, 8);
        E.alu_rr(6, true, RDX, R9);
        E.alu_rr(1, true, R11, RDX);
        E.jcc(5, lMiss);
        E.bind(lHit);
        E.alu_ri(5, true, R8, 1);
        E.mov_mreg(true, RSI, 8, R8);
        E.mov_rmem(true, RAX, R10, 24);
        E.mov_rmem(true, R11, RSI, 24);
        E.alu_rr(0, true, R11, RAX);
        E.mov_mreg(true, RSI, 24, R11);
        E.mov_rmem(true, R11, R10, 16);
        if (P.mmu_on) {
            const int lStdTail = E.label();
            E.bt_ri(true, R11, 0);
            E.jcc(3 /* jnc */, lStdTail);
            E.alu_ri(5, true, R11, 1);
            E.jmp_reg(R11);
            E.bind(lStdTail);
        }
        E.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
        E.mov_rr(true, RDI, R15);
        E.mov_rmem(true, RSI, R15, static_cast<int>(kCpuSpOff));
        E.mov_rmem(true, RDX, R15, 0);
        E.mov_rmem(true, RCX, R15, 8);
        E.mov_rmem(true, R8, R15, 16);
        E.mov_rmem(true, R9, R15, 24);
        E.alu_ri(0, true, RSP, kFrameSize);
        E.pop_r(R15);
        E.pop_r(R14);
        E.pop_r(R13);
        E.pop_r(R12);
        E.pop_r(RBX);
        E.pop_r(RBP);
        E.jmp_reg(R11);
        E.bind(lMiss);
        E.alu_rmem_imm8(0, false, RSI, 32, 1);
        if (chain_miss_stats) {
            E.mov_rmem(false, RDX, RSP, SLOT_MISS_KIND);
            E.shift_ri(4, true, RDX, 3);
            E.alu_rr(0, true, RDX, RSI);
            E.mov_ri(true, R10, static_cast<uint64_t>(offsetof(JitChainState, chain_miss_kind)));
            E.alu_rr(0, true, RDX, R10);
            E.alu_rmem_imm8(0, true, RDX, 0, 1);
        }
        E.jmp(lab_after);
    } else {
        E.bind(lab_chain);
    }
    E.bind(lab_ret);
    emitDynFlush();
    if (fp_flags_possible) {
        E.mov_mreg(true, RSP, SLOT_WB, RAX);
        emitFpFlushNow();
        E.mov_rmem(true, RAX, RSP, SLOT_WB);
    }
    emitSpSync();
    E.bind(lab_after);
    E.store_mreg(4, R15, static_cast<int>(kCpuNzcvOff), R14);
    E.alu_ri(0, true, RSP, kFrameSize);
    E.pop_r(R15);
    E.pop_r(R14);
    E.pop_r(R13);
    E.pop_r(R12);
    E.pop_r(RBX);
    E.pop_r(RBP);
    E.ret();
    if (P.pic_mode && P.mmu_on) {
        /* Cold BlockFn adapter for LLVM/MiniJIT -> direct_jit PIC chains and BlockFn callers:
         * BlockFn(RDI=regs, RSI=sp, RDX=x0, RCX=x1, R8=x2, R9=x3). */
        uint64_t get_tlb_fn = 0;
        if (P.resolve_symbol && P.resolve_symbol("xlt_current_tlb_table", &get_tlb_fn) &&
            get_tlb_fn != 0) {
            block_entry_off = E.buf.size();
            has_block_entry = true;
            E.mov_mreg(true, RDI, static_cast<int>(kCpuSpOff), RSI);
            E.mov_mreg(true, RDI, 0, RDX);
            E.mov_mreg(true, RDI, 8, RCX);
            E.mov_mreg(true, RDI, 16, R8);
            E.mov_mreg(true, RDI, 24, R9);
            E.push_r(RDI);
            E.mov_ri(false, RDI, P.mmu_mode);
            E.mov_ri(true, R11, get_tlb_fn);
            E.call_reg(R11);
            E.pop_r(RDI);
            E.mov_rr(true, RSI, RAX);
            E.jmp(lab_pic_entry);
        }
    }
}

bool Builder::compile()
{
    if (err_) err_->clear();
    if ((P.entry_pc & 3) != 0) {
        fail("unaligned entry pc");
        if (err_) *err_ = failmsg;
        return false;
    }
    if (P.mmu_on) {
        if (!P.soft_tlb || (!P.pic_mode && (P.tlb_state == nullptr || P.tlb_table == nullptr))) {
            fail("mmu direct jit requires soft tlb");
            if (err_) *err_ = failmsg;
            return false;
        }
    } else if (P.ram == nullptr && P.ram_host_const == nullptr && P.ram_region_index < 0) {
        fail("flat direct jit requires ram");
        if (err_) *err_ = failmsg;
        return false;
    }
    entry_page = P.entry_pc & ~0xfffULL;
    has_chain = P.pic_mode ? P.has_chain : (P.chain_state != nullptr);
    static const bool env_cm_stats = []() -> bool {
        const char *v = getenv("XLT_CHAIN_MISS_STATS");
        return v != nullptr && v[0] != '\0' && strcmp(v, "0") != 0;
    }();
    chain_miss_stats = env_cm_stats;
    static const bool env_vecld_shadow = []() -> bool {
        const char *v = getenv("XLT_VECLD_SHADOW");
        return v != nullptr && v[0] != '\0' && strcmp(v, "0") != 0;
    }();
    static const bool env_direct_vecld_off = []() -> bool {
        const char *v = getenv("XLT_DIRECT_VECLD");
        return v != nullptr && v[0] != '\0' && strcmp(v, "0") == 0;
    }();
    static const bool env_regcache_off = []() -> bool {
        const char *v = getenv("XLT_DIRECT_REGCACHE");
        return v != nullptr && v[0] != '\0' && strcmp(v, "0") == 0;
    }();
    regcache_en = !env_regcache_off;
    static const bool env_fp_fast = []() -> bool {
        const char *v = getenv("XLT_DIRECT_FP_FAST");
        return v == nullptr || v[0] == '\0' || strcmp(v, "0") != 0;
    }();
    fp_fast_en = env_fp_fast;
    static const bool env_fp_sse = []() -> bool {
        const char *v = getenv("XLT_DIRECT_FP_SSE");
        return v == nullptr || v[0] == '\0' || strcmp(v, "0") != 0;
    }();
    fp_sse_en = fp_fast_en && env_fp_sse;
    use_dual_split = hot_cold_split_enabled() &&
                     ((P.hw_mmu && P.mmu_on) ||
                      (P.pic_mode && P.mmu_on && P.mmu_mode >= 1u && P.mmu_mode <= 3u));
    if (use_dual_split) {
        /* M9.2: HWMMU blocks must live in primary DualArenaSegment mapped into KVM PML4[256]. */
        dual_seg = P.hw_mmu ? g_dual_arena.primary(chain_miss_stats)
                            : g_dual_arena.acquire(chain_miss_stats);
        if (dual_seg == nullptr) {
            use_dual_split = false;
        }
    }
    if (P.hw_mmu && !use_dual_split) {
        fail("hwmmu requires dual arena");
        if (err_) *err_ = failmsg;
        return false;
    }
    rcInitPool();
    vecld_shadow = env_vecld_shadow;
    direct_vecld = !env_direct_vecld_off || env_vecld_shadow;
    static const uint64_t env_cap_insns = []() -> uint64_t {
        const char *rc = getenv("XLT_RUN_CAP");
        if (rc != nullptr && *rc) {
            const unsigned long long v = strtoull(rc, nullptr, 10);
            if (v != 0) return static_cast<uint64_t>(v);
        }
        return 0;
    }();
    const uint64_t cap_insns = env_cap_insns != 0 ? env_cap_insns : (P.mmu_on ? 96ull : 256ull);
    run_cap_bytes = cap_insns * 4;
    lab_pic_entry = E.label();
    lab_fast_entry = E.label();
    lab_chain = E.label();
    lab_ret = E.label();
    lab_after = E.label();
    if (use_dual_split) {
        const unsigned mi = (P.mmu_mode >= 1u && P.mmu_mode <= 3u) ? (P.mmu_mode - 1u) : 0u;
        lab_slow_ld_tramp = E.ext_label(dual_seg->slow_ld_tramp[mi]);
        lab_slow_st_tramp = E.ext_label(dual_seg->slow_st_tramp[mi]);
        lab_hwmmu_abort_tramp = E.ext_label(dual_seg->hwmmu_abort_tramp);
    }
    if (!discover() || failed) {
        if (err_) *err_ = failmsg.empty() ? std::string("discover failed") : failmsg;
        return false;
    }
    emitPrologue();
    for (size_t i = 0; i < bbs.size() && !failed; ++i) emitBB(static_cast<int>(i));
    if (use_dual_split) E.setCold(true);
    if (!failed) emitSlowStubs();
    if (!failed) emitPairSlowStubs();
    if (!failed) emitVecSlowStubs();
    if (!failed) emitFpSlowStubs();
    if (!failed && P.hw_mmu) {
        for (const HwAbortStub &st : hw_abort_stubs) {
            E.bind(st.cold_stub_lbl);
            emitFlushSnap(st.dirty_snap);
            E.mov_ri(true, RAX, st.pc);
            E.jmp(lab_hwmmu_abort_tramp);
        }
    }
    if (use_dual_split) E.setCold(false);
    if (!failed) emitExitStubs();
    if (failed) {
        if (err_) *err_ = failmsg;
        return false;
    }
    if (E.buf.empty()) {
        fail("empty code");
        if (err_) *err_ = failmsg;
        return false;
    }
    if (use_dual_split) {
        void *hot_mem = nullptr;
        void *cold_mem = nullptr;
        if (!dual_seg->alloc_pair(E.buf.size(), E.cold_buf.size(), &hot_mem, &cold_mem)) {
            fail("dual arena alloc failed");
            if (err_) *err_ = failmsg;
            return false;
        }
        if (!E.finalizeDual(reinterpret_cast<uintptr_t>(hot_mem),
                            reinterpret_cast<uintptr_t>(cold_mem))) {
            fail("unresolved dual label");
            if (err_) *err_ = failmsg;
            return false;
        }
        memcpy(hot_mem, E.buf.data(), E.buf.size());
        if (cold_mem != nullptr && !E.cold_buf.empty()) {
            memcpy(cold_mem, E.cold_buf.data(), E.cold_buf.size());
        }
        if (P.hw_mmu && P.hwmmu_vm != nullptr && !hw_marks.empty()) {
            const uintptr_t seg_base = reinterpret_cast<uintptr_t>(dual_seg->base);
            const uint64_t hot_base_off =
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hot_mem) - seg_base);
            const uint64_t block_pc =
                (!bbs.empty() && !bbs[0].insns.empty()) ? bbs[0].insns[0].pc : 0;
            std::lock_guard<std::mutex> lk(g_hwdbg_mu);
            for (const auto &mk : hw_marks)
                g_hwdbg_marks.push_back(HwDbgMark{hot_base_off + static_cast<uint64_t>(mk.first),
                                                  mk.second, hot_base_off, block_pc});
        }
        if (P.hw_mmu && P.hwmmu_vm != nullptr && !hw_ex_recs.empty()) {
            const uintptr_t seg_base = reinterpret_cast<uintptr_t>(dual_seg->base);
            const uint32_t hot_base_off =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hot_mem) - seg_base);
            const uint32_t cold_base_off =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cold_mem) - seg_base);
            std::vector<HwMmuExEntry> entries;
            entries.reserve(hw_ex_recs.size());
            for (const HwExRec &r : hw_ex_recs) {
                const uint32_t h_off = hot_base_off + static_cast<uint32_t>(r.hot_rip_local_off);
                const uint32_t c_off =
                    cold_base_off + static_cast<uint32_t>(E.labs[static_cast<size_t>(r.cold_stub_lbl)].off);
                entries.push_back(HwMmuExEntry{h_off, c_off});
            }
            if (!P.hwmmu_vm->register_ex_entries(entries.data(), entries.size())) {
                fail("HwMmuExTable full");
                if (err_) *err_ = failmsg;
                return false;
            }
        }
        if (out_ != nullptr) {
            out_->fast_code = has_fast_entry
                ? static_cast<void *>(static_cast<uint8_t *>(hot_mem) + fast_entry_off)
                : nullptr;
            if (P.hw_mmu) {
                const uintptr_t seg_base = reinterpret_cast<uintptr_t>(dual_seg->base);
                out_->hwmmu_fast_kvm_va =
                    HWMMU_JIT_VA_BASE +
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out_->fast_code) - seg_base);
                out_->is_hw_mmu = true;
            }
            out_->pic_code = (has_pic_stub && cold_mem != nullptr)
                ? static_cast<void *>(static_cast<uint8_t *>(cold_mem) + pic_stub_off)
                : nullptr;
            out_->code = (has_block_entry && cold_mem != nullptr)
                ? static_cast<void *>(static_cast<uint8_t *>(cold_mem) + block_entry_off)
                : nullptr;
            out_->size = E.buf.size();
            out_->cold_size = E.cold_buf.size();
            out_->instruction_count = total_decoded;
            out_->page_splits = page_splits;
        }
        return true;
    }
    if (!E.finalize()) {
        fail("unresolved label");
        if (err_) *err_ = failmsg;
        return false;
    }
    void *mem = alloc_exec(E.buf.size());
    if (mem == nullptr) {
        fail("exec alloc failed");
        if (err_) *err_ = failmsg;
        return false;
    }
    memcpy(mem, E.buf.data(), E.buf.size());
    if (out_ != nullptr) {
        if (P.pic_mode && P.mmu_on) {
            out_->pic_code = mem;
            out_->code = has_block_entry
                ? static_cast<void *>(static_cast<uint8_t *>(mem) + block_entry_off)
                : nullptr;
        } else {
            out_->code = mem;
            out_->pic_code = nullptr;
        }
        out_->fast_code = (P.mmu_on && has_fast_entry)
            ? static_cast<void *>(static_cast<uint8_t *>(mem) + fast_entry_off)
            : nullptr;
        out_->size = E.buf.size();
        out_->cold_size = 0;
        out_->instruction_count = total_decoded;
        out_->page_splits = page_splits;
    }
    return true;
}

} // namespace

DirectFastEnterFn direct_jit_enter_pic_fn(unsigned mmu_mode)
{
    if (!hot_cold_split_enabled() || mmu_mode < 1u || mmu_mode > 3u)
        return nullptr;
    static const bool env_cm_stats = []() -> bool {
        const char *v = getenv("XLT_CHAIN_MISS_STATS");
        return v != nullptr && v[0] != '\0' && strcmp(v, "0") != 0;
    }();
    DualArenaSegment *seg = g_dual_arena.primary(env_cm_stats);
    if (seg == nullptr)
        return nullptr;
    return reinterpret_cast<DirectFastEnterFn>(seg->enter_pic_tramp[mmu_mode - 1u]);
}

bool direct_jit_primary_arena(void **base_out, size_t *size_out)
{
    static const bool env_cm_stats = []() -> bool {
        const char *v = getenv("XLT_CHAIN_MISS_STATS");
        return v != nullptr && v[0] != '\0' && strcmp(v, "0") != 0;
    }();
    DualArenaSegment *seg = g_dual_arena.primary(env_cm_stats);
    if (seg == nullptr || seg->base == nullptr)
        return false;
    if (base_out != nullptr)
        *base_out = seg->base;
    if (size_out != nullptr)
        *size_out = DualArenaSegment::kTotalBytes;
    return true;
}

bool direct_jit_hwmmu_debug_lookup(uint64_t kvm_rip, uint64_t *insn_pc, uint64_t *insn_off,
                                   uint64_t *block_off, uint64_t *block_pc)
{
    if (kvm_rip < HWMMU_JIT_VA_BASE) return false;
    const uint64_t rel = kvm_rip - HWMMU_JIT_VA_BASE;
    std::lock_guard<std::mutex> lk(g_hwdbg_mu);
    uint64_t best = 0;
    const HwDbgMark *bm = nullptr;
    for (const HwDbgMark &m : g_hwdbg_marks) {
        if (m.off <= rel && (bm == nullptr || m.off > bm->off)) bm = &m;
    }
    if (bm == nullptr) return false;
    best = bm->off;
    if (insn_pc) *insn_pc = bm->pc;
    if (insn_off) *insn_off = rel - best;
    if (block_off) *block_off = bm->block_off;
    if (block_pc) *block_pc = bm->block_pc;
    return true;
}

uint64_t direct_jit_hwmmu_enter_tramp_kvm_va()
{
    static const bool env_cm_stats = []() -> bool {
        const char *v = getenv("XLT_CHAIN_MISS_STATS");
        return v != nullptr && v[0] != '\0' && strcmp(v, "0") != 0;
    }();
    DualArenaSegment *seg = g_dual_arena.primary(env_cm_stats);
    if (seg == nullptr || seg->base == nullptr || seg->hwmmu_enter_tramp == 0)
        return 0;
    return HWMMU_JIT_VA_BASE +
           static_cast<uint64_t>(seg->hwmmu_enter_tramp - reinterpret_cast<uintptr_t>(seg->base));
}

bool direct_jit_compile(const DirectJitParams &params, DirectJitResult *out, std::string *err)
{
    Builder b(params, out, err);
    return b.compile();
}

} // namespace xlt
