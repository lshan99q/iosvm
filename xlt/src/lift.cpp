// SPDX-License-Identifier: MIT
/*
 * lift.cpp — lower decoded AArch64 instructions to LLVM IR.
 *
 * The register file lives in allocas and is promoted by mem2reg. NZCV is kept lazily: a block
 * only materialises the four i1 values when something reads them, and packs them back into the
 * guest nzcv word when it writes them. Generated loads and stores are bounds checked against the
 * flat guest RAM window; a miss calls the noreturn xlt_bad_mem helper.
 */
#include "lift.h"

#include "fp.h"

#include "decode.h"
#include "exclusive.h"
#include "p2.h"
#include "xlt_insn.h"

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"

#include <climits>
#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>

#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace llvm;

/* M1.22: optional block-entry trace (XLT_BLOCK_TRACE).  The call is emitted into the region
 * prologue only when the variable is set at translation time, so normal runs pay nothing.
 * Formats: XLT_BLOCK_TRACE=1 (all blocks), lo:hi (PC window), last:N (ring, dumped at exit
 * to XLT_BLOCK_TRACE_FILE or stderr).  Lets a run be diffed block-by-block against TCG -d exec. */
namespace
{
struct BlockTraceCfg {
    bool on = false;
    bool window = false;
    uint64_t lo = 0, hi = 0;
    size_t last_n = 0;
    std::vector<std::string> ring;
    size_t pos = 0;
    std::mutex mu;
};

BlockTraceCfg &bt_cfg()
{
    static BlockTraceCfg c;
    return c;
}

bool last_pcs_on()
{
    static const bool on = [] {
        const char *e = std::getenv("XLT_LAST_PCS");
        if (e != nullptr && e[0] != '\0')
            return true;
        /* M1.32aa: vCPU forensics dumps the last PCs, so it arms the same ring. */
        const char *f = std::getenv("XLT_VCPU_FORENSICS");
        return f != nullptr && f[0] != '\0';
    }();
    return on;
}

/* M1.27: XLT_CALL_TRACE=<link_lo>:<link_hi> — debug-only bl/blr/blraa return trace.  The
 * translate-time gate; the runtime window check lives in the engine (xlt_call_trace_arm /
 * xlt_call_trace_check), which no-ops when the knob is off. */
bool call_trace_on()
{
    static const bool on = [] {
        const char *e = std::getenv("XLT_CALL_TRACE");
        return e != nullptr && e[0] != '\0' && std::strchr(e, ':') != nullptr;
    }();
    return on;
}

/* M1.29: XLT_STORE_TRACE=<va_lo>:<va_hi> — debug-only guest store trace.  Read at translate
 * time (not cached: tests and long-lived processes may set it between runs); the runtime
 * window check lives in xlt_store_trace, which no-ops when the knob is off. */
bool store_trace_on()
{
    const char *e = std::getenv("XLT_STORE_TRACE");
    return e != nullptr && e[0] != '\0' && std::strchr(e, ':') != nullptr;
}

bool block_trace_on()
{
    static const bool on = [] {
        BlockTraceCfg &c = bt_cfg();
        const char *v = std::getenv("XLT_BLOCK_TRACE");
        if (v == nullptr || *v == '\0')
            return false;
        const std::string s(v);
        if (s == "1") {
            c.on = true;
            return true;
        }
        if (s.rfind("last:", 0) == 0) {
            c.last_n = static_cast<size_t>(std::strtoull(s.c_str() + 5, nullptr, 0));
            c.on = c.last_n > 0;
            if (c.on)
                std::atexit([] {
                    BlockTraceCfg &cc = bt_cfg();
                    std::lock_guard<std::mutex> lk(cc.mu);
                    const char *path = std::getenv("XLT_BLOCK_TRACE_FILE");
                    FILE *fp = (path != nullptr && *path != '\0') ? std::fopen(path, "w") : stderr;
                    if (fp == nullptr)
                        return;
                    for (const auto &l : cc.ring)
                        std::fwrite(l.data(), 1, l.size(), fp);
                    if (fp != stderr)
                        std::fclose(fp);
                });
            return c.on;
        }
        const size_t colon = s.find(':');
        if (colon != std::string::npos) {
            c.lo = std::strtoull(s.substr(0, colon).c_str(), nullptr, 0);
            c.hi = std::strtoull(s.substr(colon + 1).c_str(), nullptr, 0);
            c.window = true;
            c.on = true;
            return true;
        }
        return false;
    }();
    return on;
}
} // namespace

extern "C" void xlt_block_trace(uint64_t pc, uint64_t sp, uint64_t x0, uint64_t x1, uint64_t x2,
                                uint64_t x3, uint32_t nzcv)
{
    BlockTraceCfg &c = bt_cfg();
    char line[256];
    const int n = std::snprintf(line, sizeof(line),
                                "BLK pc=%016llx sp=%016llx x0=%016llx x1=%016llx x2=%016llx "
                                "x3=%016llx nzcv=%08x\n",
                                (unsigned long long)pc, (unsigned long long)sp,
                                (unsigned long long)x0, (unsigned long long)x1,
                                (unsigned long long)x2, (unsigned long long)x3, nzcv);
    if (n <= 0)
        return;
    std::lock_guard<std::mutex> lk(c.mu);
    if (c.last_n > 0) {
        if (c.ring.size() < c.last_n) {
            c.ring.emplace_back(line, static_cast<size_t>(n));
        } else {
            c.ring[c.pos] = std::string(line, static_cast<size_t>(n));
            c.pos = (c.pos + 1) % c.last_n;
        }
    } else if (!c.window || (pc >= c.lo && pc <= c.hi)) {
        std::fwrite(line, 1, static_cast<size_t>(n), stderr);
    }
}

extern "C" uint64_t xlt_host_read(uint64_t addr, uint64_t size, uint64_t pc);

namespace xlt
{
/* PACGA (FEAT_PAuth): generic-key PAC over data/modifier; defined in p2.cpp.  xlt
 * has no key state, so this models QEMU's apple-gxf configuration (pauth-noop /
 * impdef, keys zero), where pauth_computepac is qemu_xxhash64_4(data, modifier,
 * key.lo, key.hi). */
uint64_t xlt_pacga(uint64_t data, uint64_t modifier);
} // namespace xlt

namespace xlt

{
namespace
{

enum class LazyFlagKind : uint8_t {
    kNone = 0,
    kSub,   /* op_a - op_b (op_res optional) */
    kAdd,   /* op_a + op_b (op_res optional) */
    kLogic, /* op_res (C=0, V=0) */
};

struct Flags {
    Value *n = nullptr;
    Value *z = nullptr;
    Value *c = nullptr;
    Value *v = nullptr;
    bool valid = false;
    bool dirty = false;
    LazyFlagKind lazy = LazyFlagKind::kNone;
    Value *op_a = nullptr;
    Value *op_b = nullptr;
    Value *op_res = nullptr;
};

struct Region {
    LLVMContext &C;
    Module *M;
    IRBuilder<> B;
    Function *F;
    uint8_t *ram = nullptr;
    /* M1.4a: non-null when the host supplied a RAM region table: the block's region host
     * pointer is baked as an immediate (a JIT can only bind xlt_sym_ram once). */
    uint8_t *ram_host_const = nullptr;
    int ram_region_index = -1;
    uint64_t ram_region_base = 0;
    uint64_t ram_base_addr = kRamBase;
    uint64_t ram_size_addr = kRamSize;
    bool jit_mmu = false;
    bool mmu_on = false;
    bool soft_tlb = false;
    uint8_t mmu_mode = 0;
    bool has_tlb_state = false;
    uint64_t page_base = 0;
    uint64_t page_end = 0;
    uint64_t pa_page = 0;
    uint64_t cur_insn_pc = 0;
    void *tlb_table_addr = nullptr;
    uint64_t *tlb_epoch_addr = nullptr;
    uint64_t *tlb_hits_addr = nullptr;
    void *chain_state_addr = nullptr;
    Value *cpu_arg = nullptr;
    Value *sp_arg = nullptr;
    Value *x_arg[4] = {};
    Value *ram_base = nullptr;
    Value *tlb_base = nullptr;
    Value *tlb_epoch = nullptr;
    /* Current ASID << 48 for each TTBR half; the SoftTLB tag carries the half's ASID so a
     * process switch (ASID change) does not have to flush the other half. */
    Value *asid_lo = nullptr;
    Value *asid_hi = nullptr;
    /* tlb_epoch | ASID<<48 for each TTBR half; the SoftTLB gen word carries both. */
    Value *tlb_gen_lo = nullptr;
    Value *tlb_gen_hi = nullptr;
    Value *tlb_hits_ptr = nullptr;

    AllocaInst *a_x[31] = {};
    AllocaInst *a_vlo[32] = {};
    AllocaInst *a_vhi[32] = {};
    AllocaInst *a_sp = nullptr;
    AllocaInst *a_nz = nullptr;
    AllocaInst *a_slow_val = nullptr;
    AllocaInst *a_slow_val2 = nullptr;
    AllocaInst *a_loop_budget = nullptr;
    AllocaInst *a_vec_dlo = nullptr;
    AllocaInst *a_vec_dhi = nullptr;
    AllocaInst *a_vec_mbuf = nullptr;
    AllocaInst *a_vec_rbuf = nullptr;
    BasicBlock *entry_bb = nullptr;
    BasicBlock *exit_bb = nullptr;
    MDNode *likely_md = nullptr;
    MDNode *unlikely_md = nullptr;
    struct ExitEdge {
        Value *next_pc = nullptr;
        BasicBlock *from_bb = nullptr;
        bool chainable = false;
    };
    std::vector<ExitEdge> exits;

    std::map<uint64_t, BasicBlock *> bbs;
    std::set<uint64_t> done;
    std::deque<uint64_t> wl;

    Value *rv[31] = {};
    bool rvalid[31] = {};
    Value *vlo[32] = {};
    Value *vhi[32] = {};
    bool vvalid[32] = {};
    bool v_written[32] = {};
    Value *spv = nullptr;
    bool spvalid = false;
    Flags fl;

    struct StlbBbCacheEntry {
        Value *base_key = nullptr;
        Value *va_page = nullptr;
        Value *addend = nullptr;
        bool writable = false;
    };
    StlbBbCacheEntry stlb_cache[4];
    unsigned stlb_cache_next = 0;

    std::set<int> written;
    bool sp_written = false;
    bool any_flag_write = false;
    bool any_fp_op = false;
    Value *fpcr_val = nullptr;

    uint64_t *instruction_count = nullptr;
    uint64_t *page_splits = nullptr;

    Region(LLVMContext &ctx, Module *module, Function *fn) : C(ctx), M(module), B(ctx), F(fn) {}
};

Type *i64T(Region &r)
{
    return r.B.getInt64Ty();
}
Type *i32T(Region &r)
{
    return r.B.getInt32Ty();
}
Type *i8T(Region &r)
{
    return r.B.getInt8Ty();
}
Type *intT(Region &r, unsigned bits)
{
    return IntegerType::get(r.C, bits);
}
Type *ptrT(Region &r)
{
    return PointerType::getUnqual(r.C);
}
Value *c64(Region &r, uint64_t v)
{
    return r.B.getInt64(v);
}
Value *c32(Region &r, uint32_t v)
{
    return r.B.getInt32(v);
}

Value *cpuField(Region &r, unsigned off)
{
    return r.B.CreateGEP(i8T(r), r.cpu_arg, c64(r, off));
}

GlobalVariable *externSym(Region &r, const char *name, Type *ty)
{
    return cast<GlobalVariable>(r.M->getOrInsertGlobal(name, ty));
}

/* Lazy register materialization: allocate and load a guest register slot into the entry
 * block ONLY when the region actually reads or writes that register. Eliminates ~350 dead
 * entry IR instructions (64 VFP + unused GPRs) per region. */
AllocaInst *ensureX(Region &r, int i)
{
    if (r.a_x[i] != nullptr)
        return r.a_x[i];
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    AllocaInst *a = eb.CreateAlloca(i64T(r), nullptr, "a" + std::to_string(i));
    if (i < 4 && r.x_arg[i] != nullptr) {
        eb.CreateAlignedStore(r.x_arg[i], a, Align(8));
    } else {
        Value *gep = eb.CreateGEP(i8T(r), r.cpu_arg,
                                  c64(r, (unsigned)offsetof(CpuRegs, x) + (unsigned)i * 8));
        eb.CreateAlignedStore(eb.CreateAlignedLoad(i64T(r), gep, Align(8)), a, Align(8));
    }
    r.a_x[i] = a;
    return a;
}

void ensureV(Region &r, int i)
{
    if (r.a_vlo[i] != nullptr)
        return;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    const unsigned off = (unsigned)offsetof(CpuRegs, v) + (unsigned)i * sizeof(VecReg);
    r.a_vlo[i] = eb.CreateAlloca(i64T(r), nullptr, "avlo" + std::to_string(i));
    r.a_vhi[i] = eb.CreateAlloca(i64T(r), nullptr, "avhi" + std::to_string(i));
    Value *gep_lo = eb.CreateGEP(i8T(r), r.cpu_arg, c64(r, off));
    Value *gep_hi = eb.CreateGEP(i8T(r), r.cpu_arg, c64(r, off + 8));
    eb.CreateAlignedStore(eb.CreateAlignedLoad(i64T(r), gep_lo, Align(8)), r.a_vlo[i], Align(8));
    eb.CreateAlignedStore(eb.CreateAlignedLoad(i64T(r), gep_hi, Align(8)), r.a_vhi[i], Align(8));
}

AllocaInst *ensureSP(Region &r)
{
    if (r.a_sp != nullptr)
        return r.a_sp;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_sp = eb.CreateAlloca(i64T(r), nullptr, "asp");
    if (r.sp_arg != nullptr) {
        eb.CreateAlignedStore(r.sp_arg, r.a_sp, Align(8));
    } else {
        Value *gep = eb.CreateGEP(i8T(r), r.cpu_arg, c64(r, (unsigned)offsetof(CpuRegs, sp)));
        eb.CreateAlignedStore(eb.CreateAlignedLoad(i64T(r), gep, Align(8)), r.a_sp, Align(8));
    }
    return r.a_sp;
}

AllocaInst *ensureNZ(Region &r)
{
    if (r.a_nz != nullptr)
        return r.a_nz;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_nz = eb.CreateAlloca(i32T(r), nullptr, "anz");
    Value *gep = eb.CreateGEP(i8T(r), r.cpu_arg, c64(r, (unsigned)offsetof(CpuRegs, nzcv)));
    eb.CreateAlignedStore(eb.CreateAlignedLoad(i32T(r), gep, Align(4)), r.a_nz, Align(4));
    return r.a_nz;
}

AllocaInst *ensureSlowVal(Region &r)
{
    if (r.a_slow_val != nullptr)
        return r.a_slow_val;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_slow_val = eb.CreateAlloca(i64T(r), nullptr, "aslow");
    return r.a_slow_val;
}

AllocaInst *ensureSlowVal2(Region &r)
{
    if (r.a_slow_val2 != nullptr)
        return r.a_slow_val2;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_slow_val2 = eb.CreateAlloca(i64T(r), nullptr, "aslow2");
    return r.a_slow_val2;
}

AllocaInst *ensureLoopBudget(Region &r)
{
    if (r.a_loop_budget != nullptr)
        return r.a_loop_budget;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_loop_budget = eb.CreateAlloca(i32T(r), nullptr, "aloop");
    eb.CreateAlignedStore(c32(r, 4096u), r.a_loop_budget, Align(4));
    return r.a_loop_budget;
}

/* Fixed entry-block scratch slots for vector/crypto helper out-params.
 * Never call r.B.CreateAlloca inside a lifted block: inside a JIT loop,
 * non-entry allocas lower to dynamic stack growth (sub rsp) on every
 * iteration and overflow the 8 MiB host thread stack on SHA/AES loops. */
AllocaInst *ensureVecDlo(Region &r)
{
    if (r.a_vec_dlo != nullptr)
        return r.a_vec_dlo;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_vec_dlo = eb.CreateAlloca(i64T(r), nullptr, "avecdlo");
    return r.a_vec_dlo;
}

AllocaInst *ensureVecDhi(Region &r)
{
    if (r.a_vec_dhi != nullptr)
        return r.a_vec_dhi;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_vec_dhi = eb.CreateAlloca(i64T(r), nullptr, "avecdhi");
    return r.a_vec_dhi;
}

AllocaInst *ensureVecMbuf(Region &r)
{
    if (r.a_vec_mbuf != nullptr)
        return r.a_vec_mbuf;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_vec_mbuf = eb.CreateAlloca(ArrayType::get(i8T(r), 64), nullptr, "avecmbuf");
    return r.a_vec_mbuf;
}

AllocaInst *ensureVecRbuf(Region &r)
{
    if (r.a_vec_rbuf != nullptr)
        return r.a_vec_rbuf;
    IRBuilder<> eb(r.entry_bb, r.entry_bb->getTerminator()->getIterator());
    r.a_vec_rbuf = eb.CreateAlloca(ArrayType::get(i8T(r), 64), nullptr, "avecrbuf");
    return r.a_vec_rbuf;
}

BranchInst *createWeightedBr(Region &r, Value *cond, BasicBlock *tbb, BasicBlock *fbb,
                             bool likely_true)
{
    BranchInst *br = r.B.CreateCondBr(cond, tbb, fbb);
    MDNode *md = likely_true ? r.likely_md : r.unlikely_md;
    if (md != nullptr)
        br->setMetadata(LLVMContext::MD_prof, md);
    return br;
}

Value *loadX(Region &r, int i)
{
    return r.B.CreateAlignedLoad(i64T(r), ensureX(r, i), Align(8));
}
void storeX(Region &r, int i, Value *v)
{
    r.B.CreateAlignedStore(v, ensureX(r, i), Align(8));
}
Value *loadSP(Region &r)
{
    return r.B.CreateAlignedLoad(i64T(r), ensureSP(r), Align(8));
}
void storeSP(Region &r, Value *v)
{
    r.B.CreateAlignedStore(v, ensureSP(r), Align(8));
}
Value *loadNZ(Region &r)
{
    return r.B.CreateAlignedLoad(i32T(r), ensureNZ(r), Align(4));
}
void storeNZ(Region &r, Value *v)
{
    r.B.CreateAlignedStore(v, ensureNZ(r), Align(4));
}

Value *getVlo(Region &r, int i)
{
    if (!r.vvalid[i]) {
        ensureV(r, i);
        r.vlo[i] = r.B.CreateAlignedLoad(i64T(r), r.a_vlo[i], Align(8));
        r.vhi[i] = r.B.CreateAlignedLoad(i64T(r), r.a_vhi[i], Align(8));
        r.vvalid[i] = true;
    }
    return r.vlo[i];
}
Value *getVhi(Region &r, int i)
{
    (void)getVlo(r, i);
    return r.vhi[i];
}
void setVec(Region &r, int i, Value *lo, Value *hi)
{
    ensureV(r, i);
    r.vlo[i] = lo;
    r.vhi[i] = hi;
    r.vvalid[i] = true;
    r.v_written[i] = true;
    r.B.CreateAlignedStore(lo, r.a_vlo[i], Align(8));
    r.B.CreateAlignedStore(hi, r.a_vhi[i], Align(8));
}

Value *getReg(Region &r, int i)
{
    if (!r.rvalid[i]) {
        r.rv[i] = loadX(r, i);
        r.rvalid[i] = true;
    }
    return r.rv[i];
}
void setReg(Region &r, int i, Value *v)
{
    r.rv[i] = v;
    r.rvalid[i] = true;
    r.written.insert(i);
    storeX(r, i, v);
}
Value *getSPV(Region &r)
{
    if (!r.spvalid) {
        r.spv = loadSP(r);
        r.spvalid = true;
    }
    return r.spv;
}
void setSPV(Region &r, Value *v)
{
    r.spv = v;
    r.spvalid = true;
    r.sp_written = true;
    storeSP(r, v);
}

Value *trunc32(Region &r, Value *v)
{
    return r.B.CreateTrunc(v, i32T(r));
}
Value *zext32(Region &r, Value *v)
{
    return r.B.CreateZExt(v, i64T(r));
}

int gpr_index(Gpr g)
{
    int i = static_cast<int>(g);
    return i >= 0 && i <= 30 ? i : -1;
}

Value *readRegRef(Region &r, RegRef reg)
{
    if (!reg.valid())
        return c64(r, 0);
    if (reg.is_sp()) {
        Value *v = getSPV(r);
        return reg.width == 32 ? zext32(r, trunc32(r, v)) : v;
    }
    if (reg.is_zero())
        return c64(r, 0);
    int i = gpr_index(reg.gpr);
    if (i < 0)
        return c64(r, 0);
    Value *v = getReg(r, i);
    return reg.width == 32 ? zext32(r, trunc32(r, v)) : v;
}

Function *declFn(Region &r, const char *name, Type *ret, std::vector<Type *> params,
                 bool noreturn_fn = false);

void writeRegRef(Region &r, RegRef reg, Value *v)
{
    if (!reg.valid() || reg.is_zero())
        return;
    if (reg.width == 32)
        v = zext32(r, trunc32(r, v));
    if (reg.is_sp()) {
        setSPV(r, v);
        return;
    }
    int i = gpr_index(reg.gpr);
    if (i >= 0)
        setReg(r, i, v);
}

uint32_t fpPrec(uint8_t width)
{
    return width == 8 ? 1u : (width == 2 ? 2u : 0u);
}

Value *readFp(Region &r, const Operand &operand)
{
    /* vec_index 1 names the top lane of a 128-bit vector (fmov xN, vD.d[1]);
     * lane 1 always lives in the high half. */
    Value *v = operand.vec_index > 0 ? getVhi(r, operand.vec) : getVlo(r, operand.vec);
    if (operand.vec_width == 2)
        v = r.B.CreateAnd(v, c64(r, 0xffffu));
    else if (operand.vec_width == 4)
        v = r.B.CreateAnd(v, c64(r, 0xffffffffu));
    return v;
}

void emitFlushFpFlagsNow(Region &r)
{
    Function *take = declFn(r, "xlt_fp_take_flags", i32T(r), {});
    Function *emit = declFn(r, "xlt_fpsr_or", Type::getVoidTy(r.C), {i32T(r)});
    r.B.CreateCall(emit, {r.B.CreateCall(take, {})});
}

void flushFpFlags(Region &r)
{
    r.any_fp_op = true;
}

Value *getFpcr(Region &r)
{
    if (r.fpcr_val == nullptr) {
        Function *sf = declFn(r, "xlt_sysreg_read", i64T(r), {i32T(r), i64T(r)});
        r.fpcr_val = r.B.CreateTrunc(
            r.B.CreateCall(sf, {c32(r, 0xda20), c64(r, r.cur_insn_pc)}), i32T(r));
    }
    return r.fpcr_val;
}

/* Pack {lo, hi} i64 pair into a native 128-bit LLVM vector of element width eb (1,2,4,8). */
Value *packVec(Region &r, Value *lo, Value *hi, unsigned eb)
{
    auto *v2 = llvm::FixedVectorType::get(i64T(r), 2);
    Value *v = llvm::UndefValue::get(v2);
    v = r.B.CreateInsertElement(v, lo, c32(r, 0));
    v = r.B.CreateInsertElement(v, hi, c32(r, 1));
    if (eb == 8)
        return v;
    auto *vty = llvm::FixedVectorType::get(intT(r, eb * 8), 16 / eb);
    return r.B.CreateBitCast(v, vty);
}

std::pair<Value *, Value *> unpackVec(Region &r, Value *v, unsigned eb)
{
    if (eb != 8) {
        auto *v2 = llvm::FixedVectorType::get(i64T(r), 2);
        v = r.B.CreateBitCast(v, v2);
    }
    return {r.B.CreateExtractElement(v, c32(r, 0)), r.B.CreateExtractElement(v, c32(r, 1))};
}

void writeFp(Region &r, const Operand &operand, Value *value)
{
    if (operand.vec_width == 2)
        value = r.B.CreateAnd(value, c64(r, 0xffffu));
    else if (operand.vec_width == 4)
        value = r.B.CreateAnd(value, c64(r, 0xffffffffu));
    setVec(r, operand.vec, value, c64(r, 0));
}

// flags ---------------------------------------------------------------------
std::tuple<Value *, Value *, Value *, Value *> addSubFlags(Region &r, Value *a, Value *b, bool w,
                                                           bool sub, Value *precomp_res = nullptr)
{
    unsigned bits = w ? 32 : 64;
    Type *ty = intT(r, bits);
    Value *zero = ConstantInt::get(ty, 0);
    Value *at = (w && a->getType() != ty) ? trunc32(r, a) : a;
    Value *bt = (w && b->getType() != ty) ? trunc32(r, b) : b;
    Value *res = precomp_res;
    if (res == nullptr) {
        res = sub ? r.B.CreateSub(at, bt) : r.B.CreateAdd(at, bt);
    } else if (res->getType() != ty) {
        res = w ? trunc32(r, res) : res;
    }
    Value *n = r.B.CreateICmpSLT(res, zero);
    Value *z = r.B.CreateICmpEQ(res, zero);
    Value *carry = sub ? r.B.CreateICmpUGE(at, bt) : r.B.CreateICmpULT(res, at);
    Value *ovf_bits = sub ? r.B.CreateAnd(r.B.CreateXor(at, bt), r.B.CreateXor(at, res))
                          : r.B.CreateAnd(r.B.CreateXor(at, res), r.B.CreateXor(bt, res));
    Value *v = r.B.CreateICmpSLT(ovf_bits, zero);
    return {n, z, carry, v};
}

std::tuple<Value *, Value *, Value *, Value *> computeLazyFlags(Region &r, const Flags &fl)
{
    if (fl.lazy == LazyFlagKind::kSub || fl.lazy == LazyFlagKind::kAdd) {
        bool w = fl.op_a->getType()->isIntegerTy(32);
        return addSubFlags(r, fl.op_a, fl.op_b, w, fl.lazy == LazyFlagKind::kSub, fl.op_res);
    }
    /* LazyFlagKind::kLogic */
    Value *zero = ConstantInt::get(fl.op_res->getType(), 0);
    Value *n = r.B.CreateICmpSLT(fl.op_res, zero);
    Value *z = r.B.CreateICmpEQ(fl.op_res, zero);
    return {n, z, r.B.getFalse(), r.B.getFalse()};
}

Value *packNZCV(Region &r, Value *n, Value *z, Value *c, Value *v)
{
    return r.B.CreateOr(r.B.CreateOr(r.B.CreateShl(r.B.CreateZExt(n, i32T(r)), c32(r, 31)),
                                     r.B.CreateShl(r.B.CreateZExt(z, i32T(r)), c32(r, 30))),
                        r.B.CreateOr(r.B.CreateShl(r.B.CreateZExt(c, i32T(r)), c32(r, 29)),
                                     r.B.CreateShl(r.B.CreateZExt(v, i32T(r)), c32(r, 28))));
}

void ensureFlags(Region &r)
{
    if (r.fl.valid)
        return;
    if (r.fl.lazy != LazyFlagKind::kNone) {
        auto [n, z, c, v] = computeLazyFlags(r, r.fl);
        r.fl.n = n;
        r.fl.z = z;
        r.fl.c = c;
        r.fl.v = v;
        r.fl.valid = true;
        return;
    }
    Value *p = loadNZ(r);
    r.fl.n = r.B.CreateTrunc(r.B.CreateLShr(p, c32(r, 31)), r.B.getInt1Ty());
    r.fl.z = r.B.CreateTrunc(r.B.CreateLShr(p, c32(r, 30)), r.B.getInt1Ty());
    r.fl.c = r.B.CreateTrunc(r.B.CreateLShr(p, c32(r, 29)), r.B.getInt1Ty());
    r.fl.v = r.B.CreateTrunc(r.B.CreateLShr(p, c32(r, 28)), r.B.getInt1Ty());
    r.fl.valid = true;
}

void flushFlags(Region &r)
{
    if (!r.fl.dirty)
        return;
    ensureFlags(r);
    storeNZ(r, packNZCV(r, r.fl.n, r.fl.z, r.fl.c, r.fl.v));
    r.fl.dirty = false;
}

/* Non-destructive flag flush for cold exit paths (e.g. faultbb) that branch to exit_bb
 * while the main BB continues into donebb with lazy flags still active. */
void flushFlagsForExit(Region &r)
{
    if (!r.fl.dirty)
        return;
    Value *n = r.fl.n;
    Value *z = r.fl.z;
    Value *c = r.fl.c;
    Value *v = r.fl.v;
    if (!r.fl.valid) {
        std::tie(n, z, c, v) = computeLazyFlags(r, r.fl);
    }
    storeNZ(r, packNZCV(r, n, z, c, v));
}

void setFlags(Region &r, Value *n, Value *z, Value *c, Value *v)
{
    r.fl.n = n;
    r.fl.z = z;
    r.fl.c = c;
    r.fl.v = v;
    r.fl.valid = true;
    r.fl.dirty = true;
    r.fl.lazy = LazyFlagKind::kNone;
    r.fl.op_a = nullptr;
    r.fl.op_b = nullptr;
    r.fl.op_res = nullptr;
    r.any_flag_write = true;
}

void setLazyFlags(Region &r, LazyFlagKind kind, Value *op_a, Value *op_b, Value *op_res)
{
    r.fl.n = nullptr;
    r.fl.z = nullptr;
    r.fl.c = nullptr;
    r.fl.v = nullptr;
    r.fl.valid = false;
    r.fl.dirty = true;
    r.fl.lazy = kind;
    r.fl.op_a = op_a;
    r.fl.op_b = op_b;
    r.fl.op_res = op_res;
    r.any_flag_write = true;
}

Value *evalCond(Region &r, Cond cond)
{
    if (r.fl.lazy == LazyFlagKind::kSub) {
        Value *a = r.fl.op_a;
        Value *b = r.fl.op_b;
        Value *zero = ConstantInt::get(a->getType(), 0);
        switch (cond) {
        case Cond::kEq:
            return r.fl.op_res != nullptr ? r.B.CreateICmpEQ(r.fl.op_res, zero)
                                          : r.B.CreateICmpEQ(a, b);
        case Cond::kNe:
            return r.fl.op_res != nullptr ? r.B.CreateICmpNE(r.fl.op_res, zero)
                                          : r.B.CreateICmpNE(a, b);
        case Cond::kHs:
            return r.B.CreateICmpUGE(a, b);
        case Cond::kLo:
            return r.B.CreateICmpULT(a, b);
        case Cond::kMi:
            return r.B.CreateICmpSLT(r.fl.op_res != nullptr ? r.fl.op_res : r.B.CreateSub(a, b),
                                     zero);
        case Cond::kPl:
            return r.B.CreateICmpSGE(r.fl.op_res != nullptr ? r.fl.op_res : r.B.CreateSub(a, b),
                                     zero);
        case Cond::kHi:
            return r.B.CreateICmpUGT(a, b);
        case Cond::kLs:
            return r.B.CreateICmpULE(a, b);
        case Cond::kGe:
            return r.B.CreateICmpSGE(a, b);
        case Cond::kLt:
            return r.B.CreateICmpSLT(a, b);
        case Cond::kGt:
            return r.B.CreateICmpSGT(a, b);
        case Cond::kLe:
            return r.B.CreateICmpSLE(a, b);
        case Cond::kAl:
        case Cond::kNv:
            return r.B.getTrue();
        default:
            break; /* kVs/kVc fall through to ensureFlags */
        }
    } else if (r.fl.lazy == LazyFlagKind::kLogic) {
        Value *res = r.fl.op_res;
        Value *zero = ConstantInt::get(res->getType(), 0);
        switch (cond) {
        case Cond::kEq:
            return r.B.CreateICmpEQ(res, zero);
        case Cond::kNe:
            return r.B.CreateICmpNE(res, zero);
        case Cond::kHs:
        case Cond::kVs:
        case Cond::kHi:
            return r.B.getFalse();
        case Cond::kLo:
        case Cond::kVc:
        case Cond::kLs:
        case Cond::kAl:
        case Cond::kNv:
            return r.B.getTrue();
        case Cond::kMi:
        case Cond::kLt:
            return r.B.CreateICmpSLT(res, zero);
        case Cond::kPl:
        case Cond::kGe:
            return r.B.CreateICmpSGE(res, zero);
        case Cond::kGt:
            return r.B.CreateICmpSGT(res, zero);
        case Cond::kLe:
            return r.B.CreateICmpSLE(res, zero);
        default:
            return r.B.getTrue();
        }
    } else if (r.fl.lazy == LazyFlagKind::kAdd) {
        Value *a = r.fl.op_a;
        Value *b = r.fl.op_b;
        Value *res = r.fl.op_res != nullptr ? r.fl.op_res : r.B.CreateAdd(a, b);
        Value *zero = ConstantInt::get(a->getType(), 0);
        switch (cond) {
        case Cond::kEq:
            return r.B.CreateICmpEQ(res, zero);
        case Cond::kNe:
            return r.B.CreateICmpNE(res, zero);
        case Cond::kHs:
            return r.B.CreateICmpULT(res, a);
        case Cond::kLo:
            return r.B.CreateICmpUGE(res, a);
        case Cond::kMi:
            return r.B.CreateICmpSLT(res, zero);
        case Cond::kPl:
            return r.B.CreateICmpSGE(res, zero);
        case Cond::kAl:
        case Cond::kNv:
            return r.B.getTrue();
        default:
            break;
        }
    }
    ensureFlags(r);
    Value *n = r.fl.n;
    Value *z = r.fl.z;
    Value *c = r.fl.c;
    Value *v = r.fl.v;
    Value *one = r.B.getTrue();
    switch (cond) {
    case Cond::kEq:
        return z;
    case Cond::kNe:
        return r.B.CreateXor(z, one);
    case Cond::kHs:
        return c;
    case Cond::kLo:
        return r.B.CreateXor(c, one);
    case Cond::kMi:
        return n;
    case Cond::kPl:
        return r.B.CreateXor(n, one);
    case Cond::kVs:
        return v;
    case Cond::kVc:
        return r.B.CreateXor(v, one);
    case Cond::kHi:
        return r.B.CreateAnd(r.B.CreateXor(z, one), c);
    case Cond::kLs:
        return r.B.CreateOr(r.B.CreateXor(c, one), z);
    case Cond::kGe:
        return r.B.CreateXor(r.B.CreateXor(n, v), one);
    case Cond::kLt:
        return r.B.CreateXor(n, v);
    case Cond::kGt:
        return r.B.CreateAnd(r.B.CreateXor(z, one), r.B.CreateXor(r.B.CreateXor(n, v), one));
    case Cond::kLe:
        return r.B.CreateOr(z, r.B.CreateXor(n, v));
    default:
        return one;
    }
}

Value *carryIn(Region &r, Type *ty)
{
    ensureFlags(r);
    return r.B.CreateZExt(r.fl.c, ty);
}

std::tuple<Value *, Value *, Value *, Value *, Value *> adcFlags(Region &r, Value *a, Value *b,
                                                                 bool w)
{
    unsigned bits = w ? 32 : 64;
    Type *ty = intT(r, bits);
    Value *zero = ConstantInt::get(ty, 0);
    Value *at = (w && a->getType() != ty) ? trunc32(r, a) : a;
    Value *bt = (w && b->getType() != ty) ? trunc32(r, b) : b;
    Value *ci = carryIn(r, ty);
    Value *sum1 = r.B.CreateAdd(at, bt);
    Value *c1 = r.B.CreateICmpULT(sum1, at);
    Value *res = r.B.CreateAdd(sum1, ci);
    Value *c2 = r.B.CreateICmpULT(res, sum1);
    Value *carry = r.B.CreateOr(c1, c2);
    Value *n = r.B.CreateICmpSLT(res, zero);
    Value *z = r.B.CreateICmpEQ(res, zero);
    Value *ovf = r.B.CreateAnd(r.B.CreateXor(at, res), r.B.CreateXor(bt, res));
    Value *v = r.B.CreateICmpSLT(ovf, zero);
    return {res, n, z, carry, v};
}

std::tuple<Value *, Value *, Value *, Value *, Value *> sbcFlags(Region &r, Value *a, Value *b,
                                                                 bool w)
{
    unsigned bits = w ? 32 : 64;
    Type *ty = intT(r, bits);
    Value *zero = ConstantInt::get(ty, 0);
    Value *at = (w && a->getType() != ty) ? trunc32(r, a) : a;
    Value *bt = (w && b->getType() != ty) ? trunc32(r, b) : b;
    Value *ci = carryIn(r, ty);
    Value *nb = r.B.CreateNot(bt);
    Value *sum1 = r.B.CreateAdd(at, nb);
    Value *c1 = r.B.CreateICmpULT(sum1, at);
    Value *res = r.B.CreateAdd(sum1, ci);
    Value *c2 = r.B.CreateICmpULT(res, sum1);
    Value *carry = r.B.CreateOr(c1, c2);
    Value *n = r.B.CreateICmpSLT(res, zero);
    Value *z = r.B.CreateICmpEQ(res, zero);
    Value *ovf = r.B.CreateAnd(r.B.CreateXor(at, res), r.B.CreateXor(nb, res));
    Value *v = r.B.CreateICmpSLT(ovf, zero);
    return {res, n, z, carry, v};
}

// operand helpers -----------------------------------------------------------
Value *applyExt(Region &r, Value *v, ExtendType e)
{
    switch (e) {
    case ExtendType::kUxtb:
        return r.B.CreateZExt(r.B.CreateTrunc(v, intT(r, 8)), i64T(r));
    case ExtendType::kUxth:
        return r.B.CreateZExt(r.B.CreateTrunc(v, intT(r, 16)), i64T(r));
    case ExtendType::kUxtw:
        return zext32(r, trunc32(r, v));
    case ExtendType::kSxtb:
        return r.B.CreateSExt(r.B.CreateTrunc(v, intT(r, 8)), i64T(r));
    case ExtendType::kSxth:
        return r.B.CreateSExt(r.B.CreateTrunc(v, intT(r, 16)), i64T(r));
    case ExtendType::kSxtw:
        return r.B.CreateSExt(trunc32(r, v), i64T(r));
    default:
        return v;
    }
}

Value *shiftValue(Region &r, Value *v, ShiftType type, unsigned amt, bool w)
{
    if (amt == 0)
        return v;
    if (w) {
        Value *t = trunc32(r, v);
        Value *a = c32(r, amt);
        Value *res;
        switch (type) {
        case ShiftType::kLsl:
            res = r.B.CreateShl(t, a);
            break;
        case ShiftType::kLsr:
            res = r.B.CreateLShr(t, a);
            break;
        case ShiftType::kAsr:
            res = r.B.CreateAShr(t, a);
            break;
        case ShiftType::kRor: {
            Function *fn = Intrinsic::getDeclaration(r.M, Intrinsic::fshr, {i32T(r)});
            res = r.B.CreateCall(fn, {t, t, a});
            break;
        }
        default:
            res = t;
            break;
        }
        return zext32(r, res);
    }
    Value *a = c64(r, amt);
    switch (type) {
    case ShiftType::kLsl:
        return r.B.CreateShl(v, a);
    case ShiftType::kLsr:
        return r.B.CreateLShr(v, a);
    case ShiftType::kAsr:
        return r.B.CreateAShr(v, a);
    case ShiftType::kRor: {
        Function *fn = Intrinsic::getDeclaration(r.M, Intrinsic::fshr, {i64T(r)});
        return r.B.CreateCall(fn, {v, v, a});
    }
    default:
        return v;
    }
}

uint64_t immEff(const Operand &o)
{
    uint64_t v = o.imm;
    unsigned sh = o.shift_amount;
    if (sh == 0)
        return v;
    switch (o.shift) {
    case ShiftType::kLsl:
        return v << sh;
    case ShiftType::kLsr:
        return v >> sh;
    case ShiftType::kAsr:
        return (uint64_t)((int64_t)v >> sh);
    default:
        return v;
    }
}

Value *opValue(Region &r, const Operand &o, bool w)
{
    if (o.kind == OperandKind::kImm) {
        uint64_t v = immEff(o);
        if (w)
            v = (uint32_t)v;
        return c64(r, v);
    }
    if (o.kind == OperandKind::kReg) {
        Value *v = readRegRef(r, o.reg);
        if (o.extend != ExtendType::kNone) {
            v = applyExt(r, v, o.extend);
            if (o.extend_amount)
                v = shiftValue(r, v, ShiftType::kLsl, o.extend_amount, w);
        } else if (o.shift != ShiftType::kNone) {
            v = shiftValue(r, v, o.shift, o.shift_amount, w);
        }
        return v;
    }
    return c64(r, 0);
}

// memory ---------------------------------------------------------------------
Function *declFn(Region &r, const char *name, Type *ret, std::vector<Type *> params,
                 bool noreturn_fn)
{
    if (Function *f = r.M->getFunction(name))
        return f;
    FunctionType *ft = FunctionType::get(ret, params, false);
    Function *f = Function::Create(ft, Function::ExternalLinkage, name, r.M);
    if (noreturn_fn)
        f->addFnAttr(Attribute::NoReturn);
    return f;
}

void emitExit(Region &r, Value *next_pc, bool chainable = false);

void clearStlbCache(Region &r)
{
    for (auto &e : r.stlb_cache)
        e = Region::StlbBbCacheEntry{};
    r.stlb_cache_next = 0;
}

Region::StlbBbCacheEntry *findStlbCache(Region &r, Value *base_key, bool need_write)
{
    if (base_key == nullptr)
        return nullptr;
    for (auto &e : r.stlb_cache) {
        if (e.base_key == base_key && (!need_write || e.writable))
            return &e;
    }
    return nullptr;
}

void putStlbCache(Region &r, Value *base_key, Value *va_page, Value *addend, bool writable)
{
    if (base_key == nullptr)
        return;
    for (auto &e : r.stlb_cache) {
        if (e.base_key == base_key) {
            e.va_page = va_page;
            e.addend = addend;
            e.writable = writable;
            return;
        }
    }
    Region::StlbBbCacheEntry &slot = r.stlb_cache[r.stlb_cache_next++ & 3u];
    slot.base_key = base_key;
    slot.va_page = va_page;
    slot.addend = addend;
    slot.writable = writable;
}

Value *buildCmpTag(Region &r, Value *addr, unsigned span_bytes, Value **out_va_page = nullptr)
{
    Value *va_page = r.B.CreateAnd(addr, c64(r, ~0xfffULL));
    if (out_va_page != nullptr)
        *out_va_page = va_page;
    if (span_bytes <= 1)
        return va_page;
    Value *off = r.B.CreateAnd(addr, c64(r, 0xfffULL));
    Value *cross = r.B.CreateLShr(r.B.CreateAdd(off, c64(r, span_bytes - 1)), c64(r, 12));
    return r.B.CreateOr(va_page, cross);
}

/* Expected SoftTLB gen word: tlb_epoch (bits 47:0, per-vCPU namespace) ORed with the ASID of
 * the TTBR half that owns the VA, in bits 63:48.  Keeping the ASID out of the tag lets the
 * tag be the full canonical 4 KiB page VA, so non-canonical addresses miss by construction
 * and the probe needs no shift/mask/ASID chain. */
Value *expectedTlbGen(Region &r, Value *addr)
{
    if (r.tlb_gen_lo == nullptr || r.tlb_gen_hi == nullptr)
        return r.tlb_epoch;
    Value *is_hi = r.B.CreateICmpNE(r.B.CreateAnd(addr, c64(r, 1ULL << 55)), c64(r, 0));
    return r.B.CreateSelect(is_hi, r.tlb_gen_hi, r.tlb_gen_lo);
}

/* Build the SoftTLB tag a probe must compare against: the full 64-bit canonical page VA
 * (bits above 47 are sign extension, so tagged/non-canonical pointers never match an entry). */
Value *softTlbCmpTag(Region &r, Value *addr, unsigned span_bytes, Value **out_va_page = nullptr)
{
    return buildCmpTag(r, addr, span_bytes, out_va_page);
}

/* Check whether a store to [addr, addr + span_bytes) touches any 128-byte granule offset
 * currently watched by an armed ExclusiveMonitor across any vCPU.  Returns i64 0 (fast path)
 * or 1 (slow-path invalidation).  Only the exact granule bit(s) count: without the &1 the
 * shift result is nonzero whenever *any* higher-indexed granule is armed, which made nearly
 * every store take the slow path while a single monitor was armed (multithreaded userland
 * mutex/atomic code keeps monitors armed constantly). */
Value *emitExclLineHit(Region &r, Value *addr, unsigned span_bytes)
{
    GlobalVariable *mask_gv = externSym(r, "xlt_excl_line_mask", i64T(r));
    auto *mask = r.B.CreateAlignedLoad(i64T(r), mask_gv, Align(8));
    mask->setOrdering(AtomicOrdering::Acquire);
    Value *g0 = r.B.CreateAnd(r.B.CreateLShr(addr, c64(r, 7)), c64(r, 31));
    Value *hit = r.B.CreateAnd(r.B.CreateLShr(mask, g0), c64(r, 1));
    if (span_bytes > 1u) {
        Value *end = r.B.CreateAdd(addr, c64(r, span_bytes - 1u));
        Value *g1 = r.B.CreateAnd(r.B.CreateLShr(end, c64(r, 7)), c64(r, 31));
        hit = r.B.CreateOr(hit, r.B.CreateAnd(r.B.CreateLShr(mask, g1), c64(r, 1)));
    }
    return hit;
}

/* Build a single-branch SoftTLB miss test: (tag ^ cmp_tag) | (gen ^ tlb_epoch) [| excl] == 0.
 * Returns (hit_i1, entry_ptr, va_page). */
std::tuple<Value *, Value *, Value *> emitSoftTlbProbe(Region &r, Value *addr, unsigned span_bytes,
                                                       bool is_write, bool notify_exclusive,
                                                       Value **out_tag = nullptr)
{
    /* idx * sizeof(JitTlbEntry) == ((addr >> 12) & kSoftTlbMask) << 5 */
    Value *byte_off = r.B.CreateAnd(r.B.CreateLShr(addr, c64(r, 7)), c64(r, kSoftTlbMask << 5));
    Value *ent = r.B.CreateGEP(i8T(r), r.tlb_base, byte_off);
    Value *tag_p = is_write ? r.B.CreateGEP(i8T(r), ent, c64(r, offsetof(JitTlbEntry, tag_w))) : ent;
    auto *tag = r.B.CreateAlignedLoad(i64T(r), tag_p, Align(8));
    tag->setOrdering(AtomicOrdering::Acquire);
    Value *gen_p = r.B.CreateGEP(i8T(r), ent, c64(r, offsetof(JitTlbEntry, gen)));
    Value *gen = r.B.CreateAlignedLoad(i64T(r), gen_p, Align(8));
    Value *va_page = nullptr;
    Value *cmp_tag = softTlbCmpTag(r, addr, span_bytes, nullptr);
    if (out_tag != nullptr)
        *out_tag = cmp_tag;
    Value *diff =
        r.B.CreateOr(r.B.CreateXor(tag, cmp_tag), r.B.CreateXor(gen, expectedTlbGen(r, addr)));
    if (is_write && notify_exclusive)
        diff = r.B.CreateOr(diff, emitExclLineHit(r, addr, span_bytes));
    return {r.B.CreateICmpEQ(diff, c64(r, 0)), ent, va_page};
}

Value *emitLoad(Region &r, Value *addr, unsigned size, Value *base_key = nullptr)
{
    if (r.mmu_on) {
        AllocaInst *slow_slot = ensureSlowVal(r);
        if (r.soft_tlb && r.tlb_base != nullptr && r.tlb_epoch != nullptr) {
            Region::StlbBbCacheEntry *cached = findStlbCache(r, base_key, false);
            Value *hit = nullptr;
            Value *ent = nullptr;
            Value *va_page = nullptr;
            Value *cmp_tag = nullptr;
            if (cached != nullptr) {
                /* P3.5 intra-BB SoftTLB probe dedup: verify same 4 KiB page + no cross-page
                 * and reuse the already-validated host addend without touching JitTlbEntry. */
                cmp_tag = softTlbCmpTag(r, addr, size);
                Value *diff = r.B.CreateXor(cmp_tag, cached->va_page);
                hit = r.B.CreateICmpEQ(diff, c64(r, 0));
            } else {
                std::tie(hit, ent, va_page) =
                    emitSoftTlbProbe(r, addr, size, false, false, &cmp_tag);
            }
            BasicBlock *fastbb = BasicBlock::Create(r.C, "tlb.fast", r.F);
            BasicBlock *slowbb = BasicBlock::Create(r.C, "tlb.slow", r.F);
            BasicBlock *faultbb = BasicBlock::Create(r.C, "m.fault", r.F);
            BasicBlock *mergebb = BasicBlock::Create(r.C, "m.merge", r.F);
            createWeightedBr(r, hit, fastbb, slowbb, true);

            r.B.SetInsertPoint(fastbb);
            if (r.tlb_hits_ptr != nullptr) {
                Value *hc = r.B.CreateAlignedLoad(i64T(r), r.tlb_hits_ptr, Align(8));
                r.B.CreateAlignedStore(r.B.CreateAdd(hc, c64(r, 1)), r.tlb_hits_ptr, Align(8));
            }
            Value *addend = nullptr;
            if (cached != nullptr) {
                addend = cached->addend;
            } else {
                Value *add_p = r.B.CreateGEP(i8T(r), ent, c64(r, offsetof(JitTlbEntry, addend)));
                addend = r.B.CreateAlignedLoad(i64T(r), add_p, Align(8));
            }
            Value *hp = r.B.CreateIntToPtr(r.B.CreateAdd(addr, addend), ptrT(r));
            Value *fast_val = r.B.CreateAlignedLoad(intT(r, size * 8), hp, Align(1));
            r.B.CreateBr(mergebb);

            r.B.SetInsertPoint(slowbb);
            Function *slow = declFn(r, "xlt_mmu_slow_ld", i32T(r),
                                    {i64T(r), i32T(r), i64T(r), ptrT(r)});
            Value *faulted =
                r.B.CreateCall(slow, {addr, c32(r, size), c64(r, r.cur_insn_pc), slow_slot});
            Value *raw = r.B.CreateAlignedLoad(i64T(r), slow_slot, Align(8));
            Value *slow_val = size == 8 ? raw : r.B.CreateTrunc(raw, intT(r, size * 8));
            createWeightedBr(r, r.B.CreateICmpNE(faulted, c32(r, 0)), faultbb, mergebb, false);

            r.B.SetInsertPoint(faultbb);
            emitExit(r, c64(r, r.cur_insn_pc));

            r.B.SetInsertPoint(mergebb);
            PHINode *phi = r.B.CreatePHI(intT(r, size * 8), 2);
            phi->addIncoming(fast_val, fastbb);
            phi->addIncoming(slow_val, slowbb);
            if (cached == nullptr && base_key != nullptr) {
                PHINode *c_page = r.B.CreatePHI(i64T(r), 2, "stlb.pg");
                c_page->addIncoming(cmp_tag, fastbb);
                c_page->addIncoming(c64(r, kSoftTlbInvalid), slowbb);
                PHINode *c_add = r.B.CreatePHI(i64T(r), 2, "stlb.add");
                c_add->addIncoming(addend, fastbb);
                c_add->addIncoming(c64(r, 0), slowbb);
                putStlbCache(r, base_key, c_page, c_add, false);
            }
            return phi;
        }
        Function *slow = declFn(r, "xlt_mmu_slow_ld", i32T(r),
                                {i64T(r), i32T(r), i64T(r), ptrT(r)});
        Value *faulted =
            r.B.CreateCall(slow, {addr, c32(r, size), c64(r, r.cur_insn_pc), slow_slot});
        Value *is_fault = r.B.CreateICmpNE(faulted, c32(r, 0));
        BasicBlock *faultbb = BasicBlock::Create(r.C, "m.fault", r.F);
        BasicBlock *okbb = BasicBlock::Create(r.C, "m.ok", r.F);
        createWeightedBr(r, is_fault, faultbb, okbb, false);
        r.B.SetInsertPoint(faultbb);
        emitExit(r, c64(r, r.cur_insn_pc));
        r.B.SetInsertPoint(okbb);
        Value *raw = r.B.CreateAlignedLoad(i64T(r), slow_slot, Align(8));
        return size == 8 ? raw : r.B.CreateTrunc(raw, intT(r, size * 8));
    }
    Value *off = r.B.CreateSub(addr, c64(r, r.ram_base_addr));
    Value *ok = r.B.CreateICmpULE(off, c64(r, r.ram_size_addr - size));
    BasicBlock *okbb = BasicBlock::Create(r.C, "m.ok", r.F);
    BasicBlock *mmiobb = BasicBlock::Create(r.C, "m.mmio", r.F);
    BasicBlock *mergebb = BasicBlock::Create(r.C, "m.merge", r.F);
    createWeightedBr(r, ok, okbb, mmiobb, true);
    r.B.SetInsertPoint(okbb);
    Value *p = r.B.CreateGEP(i8T(r), r.ram_base, off);
    Value *direct = r.B.CreateAlignedLoad(intT(r, size * 8), p, Align(1));
    r.B.CreateBr(mergebb);
    r.B.SetInsertPoint(mmiobb);
    Function *host = declFn(r, "xlt_host_read", i64T(r), {i64T(r), i64T(r), i64T(r)});
    Value *mmio = r.B.CreateCall(host, {addr, c64(r, size), c64(r, r.cur_insn_pc)});
    mmio = r.B.CreateTrunc(mmio, intT(r, size * 8));
    /* A host trampoline only services the machine's device windows; anything else records a
     * guest data abort, and the block must exit so the dispatcher can take the exception. */
    BasicBlock *fbb = BasicBlock::Create(r.C, "m.fault", r.F);
    BasicBlock *contbb = BasicBlock::Create(r.C, "m.mmiocont", r.F);
    Function *faulted = declFn(r, "xlt_flat_faulted", i32T(r), {});
    Value *fault = r.B.CreateCall(faulted, {});
    createWeightedBr(r, r.B.CreateICmpNE(fault, c32(r, 0)), fbb, contbb, false);
    r.B.SetInsertPoint(fbb);
    emitExit(r, c64(r, r.cur_insn_pc));
    r.B.SetInsertPoint(contbb);
    r.B.CreateBr(mergebb);
    r.B.SetInsertPoint(mergebb);
    PHINode *phi = r.B.CreatePHI(intT(r, size * 8), 2);
    phi->addIncoming(direct, okbb);
    phi->addIncoming(mmio, contbb);
    return phi;
}

void emitStore(Region &r, Value *addr, Value *val, unsigned size, bool notify_exclusive = true,
               Value *base_key = nullptr)
{
    if (store_trace_on()) {
        Function *tr = declFn(r, "xlt_store_trace", r.B.getVoidTy(),
                              {i64T(r), i64T(r), i64T(r), i64T(r)});
        r.B.CreateCall(tr, {c64(r, r.cur_insn_pc), addr, c64(r, size), val});
    }
    if (r.mmu_on) {
        if (r.soft_tlb && r.tlb_base != nullptr && r.tlb_epoch != nullptr) {
            Region::StlbBbCacheEntry *cached =
                notify_exclusive ? findStlbCache(r, base_key, true) : nullptr;
            Value *hit = nullptr;
            Value *ent = nullptr;
            Value *va_page = nullptr;
            Value *cmp_tag = nullptr;
            if (cached != nullptr) {
                cmp_tag = softTlbCmpTag(r, addr, size);
                Value *diff = r.B.CreateXor(cmp_tag, cached->va_page);
                if (notify_exclusive)
                    diff = r.B.CreateOr(diff, emitExclLineHit(r, addr, size));
                hit = r.B.CreateICmpEQ(diff, c64(r, 0));
            } else {
                std::tie(hit, ent, va_page) =
                    emitSoftTlbProbe(r, addr, size, true, notify_exclusive, &cmp_tag);
            }
            BasicBlock *fastbb = BasicBlock::Create(r.C, "tlb.fast", r.F);
            BasicBlock *slowbb = BasicBlock::Create(r.C, "tlb.slow", r.F);
            BasicBlock *faultbb = BasicBlock::Create(r.C, "m.fault", r.F);
            BasicBlock *donebb = BasicBlock::Create(r.C, "m.done", r.F);
            createWeightedBr(r, hit, fastbb, slowbb, true);

            r.B.SetInsertPoint(fastbb);
            if (r.tlb_hits_ptr != nullptr) {
                Value *hc = r.B.CreateAlignedLoad(i64T(r), r.tlb_hits_ptr, Align(8));
                r.B.CreateAlignedStore(r.B.CreateAdd(hc, c64(r, 1)), r.tlb_hits_ptr, Align(8));
            }
            Value *addend = nullptr;
            if (cached != nullptr) {
                addend = cached->addend;
            } else {
                Value *add_p = r.B.CreateGEP(i8T(r), ent, c64(r, offsetof(JitTlbEntry, addend)));
                addend = r.B.CreateAlignedLoad(i64T(r), add_p, Align(8));
            }
            Value *hp = r.B.CreateIntToPtr(r.B.CreateAdd(addr, addend), ptrT(r));
            Value *v = size == 8 ? val : r.B.CreateTrunc(val, intT(r, size * 8));
            r.B.CreateAlignedStore(v, hp, Align(1));
            r.B.CreateBr(donebb);

            r.B.SetInsertPoint(slowbb);
            Function *slow = declFn(r, "xlt_mmu_slow_st", i32T(r),
                                    {i64T(r), i64T(r), i32T(r), i64T(r)});
            Value *faulted = r.B.CreateCall(slow, {addr, val, c32(r, size), c64(r, r.cur_insn_pc)});
            createWeightedBr(r, r.B.CreateICmpNE(faulted, c32(r, 0)), faultbb, donebb, false);

            r.B.SetInsertPoint(faultbb);
            emitExit(r, c64(r, r.cur_insn_pc));

            r.B.SetInsertPoint(donebb);
            if (cached == nullptr && base_key != nullptr && notify_exclusive) {
                PHINode *c_page = r.B.CreatePHI(i64T(r), 2, "stlb.pg");
                c_page->addIncoming(cmp_tag, fastbb);
                c_page->addIncoming(c64(r, kSoftTlbInvalid), slowbb);
                PHINode *c_add = r.B.CreatePHI(i64T(r), 2, "stlb.add");
                c_add->addIncoming(addend, fastbb);
                c_add->addIncoming(c64(r, 0), slowbb);
                putStlbCache(r, base_key, c_page, c_add, true);
            }
            return;
        }
        (void)notify_exclusive;
        Function *slow = declFn(r, "xlt_mmu_slow_st", i32T(r),
                                {i64T(r), i64T(r), i32T(r), i64T(r)});
        Value *faulted = r.B.CreateCall(slow, {addr, val, c32(r, size), c64(r, r.cur_insn_pc)});
        Value *is_fault = r.B.CreateICmpNE(faulted, c32(r, 0));
        BasicBlock *faultbb = BasicBlock::Create(r.C, "m.fault", r.F);
        BasicBlock *okbb = BasicBlock::Create(r.C, "m.ok", r.F);
        createWeightedBr(r, is_fault, faultbb, okbb, false);
        r.B.SetInsertPoint(faultbb);
        emitExit(r, c64(r, r.cur_insn_pc));
        r.B.SetInsertPoint(okbb);
        return;
    }
    if (notify_exclusive) {
        GlobalVariable *active = externSym(r, "xlt_excl_active", i32T(r));
        Value *armed = r.B.CreateAlignedLoad(i32T(r), active, Align(4));
        Value *need = r.B.CreateICmpNE(armed, c32(r, 0));
        BasicBlock *invbb = BasicBlock::Create(r.C, "x.inv", r.F);
        BasicBlock *contbb = BasicBlock::Create(r.C, "x.cont", r.F);
        createWeightedBr(r, need, invbb, contbb, false);
        r.B.SetInsertPoint(invbb);
        Function *inv = declFn(r, "xlt_excl_invalidate", r.B.getVoidTy(), {i64T(r), i64T(r)});
        r.B.CreateCall(inv, {addr, c64(r, size)});
        r.B.CreateBr(contbb);
        r.B.SetInsertPoint(contbb);
    }
    Value *off = r.B.CreateSub(addr, c64(r, r.ram_base_addr));
    Value *ok = r.B.CreateICmpULE(off, c64(r, r.ram_size_addr - size));
    BasicBlock *okbb = BasicBlock::Create(r.C, "m.ok", r.F);
    BasicBlock *mmiobb = BasicBlock::Create(r.C, "m.mmio", r.F);
    BasicBlock *donebb = BasicBlock::Create(r.C, "m.done", r.F);
    createWeightedBr(r, ok, okbb, mmiobb, true);
    r.B.SetInsertPoint(okbb);
    Value *p = r.B.CreateGEP(i8T(r), r.ram_base, off);
    Value *v = size == 8 ? val : r.B.CreateTrunc(val, intT(r, size * 8));
    r.B.CreateAlignedStore(v, p, Align(1));
    r.B.CreateBr(donebb);
    r.B.SetInsertPoint(mmiobb);
    Function *host = declFn(r, "xlt_host_write", i64T(r), {i64T(r), i64T(r), i64T(r), i64T(r)});
    r.B.CreateCall(host, {addr, val, c64(r, size), c64(r, r.cur_insn_pc)});
    BasicBlock *fbb = BasicBlock::Create(r.C, "m.fault", r.F);
    BasicBlock *contbb = BasicBlock::Create(r.C, "m.mmiocont", r.F);
    Function *faulted = declFn(r, "xlt_flat_faulted", i32T(r), {});
    Value *fault = r.B.CreateCall(faulted, {});
    createWeightedBr(r, r.B.CreateICmpNE(fault, c32(r, 0)), fbb, contbb, false);
    r.B.SetInsertPoint(fbb);
    emitExit(r, c64(r, r.cur_insn_pc));
    r.B.SetInsertPoint(contbb);
    r.B.CreateBr(donebb);
    r.B.SetInsertPoint(donebb);
}

/* Coalesced single-SoftTLB-probe paired load (LDP/LDPSW/LDR Q) with intra-BB probe dedup. */
std::pair<Value *, Value *> emitLoadPair(Region &r, Value *addr, unsigned size,
                                         Value *base_key = nullptr)
{
    if (r.mmu_on && r.soft_tlb && r.tlb_base != nullptr && r.tlb_epoch != nullptr) {
        AllocaInst *s0 = ensureSlowVal(r);
        AllocaInst *s1 = ensureSlowVal2(r);
        Region::StlbBbCacheEntry *cached = findStlbCache(r, base_key, false);
        Value *hit = nullptr;
        Value *ent = nullptr;
        Value *va_page = nullptr;
        Value *cmp_tag = nullptr;
        if (cached != nullptr) {
            cmp_tag = softTlbCmpTag(r, addr, size * 2);
            Value *diff = r.B.CreateXor(cmp_tag, cached->va_page);
            hit = r.B.CreateICmpEQ(diff, c64(r, 0));
        } else {
            std::tie(hit, ent, va_page) =
                emitSoftTlbProbe(r, addr, size * 2, false, false, &cmp_tag);
        }
        BasicBlock *fastbb = BasicBlock::Create(r.C, "tlbp.fast", r.F);
        BasicBlock *slowbb = BasicBlock::Create(r.C, "tlbp.slow", r.F);
        BasicBlock *slow2bb = BasicBlock::Create(r.C, "tlbp.slow2", r.F);
        BasicBlock *faultbb = BasicBlock::Create(r.C, "mp.fault", r.F);
        BasicBlock *mergebb = BasicBlock::Create(r.C, "mp.merge", r.F);
        createWeightedBr(r, hit, fastbb, slowbb, true);

        r.B.SetInsertPoint(fastbb);
        if (r.tlb_hits_ptr != nullptr) {
            Value *hc = r.B.CreateAlignedLoad(i64T(r), r.tlb_hits_ptr, Align(8));
            r.B.CreateAlignedStore(r.B.CreateAdd(hc, c64(r, 2)), r.tlb_hits_ptr, Align(8));
        }
        Value *addend = nullptr;
        if (cached != nullptr) {
            addend = cached->addend;
        } else {
            Value *add_p = r.B.CreateGEP(i8T(r), ent, c64(r, offsetof(JitTlbEntry, addend)));
            addend = r.B.CreateAlignedLoad(i64T(r), add_p, Align(8));
        }
        Value *hp0 = r.B.CreateIntToPtr(r.B.CreateAdd(addr, addend), ptrT(r));
        Value *hp1 = r.B.CreateGEP(i8T(r), hp0, c64(r, size));
        Type *ty = intT(r, size * 8);
        Value *fv0 = r.B.CreateAlignedLoad(ty, hp0, Align(1));
        Value *fv1 = r.B.CreateAlignedLoad(ty, hp1, Align(1));
        r.B.CreateBr(mergebb);

        r.B.SetInsertPoint(slowbb);
        Function *slow = declFn(r, "xlt_mmu_slow_ld", i32T(r),
                                {i64T(r), i32T(r), i64T(r), ptrT(r)});
        Value *f0 = r.B.CreateCall(slow, {addr, c32(r, size), c64(r, r.cur_insn_pc), s0});
        createWeightedBr(r, r.B.CreateICmpNE(f0, c32(r, 0)), faultbb, slow2bb, false);

        r.B.SetInsertPoint(slow2bb);
        Value *addr2 = r.B.CreateAdd(addr, c64(r, size));
        Value *f1 = r.B.CreateCall(slow, {addr2, c32(r, size), c64(r, r.cur_insn_pc), s1});
        Value *r0 = r.B.CreateAlignedLoad(i64T(r), s0, Align(8));
        Value *r1 = r.B.CreateAlignedLoad(i64T(r), s1, Align(8));
        Value *sv0 = size == 8 ? r0 : r.B.CreateTrunc(r0, ty);
        Value *sv1 = size == 8 ? r1 : r.B.CreateTrunc(r1, ty);
        createWeightedBr(r, r.B.CreateICmpNE(f1, c32(r, 0)), faultbb, mergebb, false);

        r.B.SetInsertPoint(faultbb);
        emitExit(r, c64(r, r.cur_insn_pc));

        r.B.SetInsertPoint(mergebb);
        PHINode *p0 = r.B.CreatePHI(ty, 2);
        p0->addIncoming(fv0, fastbb);
        p0->addIncoming(sv0, slow2bb);
        PHINode *p1 = r.B.CreatePHI(ty, 2);
        p1->addIncoming(fv1, fastbb);
        p1->addIncoming(sv1, slow2bb);
        if (cached == nullptr && base_key != nullptr) {
            PHINode *c_page = r.B.CreatePHI(i64T(r), 2, "stlb.pg");
            c_page->addIncoming(cmp_tag, fastbb);
            c_page->addIncoming(c64(r, kSoftTlbInvalid), slow2bb);
            PHINode *c_add = r.B.CreatePHI(i64T(r), 2, "stlb.add");
            c_add->addIncoming(addend, fastbb);
            c_add->addIncoming(c64(r, 0), slow2bb);
            putStlbCache(r, base_key, c_page, c_add, false);
        }
        return {p0, p1};
    }
    Value *v0 = emitLoad(r, addr, size);
    Value *v1 = emitLoad(r, r.B.CreateAdd(addr, c64(r, size)), size);
    return {v0, v1};
}

/* Coalesced single-SoftTLB-probe paired store (STP/STR Q) with intra-BB probe dedup. */
void emitStorePair(Region &r, Value *addr, Value *v0, Value *v1, unsigned size,
                   Value *base_key = nullptr)
{
    if (r.mmu_on && r.soft_tlb && r.tlb_base != nullptr && r.tlb_epoch != nullptr) {
        if (store_trace_on()) {
            Function *tr = declFn(r, "xlt_store_trace", r.B.getVoidTy(),
                                  {i64T(r), i64T(r), i64T(r), i64T(r)});
            r.B.CreateCall(tr, {c64(r, r.cur_insn_pc), addr, c64(r, size), v0});
            r.B.CreateCall(tr, {c64(r, r.cur_insn_pc), r.B.CreateAdd(addr, c64(r, size)),
                                c64(r, size), v1});
        }
        Region::StlbBbCacheEntry *cached = findStlbCache(r, base_key, true);
        Value *hit = nullptr;
        Value *ent = nullptr;
        Value *va_page = nullptr;
        Value *cmp_tag = nullptr;
        if (cached != nullptr) {
            cmp_tag = softTlbCmpTag(r, addr, size * 2);
            Value *diff = r.B.CreateXor(cmp_tag, cached->va_page);
            diff = r.B.CreateOr(diff, emitExclLineHit(r, addr, size * 2));
            hit = r.B.CreateICmpEQ(diff, c64(r, 0));
        } else {
            std::tie(hit, ent, va_page) =
                emitSoftTlbProbe(r, addr, size * 2, true, true, &cmp_tag);
        }
        BasicBlock *fastbb = BasicBlock::Create(r.C, "tlbp.fast", r.F);
        BasicBlock *slowbb = BasicBlock::Create(r.C, "tlbp.slow", r.F);
        BasicBlock *slow2bb = BasicBlock::Create(r.C, "tlbp.slow2", r.F);
        BasicBlock *faultbb = BasicBlock::Create(r.C, "mp.fault", r.F);
        BasicBlock *donebb = BasicBlock::Create(r.C, "mp.done", r.F);
        createWeightedBr(r, hit, fastbb, slowbb, true);

        r.B.SetInsertPoint(fastbb);
        if (r.tlb_hits_ptr != nullptr) {
            Value *hc = r.B.CreateAlignedLoad(i64T(r), r.tlb_hits_ptr, Align(8));
            r.B.CreateAlignedStore(r.B.CreateAdd(hc, c64(r, 2)), r.tlb_hits_ptr, Align(8));
        }
        Value *addend = nullptr;
        if (cached != nullptr) {
            addend = cached->addend;
        } else {
            Value *add_p = r.B.CreateGEP(i8T(r), ent, c64(r, offsetof(JitTlbEntry, addend)));
            addend = r.B.CreateAlignedLoad(i64T(r), add_p, Align(8));
        }
        Value *hp0 = r.B.CreateIntToPtr(r.B.CreateAdd(addr, addend), ptrT(r));
        Value *hp1 = r.B.CreateGEP(i8T(r), hp0, c64(r, size));
        Type *ty = intT(r, size * 8);
        r.B.CreateAlignedStore(size == 8 ? v0 : r.B.CreateTrunc(v0, ty), hp0, Align(1));
        r.B.CreateAlignedStore(size == 8 ? v1 : r.B.CreateTrunc(v1, ty), hp1, Align(1));
        r.B.CreateBr(donebb);

        r.B.SetInsertPoint(slowbb);
        Function *slow = declFn(r, "xlt_mmu_slow_st", i32T(r),
                                {i64T(r), i64T(r), i32T(r), i64T(r)});
        Value *f0 = r.B.CreateCall(slow, {addr, v0, c32(r, size), c64(r, r.cur_insn_pc)});
        createWeightedBr(r, r.B.CreateICmpNE(f0, c32(r, 0)), faultbb, slow2bb, false);

        r.B.SetInsertPoint(slow2bb);
        Value *addr2 = r.B.CreateAdd(addr, c64(r, size));
        Value *f1 = r.B.CreateCall(slow, {addr2, v1, c32(r, size), c64(r, r.cur_insn_pc)});
        createWeightedBr(r, r.B.CreateICmpNE(f1, c32(r, 0)), faultbb, donebb, false);

        r.B.SetInsertPoint(faultbb);
        emitExit(r, c64(r, r.cur_insn_pc));

        r.B.SetInsertPoint(donebb);
        if (cached == nullptr && base_key != nullptr) {
            PHINode *c_page = r.B.CreatePHI(i64T(r), 2, "stlb.pg");
            c_page->addIncoming(cmp_tag, fastbb);
            c_page->addIncoming(c64(r, kSoftTlbInvalid), slow2bb);
            PHINode *c_add = r.B.CreatePHI(i64T(r), 2, "stlb.add");
            c_add->addIncoming(addend, fastbb);
            c_add->addIncoming(c64(r, 0), slow2bb);
            putStlbCache(r, base_key, c_page, c_add, true);
        }
        return;
    }
    emitStore(r, addr, v0, size);
    emitStore(r, r.B.CreateAdd(addr, c64(r, size)), v1, size);
}

void emitExclusiveReserve(Region &r, Value *addr, unsigned size)
{
    clearStlbCache(r);
    if (r.mmu_on) {
        Function *f = declFn(r, "xlt_mmu_excl_reserve", r.B.getVoidTy(), {i64T(r), i32T(r)});
        r.B.CreateCall(f, {addr, c32(r, size)});
        return;
    }
    Function *f = declFn(r, "xlt_excl_reserve", r.B.getVoidTy(), {i64T(r), i64T(r)});
    r.B.CreateCall(f, {addr, c64(r, size)});
}

Value *emitExclusiveClaim(Region &r, Value *addr, unsigned size, bool pair)
{
    if (r.mmu_on) {
        Function *f = declFn(r, pair ? "xlt_mmu_excl_claim_pair" : "xlt_mmu_excl_claim", i32T(r),
                             {i64T(r), i32T(r)});
        return r.B.CreateCall(f, {addr, c32(r, size)});
    }
    Function *f =
        declFn(r, pair ? "xlt_excl_claim_pair" : "xlt_excl_claim", i32T(r), {i64T(r), i64T(r)});
    return r.B.CreateCall(f, {addr, c64(r, size)});
}

void emitExclusiveClear(Region &r)
{
    Function *f = declFn(r, "xlt_excl_clrex", r.B.getVoidTy(), {});
    r.B.CreateCall(f, {});
}

/* LSE atomics and exclusive accesses require natural alignment; under XLT_JIT_MMU=1 we
 * record a pending alignment fault (DFSC 0x21) and exit through finalizeRegion so P2 delivers
 * the exact architectural Data Abort. On the legacy flat path, keep the host-facing trap. */
void emitAlignFaultCheck(Region &r, Value *addr, unsigned align, uint64_t pc, bool is_write = false)
{
    Value *mask = c64(r, (uint64_t)(align - 1));
    Value *mis = r.B.CreateICmpNE(r.B.CreateAnd(addr, mask), c64(r, 0));
    BasicBlock *bad = BasicBlock::Create(r.C, "align.bad", r.F);
    BasicBlock *ok = BasicBlock::Create(r.C, "align.ok", r.F);
    r.B.CreateCondBr(mis, bad, ok);
    r.B.SetInsertPoint(bad);
    if (r.mmu_on) {
        Function *f = declFn(r, "xlt_record_align_fault", r.B.getVoidTy(),
                             {i64T(r), i64T(r), i32T(r)});
        r.B.CreateCall(f, {c64(r, pc), addr, c32(r, is_write ? 1u : 0u)});
        emitExit(r, c64(r, pc));
    } else {
        Function *f = declFn(r, "xlt_lse_align_fault", r.B.getVoidTy(),
                             {i64T(r), i64T(r), i32T(r)}, true);
        r.B.CreateCall(f, {c64(r, pc), addr, c32(r, align)});
        r.B.CreateUnreachable();
    }
    r.B.SetInsertPoint(ok);
}

Value *exclusiveAddress(Region &r, const Insn &insn)
{
    for (unsigned i = 0; i < insn.operand_count; ++i) {
        if (insn.operands[i].kind == OperandKind::kMem) {
            Value *addr = readRegRef(r, insn.operands[i].base);
            if (insn.operands[i].disp)
                addr = r.B.CreateAdd(addr, c64(r, (uint64_t)insn.operands[i].disp));
            return addr;
        }
    }
    return nullptr;
}

Value *vectorAddress(Region &r, const Insn &insn, RegRef *wb, Value **base_out)
{
    for (unsigned i = 0; i < insn.operand_count; ++i) {
        const Operand &o = insn.operands[i];
        if (o.kind != OperandKind::kMem)
            continue;
        Value *base = readRegRef(r, o.base);
        if (base_out != nullptr)
            *base_out = base;
        Value *addr = base;
        if (o.index.valid()) {
            Value *idx = readRegRef(r, o.index);
            if (o.extend != ExtendType::kNone) {
                idx = applyExt(r, idx, o.extend);
                if (o.extend_amount)
                    idx = shiftValue(r, idx, ShiftType::kLsl, o.extend_amount, false);
            } else if (o.shift != ShiftType::kNone) {
                idx = shiftValue(r, idx, o.shift, o.shift_amount, false);
            }
            addr = r.B.CreateAdd(addr, idx);
        }
        if (o.disp)
            addr = r.B.CreateAdd(addr, c64(r, (uint64_t)(int64_t)o.disp));
        if (insn.writeback && o.base.valid() && wb != nullptr)
            *wb = o.base;
        return addr;
    }
    return nullptr;
}

// blocks / exits -------------------------------------------------------------
BasicBlock *ensureBB(Region &r, uint64_t pc)
{
    auto it = r.bbs.find(pc);
    if (it != r.bbs.end())
        return it->second;
    BasicBlock *bb = BasicBlock::Create(r.C, "g" + std::to_string(pc), r.F);
    r.bbs[pc] = bb;
    r.wl.push_back(pc);
    return bb;
}

void emitExit(Region &r, Value *next_pc, bool chainable)
{
    flushFlagsForExit(r);
    r.exits.push_back({next_pc, r.B.GetInsertBlock(), chainable});
    r.B.CreateBr(r.exit_bb);
}

void emitFallbackToP2(Region &r, uint64_t pc)
{
    Function *f = declFn(r, "xlt_request_p2_step", r.B.getVoidTy(), {});
    r.B.CreateCall(f, {});
    emitExit(r, c64(r, pc));
}

/* Resolve a direct branch target. Under XLT_JIT_MMU=1 enforce single-page boundaries (when
 * mmu_on), cap total region size, and insert a backward-edge IRQ budget check on intra-page
 * loops so a tight spin loop cannot starve timer/device interrupts. */
BasicBlock *branchTarget(Region &r, uint64_t target, uint64_t cur_pc)
{
    if (!r.jit_mmu)
        return ensureBB(r, target);

    const bool cross_page = r.mmu_on && (target < r.page_base || target >= r.page_end);
    const bool over_cap =
        !r.bbs.count(target) &&
        (r.bbs.size() >= 64 || (r.instruction_count != nullptr && *r.instruction_count >= 128));
    if (cross_page || over_cap) {
        if (cross_page && r.page_splits != nullptr)
            (*r.page_splits)++;
        BasicBlock *saved = r.B.GetInsertBlock();
        BasicBlock *tramp = BasicBlock::Create(r.C, "br.exit", r.F);
        r.B.SetInsertPoint(tramp);
        emitExit(r, c64(r, target), true);
        r.B.SetInsertPoint(saved);
        return tramp;
    }

    BasicBlock *dst = ensureBB(r, target);
    if (target <= cur_pc) {
        AllocaInst *budget_slot = ensureLoopBudget(r);
        BasicBlock *saved = r.B.GetInsertBlock();
        BasicBlock *chk = BasicBlock::Create(r.C, "loop.chk", r.F);
        BasicBlock *lexit = BasicBlock::Create(r.C, "loop.exit", r.F);
        r.B.SetInsertPoint(chk);
        Value *rem = r.B.CreateAlignedLoad(i32T(r), budget_slot, Align(4));
        Value *next = r.B.CreateSub(rem, c32(r, 1));
        r.B.CreateAlignedStore(next, budget_slot, Align(4));
        Value *expired = r.B.CreateICmpEQ(next, c32(r, 0));
        createWeightedBr(r, expired, lexit, dst, false);
        r.B.SetInsertPoint(lexit);
        emitExit(r, c64(r, target));
        r.B.SetInsertPoint(saved);
        return chk;
    }
    return dst;
}

bool lift(Region &r, const Insn &insn, uint64_t pc);

/* JIT mirror of pac_authed_target(): canonical 55-bit VAs (top 9 bits 0 or all ones)
 * pass through; anything else is sextract64(target, 0, 55). */
static Value *pac_authed_lower(Region &r, Value *target)
{
    Value *top = r.B.CreateLShr(target, c64(r, 55));
    Value *is_kernel = r.B.CreateICmpEQ(top, c64(r, 0x1ffull));
    Value *is_user = r.B.CreateICmpEQ(top, c64(r, 0ull));
    Value *canonical = r.B.CreateOr(is_kernel, is_user);
    Value *stripped = r.B.CreateAShr(r.B.CreateShl(target, c64(r, 9)), c64(r, 9));
    return r.B.CreateSelect(canonical, target, stripped);
}

bool lift(Region &r, const Insn &insn, uint64_t pc)
{
    r.cur_insn_pc = pc;
    IRBuilder<> &b = r.B;
    unsigned n = insn.operand_count;
    auto is_reg = [&](unsigned i) {
        return i < n && insn.operands[i].kind == OperandKind::kReg && insn.operands[i].reg.valid();
    };
    auto is_imm = [&](unsigned i) { return i < n && insn.operands[i].kind == OperandKind::kImm; };
    auto is_mem = [&](unsigned i) { return i < n && insn.operands[i].kind == OperandKind::kMem; };
    auto op = [&](unsigned i) -> const Operand & { return insn.operands[i]; };

    auto read = [&](unsigned i) { return readRegRef(r, op(i).reg); };
    auto write = [&](unsigned i, Value *v) { writeRegRef(r, op(i).reg, v); };

    /* Whole-vector 3-same FP arithmetic (fadd/fsub/fmul/fdiv) runs through one
     * out-of-line helper that maps every lane. */
    if (insn.vec_lanes && (insn.opcode == Opcode::kFadd || insn.opcode == Opcode::kFsub ||
                           insn.opcode == Opcode::kFmul || insn.opcode == Opcode::kFdiv)) {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        const uint32_t op_id = insn.opcode == Opcode::kFadd   ? 0
                               : insn.opcode == Opcode::kFsub ? 1
                               : insn.opcode == Opcode::kFmul ? 2
                                                              : 3;
        Function *f = declFn(r, "xlt_vec_fp_binop", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r),
                              ptrT(r), ptrT(r)});
        Value *fpcr = getFpcr(r);
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, op_id), c32(r, insn.access_width), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), getVlo(r, op(2).vec), getVhi(r, op(2).vec),
                           fpcr, dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               vec_is_64(op(0).vas) ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        flushFpFlags(r);
        return false;
    }

    /* Whole-vector integer / conversion ops (mvn, clz, scvtf, ucvtf, fcvtzs,
     * fcvtzu) run through one out-of-line helper that maps every lane. */
    if (insn.vec_lanes &&
        (insn.opcode == Opcode::kMvn || insn.opcode == Opcode::kClz)) {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        const uint32_t op_id = insn.opcode == Opcode::kMvn ? 0 : 1;
        Function *f = declFn(r, "xlt_vec_int_op", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i64T(r), i64T(r), i32T(r), ptrT(r), ptrT(r)});
        Value *fpcr = getFpcr(r);
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, op_id), c32(r, insn.access_width), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), fpcr, dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        flushFpFlags(r);
        return false;
    }
    if (insn.vec_lanes &&
        (insn.opcode == Opcode::kScvtf || insn.opcode == Opcode::kUcvtf ||
         insn.opcode == Opcode::kFcvtzs || insn.opcode == Opcode::kFcvtzu)) {
        if ((n != 2 && n != 3) || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        const uint32_t op_id = insn.opcode == Opcode::kScvtf    ? 0
                               : insn.opcode == Opcode::kUcvtf  ? 1
                               : ((insn.vec_op << 2) |
                                  (insn.opcode == Opcode::kFcvtzs ? 2u : 3u));
        const uint32_t fbits =
            (n == 3 && op(2).kind == OperandKind::kImm) ? static_cast<uint32_t>(op(2).imm) : 0u;
        Function *f = declFn(r, "xlt_vec_fixed_conv", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), ptrT(r),
                              ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, op_id), c32(r, insn.access_width),
                           c32(r, vec_is_64(op(0).vas) ? 1u : 0u), c32(r, fbits),
                           getVlo(r, op(1).vec), getVhi(r, op(1).vec), dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        flushFpFlags(r);
        return false;
    }

    switch (insn.opcode) {
    // --- no-ops / cache / barriers / system ---------------------------------
    case Opcode::kNop:
    case Opcode::kSev:
    case Opcode::kSevl:
    case Opcode::kYield:
        return false;
    case Opcode::kDsb:
    case Opcode::kDmb: {
        /* Preserve architectural memory ordering against both LLVM -O2 intra-block
         * load/store motion and x86-64 StoreLoad reordering.  CRm[1:0]: 1=LD (Acquire,
         * compiler barrier on x86-64 TSO), 2=ST (Release, compiler barrier), 3/0=full
         * (SequentiallyConsistent -> mfence / lock or). */
        const unsigned crm_kind = (insn.raw >> 8) & 0x3u;
        const AtomicOrdering ord = crm_kind == 1u   ? AtomicOrdering::Acquire
                                   : crm_kind == 2u ? AtomicOrdering::Release
                                                    : AtomicOrdering::SequentiallyConsistent;
        b.CreateFence(ord);
        return false;
    }
    case Opcode::kWfe:
    case Opcode::kWfi:
        if (r.jit_mmu) {
            emitFallbackToP2(r, pc);
            return true;
        }
        return false;
    case Opcode::kIsb:
        if (r.jit_mmu) {
            emitExit(r, c64(r, pc + 4));
            return true;
        }
        return false;
    case Opcode::kTlbi:
        if (r.jit_mmu) {
            /* Pass the raw instruction so the engine can keep VAE1/ASIDE1 selective
             * and only fall back to a full flush for the broadcast/invalidate-all forms. */
            Function *f = declFn(r, "xlt_tlbi_op", b.getVoidTy(), {i32T(r)});
            b.CreateCall(f, {c32(r, insn.raw)});
            emitExit(r, c64(r, pc + 4));
            return true;
        }
        return false;
    case Opcode::kIc:
        if (r.jit_mmu) {
            if ((insn.raw & 0xffffffe0u) == 0xd50b7520u) {
                /* IC IVAU, Xt: selective invalidation. Only bump code_epoch and exit
                 * the region when the targeted VA/PA page actually holds compiled code;
                 * otherwise stay in JIT so firmware loader flush loops run at full speed. */
                const uint32_t rt = insn.raw & 0x1fu;
                Value *va = rt == 31u ? c64(r, 0) : getReg(r, static_cast<int>(rt));
                Function *f = declFn(r, "xlt_ic_ivau", i32T(r), {i64T(r)});
                Value *hit = b.CreateCall(f, {va});
                BasicBlock *icExit = BasicBlock::Create(r.C, "ic.exit", r.F);
                BasicBlock *icCont = BasicBlock::Create(r.C, "ic.cont", r.F);
                b.CreateCondBr(b.CreateICmpNE(hit, c32(r, 0)), icExit, icCont);
                b.SetInsertPoint(icExit);
                emitExit(r, c64(r, pc + 4));
                b.SetInsertPoint(icCont);
                return false;
            }
            Function *f = declFn(r, "xlt_ic_invalidate", b.getVoidTy(), {});
            b.CreateCall(f, {});
            emitExit(r, c64(r, pc + 4));
            return true;
        }
        return false;
    case Opcode::kDc: {
        /* DC ZVA (0xd50b7420 | Rt) zeroes a 64-byte cache line containing VA.
         * Other DC operations (CIVAC/CVAU/...) remain no-ops so hot flush loops stay fast. */
        if ((insn.raw & 0xffffffe0u) == 0xd50b7420u) {
            Value *addr = nullptr;
            for (unsigned i = 0; i < n; i++) {
                if (op(i).kind == OperandKind::kReg) {
                    addr = read(i);
                    break;
                }
            }
            if (addr != nullptr) {
                Value *line = b.CreateAnd(addr, c64(r, ~63ULL));
                if (r.mmu_on && r.soft_tlb && r.tlb_base != nullptr && r.tlb_epoch != nullptr) {
                    /* 64-byte aligned DC ZVA never crosses a 4 KiB page: single SoftTLB probe
                     * + 4x128-bit zero stores instead of 8 separate probes (32 -> 4 BBs). */
                    auto [hit, ent, zva_pg] = emitSoftTlbProbe(r, line, 1, true, true);
                    (void)zva_pg;
                    BasicBlock *fastbb = BasicBlock::Create(r.C, "zva.fast", r.F);
                    BasicBlock *slowbb = BasicBlock::Create(r.C, "zva.slow", r.F);
                    BasicBlock *donebb = BasicBlock::Create(r.C, "zva.done", r.F);
                    createWeightedBr(r, hit, fastbb, slowbb, true);

                    r.B.SetInsertPoint(fastbb);
                    if (r.tlb_hits_ptr != nullptr) {
                        Value *hc = r.B.CreateAlignedLoad(i64T(r), r.tlb_hits_ptr, Align(8));
                        r.B.CreateAlignedStore(r.B.CreateAdd(hc, c64(r, 8)), r.tlb_hits_ptr,
                                               Align(8));
                    }
                    Value *add_p = r.B.CreateGEP(i8T(r), ent, c64(r, offsetof(JitTlbEntry, addend)));
                    Value *addend = r.B.CreateAlignedLoad(i64T(r), add_p, Align(8));
                    Value *hp = r.B.CreateIntToPtr(r.B.CreateAdd(line, addend), ptrT(r));
                    Value *z64 = c64(r, 0);
                    for (unsigned off = 0; off < 64; off += 8) {
                        Value *p = off == 0 ? hp : r.B.CreateGEP(i8T(r), hp, c64(r, off));
                        r.B.CreateAlignedStore(z64, p, Align(1));
                    }
                    r.B.CreateBr(donebb);

                    r.B.SetInsertPoint(slowbb);
                    Function *slow = declFn(r, "xlt_mmu_slow_st", i32T(r),
                                            {i64T(r), i64T(r), i32T(r), i64T(r)});
                    BasicBlock *faultbb = BasicBlock::Create(r.C, "zva.fault", r.F);
                    for (unsigned off = 0; off < 64; off += 8) {
                        Value *a = off == 0 ? line : b.CreateAdd(line, c64(r, off));
                        Value *f = b.CreateCall(slow, {a, c64(r, 0), c32(r, 8),
                                                       c64(r, r.cur_insn_pc)});
                        BasicBlock *nextbb = off == 56 ? donebb
                                                       : BasicBlock::Create(r.C, "zva.s", r.F);
                        createWeightedBr(r, b.CreateICmpNE(f, c32(r, 0)), faultbb, nextbb, false);
                        if (off != 56)
                            r.B.SetInsertPoint(nextbb);
                    }
                    r.B.SetInsertPoint(faultbb);
                    emitExit(r, c64(r, r.cur_insn_pc));

                    r.B.SetInsertPoint(donebb);
                } else {
                    for (unsigned off = 0; off < 64; off += 8) {
                        emitStore(r, b.CreateAdd(line, c64(r, off)), c64(r, 0), 8, true);
                    }
                }
            }
        }
        return false;
    }
    case Opcode::kAt: {
        if (r.jit_mmu) {
            emitFallbackToP2(r, pc);
            return true;
        }
        /* PAR_EL1 and the stage-1 walker live in the P2 engine; the flat JIT cannot
         * produce a guest translation, so trap with a precise diagnostic. */
        Function *f =
            declFn(r, "xlt_at_unsupported", b.getVoidTy(), {i64T(r), i64T(r)}, true);
        b.CreateCall(f, {c64(r, pc), c64(r, static_cast<uint64_t>(insn.at_op))});
        emitExit(r, c64(r, 0));
        return true;
    }
    case Opcode::kEret: {
        if (r.jit_mmu) {
            emitFallbackToP2(r, pc);
            return true;
        }
        Function *f = declFn(r, "xlt_unsupported", b.getVoidTy(), {i64T(r), i64T(r)}, true);
        b.CreateCall(f, {c64(r, pc), c64(r, insn.raw)});
        emitExit(r, c64(r, 0));
        return true;
    }

    // --- branches -----------------------------------------------------------
    case Opcode::kB:
        flushFlags(r);
        b.CreateBr(branchTarget(r, insn.target, pc));
        return true;
    case Opcode::kBCond: {
        Value *cond = evalCond(r, insn.cond);
        flushFlags(r);
        BasicBlock *tt = branchTarget(r, insn.target, pc);
        BasicBlock *ft = branchTarget(r, pc + 4, pc);
        b.CreateCondBr(cond, tt, ft);
        return true;
    }
    case Opcode::kBl:
        if (call_trace_on()) {
            FunctionType *att = FunctionType::get(Type::getVoidTy(r.C), {i64T(r), i64T(r)}, false);
            FunctionCallee at = r.M->getOrInsertFunction("xlt_call_trace_arm", att);
            r.B.CreateCall(at, {c64(r, pc), c64(r, insn.target)});
        }
        setReg(r, 30, c64(r, pc + 4));
        emitExit(r, c64(r, insn.target), true);
        return true;
    case Opcode::kBr: {
        Value *target = is_reg(0) ? read(0) : getReg(r, 30);
        if (insn.pac_auth)
            target = pac_authed_lower(r, target);
        emitExit(r, target, true);
        return true;
    }
    case Opcode::kBlr: {
        Value *target = is_reg(0) ? read(0) : getReg(r, 30);
        if (call_trace_on()) {
            FunctionType *att = FunctionType::get(Type::getVoidTy(r.C), {i64T(r), i64T(r)}, false);
            FunctionCallee at = r.M->getOrInsertFunction("xlt_call_trace_arm", att);
            r.B.CreateCall(at, {c64(r, pc), target});
        }
        if (insn.pac_auth)
            target = pac_authed_lower(r, target);
        setReg(r, 30, c64(r, pc + 4));
        emitExit(r, target, true);
        return true;
    }
    case Opcode::kRet:
        emitExit(r, is_reg(0) ? read(0) : getReg(r, 30), true);
        return true;
    case Opcode::kCbz:
    case Opcode::kCbnz: {
        bool w = op(0).reg.width == 32;
        Value *v = read(0);
        if (w)
            v = trunc32(r, v);
        Value *cond = b.CreateICmpEQ(v, w ? (Value *)c32(r, 0) : (Value *)c64(r, 0));
        if (insn.opcode == Opcode::kCbnz)
            cond = b.CreateXor(cond, b.getTrue());
        flushFlags(r);
        b.CreateCondBr(cond, branchTarget(r, insn.target, pc), branchTarget(r, pc + 4, pc));
        return true;
    }
    case Opcode::kTbz:
    case Opcode::kTbnz: {
        bool w = op(0).reg.width == 32;
        unsigned bit = (unsigned)op(1).imm;
        Value *v = read(0);
        if (w)
            v = trunc32(r, v);
        Value *bitv = b.CreateTrunc(
            b.CreateLShr(v, w ? (Value *)c32(r, bit) : (Value *)c64(r, bit)), b.getInt1Ty());
        Value *cond = insn.opcode == Opcode::kTbz ? b.CreateXor(bitv, b.getTrue()) : bitv;
        flushFlags(r);
        b.CreateCondBr(cond, branchTarget(r, insn.target, pc), branchTarget(r, pc + 4, pc));
        return true;
    }
    case Opcode::kHlt: {
        flushFlags(r);
        for (int i = 0; i < 31; i++)
            b.CreateAlignedStore(getReg(r, i), cpuField(r, (unsigned)offsetof(CpuRegs, x) + i * 8),
                                 Align(8));
        b.CreateAlignedStore(getSPV(r), cpuField(r, (unsigned)offsetof(CpuRegs, sp)), Align(8));
        Function *sh = declFn(r, "xlt_semihost", b.getVoidTy(), {ptrT(r)});
        b.CreateCall(sh, {r.cpu_arg});
        Value *v0 =
            b.CreateAlignedLoad(i64T(r), cpuField(r, (unsigned)offsetof(CpuRegs, x)), Align(8));
        storeX(r, 0, v0);
        r.rv[0] = v0;
        r.rvalid[0] = true;
        r.written.insert(0);
        Value *halted = b.CreateAlignedLoad(
            i32T(r), cpuField(r, (unsigned)offsetof(CpuRegs, halted)), Align(4));
        BasicBlock *cont = branchTarget(r, pc + 4, pc);
        BasicBlock *halt = BasicBlock::Create(r.C, "halt", r.F);
        b.CreateCondBr(b.CreateICmpNE(halted, c32(r, 0)), halt, cont);
        b.SetInsertPoint(halt);
        emitExit(r, c64(r, 0));
        return true;
    }

    // --- system registers ---------------------------------------------------
    case Opcode::kMrs: {
        uint64_t sr = op(1).sysreg;
        Value *v;
        if (sr == 0xDA10) {
            ensureFlags(r);
            Value *p =
                b.CreateOr(b.CreateOr(b.CreateShl(b.CreateZExt(r.fl.n, i32T(r)), c32(r, 31)),
                                      b.CreateShl(b.CreateZExt(r.fl.z, i32T(r)), c32(r, 30))),
                           b.CreateOr(b.CreateShl(b.CreateZExt(r.fl.c, i32T(r)), c32(r, 29)),
                                      b.CreateShl(b.CreateZExt(r.fl.v, i32T(r)), c32(r, 28))));
            v = b.CreateZExt(p, i64T(r));
        } else {
            if (sr == 0xda21 && r.any_fp_op) {
                emitFlushFpFlagsNow(r);
            }
            if (sr == 0xc208 || sr == 0xe208) {
                b.CreateAlignedStore(getSPV(r), cpuField(r, (unsigned)offsetof(CpuRegs, sp)),
                                     Align(8));
            }
            Function *f = declFn(r, "xlt_sysreg_read", i64T(r), {i32T(r), i64T(r)});
            v = b.CreateCall(f, {c32(r, (uint32_t)sr), c64(r, r.cur_insn_pc)});
            /* RNDR/RNDRRS: success is reported in NZCV (all zero); the model always succeeds. */
            if (sr == 0xd922u || sr == 0xd923u)
                b.CreateAlignedStore(c32(r, 0), cpuField(r, (unsigned)offsetof(CpuRegs, nzcv)),
                                     Align(4));
            /* A host-trapped access must not store: exit so the dispatcher raises EC=0x00. */
            Function *tf = declFn(r, "xlt_sysreg_trapped", i32T(r), {});
            Value *tr = b.CreateCall(tf, {});
            BasicBlock *tbb = BasicBlock::Create(r.C, "s.mrstrap", r.F);
            BasicBlock *cbb = BasicBlock::Create(r.C, "s.mrscont", r.F);
            createWeightedBr(r, b.CreateICmpNE(tr, c32(r, 0)), tbb, cbb, false);
            b.SetInsertPoint(tbb);
            /* The trampoline already redirected CpuRegs.pc to the exception vector; exit with
             * that pc (not the trapping instruction) so the dispatcher resumes in the handler. */
            emitExit(r, b.CreateAlignedLoad(i64T(r),
                                            cpuField(r, (unsigned)offsetof(CpuRegs, pc)),
                                            Align(8)));
            b.SetInsertPoint(cbb);
        }
        write(0, v);
        return false;
    }
    case Opcode::kMsr: {
        r.fpcr_val = nullptr;
        if (r.any_fp_op && op(0).kind == OperandKind::kSysReg && op(0).sysreg == 0xda21) {
            emitFlushFpFlagsNow(r);
        }
        if (op(0).kind == OperandKind::kPstate) {
            if (op(0).pstate == 0x05) {
                b.CreateAlignedStore(getSPV(r), cpuField(r, (unsigned)offsetof(CpuRegs, sp)),
                                     Align(8));
            }
            Function *pf = declFn(r, "xlt_pstate_write", b.getVoidTy(), {i32T(r), i64T(r)});
            b.CreateCall(pf, {c32(r, op(0).pstate), is_imm(1) ? c64(r, op(1).imm) : c64(r, 0)});
            /* SPSel changes the active bank and therefore CpuRegs.sp. Reload it so the
             * region epilogue cannot write the stale cached SP back over the switch. */
            if (op(0).pstate == 0x05) {
                setSPV(r, b.CreateAlignedLoad(i64T(r), cpuField(r, (unsigned)offsetof(CpuRegs, sp)),
                                              Align(8)));
            }
            emitExit(r, c64(r, pc + 4));
            return true;
        }
        if (op(0).kind != OperandKind::kSysReg) {
            return false;
        }
        uint64_t sr = op(0).sysreg;
        Value *v = is_reg(1) ? read(1) : c64(r, 0);
        if (sr == 0xc208 || sr == 0xe208) {
            b.CreateAlignedStore(getSPV(r), cpuField(r, (unsigned)offsetof(CpuRegs, sp)), Align(8));
        }
        Function *f = declFn(r, "xlt_sysreg_write", b.getVoidTy(), {i32T(r), i64T(r), i64T(r)});
        b.CreateCall(f, {c32(r, (uint32_t)sr), v, c64(r, r.cur_insn_pc)});
        {
            Function *tf = declFn(r, "xlt_sysreg_trapped", i32T(r), {});
            Value *tr = b.CreateCall(tf, {});
            BasicBlock *tbb = BasicBlock::Create(r.C, "s.msrtrap", r.F);
            BasicBlock *cbb = BasicBlock::Create(r.C, "s.msrcont", r.F);
            createWeightedBr(r, b.CreateICmpNE(tr, c32(r, 0)), tbb, cbb, false);
            b.SetInsertPoint(tbb);
            emitExit(r, b.CreateAlignedLoad(i64T(r),
                                            cpuField(r, (unsigned)offsetof(CpuRegs, pc)),
                                            Align(8)));
            b.SetInsertPoint(cbb);
        }
        clearStlbCache(r);
        /* MSR NZCV bypasses the SSA flag cache: reload the architectural word into the
         * region's flag slot and force the next consumer to re-derive N/Z/C/V. Without
         * this the cached flags (and the epilogue's flag store) stay stale. */
        if (sr == 0xda10) {
            storeNZ(r, b.CreateAlignedLoad(i32T(r),
                                           cpuField(r, (unsigned)offsetof(CpuRegs, nzcv)),
                                           Align(4)));
            r.fl = Flags();
        }
        /* SP_EL0/SP_EL1 writes may change the active bank; reload CpuRegs.sp before the
         * region epilogue can store a stale cached value. */
        if (sr == 0xc208 || sr == 0xe208) {
            setSPV(r, b.CreateAlignedLoad(i64T(r), cpuField(r, (unsigned)offsetof(CpuRegs, sp)),
                                          Align(8)));
        }
        /* A translation-control or interrupt/state-control write changes how subsequent
         * instructions execute or whether an IRQ can fire; end the block here. */
        const bool mmu_ctl = sr == 0xc080 || sr == 0xc100 || sr == 0xc101 || sr == 0xc102 ||
                             sr == 0xc600;
        const bool jit_ctl = r.jit_mmu && (sr == 0xc510 || sr == 0xda11 || sr == 0xc213 ||
                                           sr == 0xda13 || sr == 0xc661 || sr == 0xc65d ||
                                           sr == 0xc667 || sr == 0xc230 || sr == 0xdf10 ||
                                           sr == 0xdf11 || sr == 0xdf12 || sr == 0xdf18 ||
                                           sr == 0xdf19 || sr == 0xdf1a);
        if (mmu_ctl || jit_ctl) {
            emitExit(r, c64(r, pc + 4));
            return true;
        }
        return false;
    }
    case Opcode::kGxfEnter:
    case Opcode::kGxfExit:
        /* M1.22: in-band GXF switches the exception world.  `return false` here means "not a
         * block terminator, emit nothing and keep lifting", which silently compiled GENTER and
         * GEXIT to NOPs in any hot block -- hand the instruction back to P2 instead. */
        if (r.jit_mmu) {
            emitFallbackToP2(r, pc);
            return true;
        }
        return false;
    case Opcode::kHvc:
    case Opcode::kSmc: {
        for (int i = 0; i < 31; i++) {
            b.CreateAlignedStore(getReg(r, i), cpuField(r, (unsigned)offsetof(CpuRegs, x) + i * 8),
                                 Align(8));
        }
        b.CreateAlignedStore(getSPV(r), cpuField(r, (unsigned)offsetof(CpuRegs, sp)), Align(8));
        Function *f = declFn(r, "xlt_hvc", i64T(r), {ptrT(r), i64T(r), i64T(r)});
        /* M1.5c: the engine returns the resume PC (pc+4 for a consumed trap, the GENTER or
         * GEXIT target for an Apple hypercall) and the block exits to it. */
        Value *npc = b.CreateCall(f, {r.cpu_arg, c64(r, is_imm(0) ? op(0).imm : 0), c64(r, pc)});
        Value *v0 =
            b.CreateAlignedLoad(i64T(r), cpuField(r, (unsigned)offsetof(CpuRegs, x)), Align(8));
        storeX(r, 0, v0);
        r.rv[0] = v0;
        r.rvalid[0] = true;
        r.written.insert(0);
        emitExit(r, npc);
        return true;
    }

    // --- moves --------------------------------------------------------------
    case Opcode::kMov:
        write(0, opValue(r, op(1), op(0).reg.width == 32));
        return false;
    case Opcode::kMovz:
    case Opcode::kMovn:
    case Opcode::kMovk: {
        bool w = op(0).reg.width == 32;
        uint64_t imm = op(1).imm << op(1).shift_amount;
        uint64_t mask = w ? 0xffffffffull : ~0ull;
        Value *v;
        if (insn.opcode == Opcode::kMovz) {
            v = c64(r, imm & mask);
        } else if (insn.opcode == Opcode::kMovn) {
            v = c64(r, (~imm) & mask);
        } else {
            Value *old = read(0);
            Value *keep = c64(r, ~(0xffffull << op(1).shift_amount) & mask);
            v = b.CreateOr(b.CreateAnd(old, keep), c64(r, imm & mask));
        }
        write(0, v);
        return false;
    }
    case Opcode::kAdr:
    case Opcode::kAdrp:
        write(0, c64(r, op(1).imm));
        return false;

    // --- add/sub ------------------------------------------------------------
    case Opcode::kCmp:
    case Opcode::kCmn: {
        bool w = op(0).reg.width == 32;
        Value *a = read(0);
        Value *bv = opValue(r, op(1), w);
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
        }
        setLazyFlags(r, insn.opcode == Opcode::kCmp ? LazyFlagKind::kSub : LazyFlagKind::kAdd, a,
                     bv, nullptr);
        return false;
    }
    case Opcode::kAdd:
    case Opcode::kSub: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        Value *bv = opValue(r, op(2), w);
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
        }
        bool sub = insn.opcode == Opcode::kSub;
        Value *res = sub ? b.CreateSub(a, bv) : b.CreateAdd(a, bv);
        if (insn.sets_flags) {
            setLazyFlags(r, sub ? LazyFlagKind::kSub : LazyFlagKind::kAdd, a, bv, res);
        }
        write(0, res);
        return false;
    }
    case Opcode::kNeg: {
        bool w = op(0).reg.width == 32;
        Value *a = opValue(r, op(1), w);
        if (w)
            a = trunc32(r, a);
        Value *res = b.CreateNeg(a);
        if (insn.sets_flags) {
            setLazyFlags(r, LazyFlagKind::kSub, w ? (Value *)c32(r, 0) : (Value *)c64(r, 0), a,
                         res);
        }
        write(0, res);
        return false;
    }

    // --- logical ------------------------------------------------------------
    case Opcode::kAnd:
    case Opcode::kOrr:
    case Opcode::kEor:
    case Opcode::kOrn:
    case Opcode::kBic:
    case Opcode::kEon: {
        bool w = op(0).reg.valid() ? op(0).reg.width == 32
                                   : (op(1).reg.valid() && op(1).reg.width == 32);
        Value *a = read(1);
        Value *bv = opValue(r, op(2), w);
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
        }
        Value *res;
        switch (insn.opcode) {
        case Opcode::kAnd:
            res = b.CreateAnd(a, bv);
            break;
        case Opcode::kOrr:
            res = b.CreateOr(a, bv);
            break;
        case Opcode::kEor:
            res = b.CreateXor(a, bv);
            break;
        case Opcode::kOrn:
            res = b.CreateOr(a, b.CreateNot(bv));
            break;
        case Opcode::kEon:
            res = b.CreateXor(a, b.CreateNot(bv));
            break;
        default:
            res = b.CreateAnd(a, b.CreateNot(bv));
            break;
        }
        if (insn.sets_flags) {
            setLazyFlags(r, LazyFlagKind::kLogic, nullptr, nullptr, res);
        }
        write(0, res);
        return false;
    }
    case Opcode::kMvn: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        if (w)
            a = trunc32(r, a);
        write(0, b.CreateNot(a));
        return false;
    }
    case Opcode::kTst: {
        bool w = op(0).reg.width == 32;
        Value *a = read(0);
        Value *bv = opValue(r, op(1), w);
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
        }
        Value *res = b.CreateAnd(a, bv);
        setLazyFlags(r, LazyFlagKind::kLogic, nullptr, nullptr, res);
        return false;
    }

    // --- shifts -------------------------------------------------------------
    case Opcode::kLsl:
    case Opcode::kLsr:
    case Opcode::kAsr:
    case Opcode::kRor: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        Value *amt;
        if (is_imm(2)) {
            amt = w ? (Value *)c32(r, (uint32_t)op(2).imm) : (Value *)c64(r, op(2).imm);
        } else {
            Value *rv = read(2);
            if (w)
                rv = trunc32(r, rv);
            amt = b.CreateAnd(rv, w ? (Value *)c32(r, 31) : (Value *)c64(r, 63));
        }
        if (w) {
            a = trunc32(r, a);
            Value *amtw = amt->getType()->isIntegerTy(32) ? amt : b.CreateTrunc(amt, i32T(r));
            Value *res;
            switch (insn.opcode) {
            case Opcode::kLsl:
                res = b.CreateShl(a, amtw);
                break;
            case Opcode::kLsr:
                res = b.CreateLShr(a, amtw);
                break;
            case Opcode::kAsr:
                res = b.CreateAShr(a, amtw);
                break;
            default: {
                Function *fn = Intrinsic::getDeclaration(r.M, Intrinsic::fshr, {i32T(r)});
                res = b.CreateCall(fn, {a, a, amtw});
                break;
            }
            }
            write(0, res);
        } else {
            Value *amt64 = amt->getType()->isIntegerTy(64) ? amt : b.CreateZExt(amt, i64T(r));
            Value *res;
            switch (insn.opcode) {
            case Opcode::kLsl:
                res = b.CreateShl(a, amt64);
                break;
            case Opcode::kLsr:
                res = b.CreateLShr(a, amt64);
                break;
            case Opcode::kAsr:
                res = b.CreateAShr(a, amt64);
                break;
            default: {
                Function *fn = Intrinsic::getDeclaration(r.M, Intrinsic::fshr, {i64T(r)});
                res = b.CreateCall(fn, {a, a, amt64});
                break;
            }
            }
            write(0, res);
        }
        return false;
    }

    // --- bitfields ----------------------------------------------------------
    case Opcode::kUbfx:
    case Opcode::kSbfx:
    case Opcode::kBfxil:
    case Opcode::kUbfm:
    case Opcode::kSbfm:
    case Opcode::kBfm: {
        bool w = op(0).reg.width == 32;
        unsigned bits = w ? 32 : 64;
        /* Build the W forms in i64 with explicit 32-bit masks instead of
         * trunc/zext: LLVM 18's x86 backend miscompiles
         * zext(or(and(trunc x, -256), lshr(y, 24))) into a byte insert on the
         * 64-bit source without clearing the upper 32 bits (BFXIL W leaked the
         * old high half in the interp/JIT differential test). */
        uint64_t wmask = w ? 0xffffffffull : ~0ull;
        Value *a = read(1);
        if (w)
            a = b.CreateAnd(a, c64(r, wmask));
        unsigned lsb = (unsigned)op(2).imm;
        unsigned width = (unsigned)op(3).imm;
        uint64_t vmask = width >= bits ? ~0ull : ((1ull << width) - 1);
        vmask &= wmask;
        Value *vm = c64(r, vmask);
        Value *res;
        bool sign = insn.opcode == Opcode::kSbfx || insn.opcode == Opcode::kSbfm;
        /* BFXIL inserts at bit 0 (source bits [lsb+width-1:lsb] are placed in
         * the low width bits), whereas BFI/BFM place the field at lsb. */
        bool bfxil = insn.opcode == Opcode::kBfxil;
        bool bfm = bfxil || insn.opcode == Opcode::kBfm;
        if (insn.bitfield_insert && !bfm) {
            /* SBFIZ/UBFIZ/SXT* insert a field in zeros: sign/zero-extend the
             * field first, then shift it into place. */
            Value *t = b.CreateAnd(a, vm);
            if (sign) {
                unsigned top = 64 - width;
                t = b.CreateAShr(b.CreateShl(t, c64(r, top)), c64(r, top));
                if (w)
                    t = b.CreateAnd(t, c64(r, wmask));
            }
            res = b.CreateShl(t, c64(r, lsb));
        } else if (!bfm) {
            res = b.CreateAnd(b.CreateLShr(a, c64(r, lsb)), vm);
            if (sign) {
                /* The field has already been moved down to bit 0, so the
                 * sign bit sits at `width - 1`; shifting by bits - width
                 * (not bits - lsb - width, which undershoots whenever the
                 * field was extracted from a nonzero lsb) puts the sign bit
                 * at bit `bits - 1`. */
                unsigned top = 64 - width;
                res = b.CreateAShr(b.CreateShl(res, c64(r, top)), c64(r, top));
            }
        } else if (bfxil) {
            Value *old = read(0);
            if (w)
                old = b.CreateAnd(old, c64(r, wmask));
            Value *t = b.CreateAnd(b.CreateLShr(a, c64(r, lsb)), vm);
            Value *kept = b.CreateAnd(old, c64(r, ~vmask & wmask));
            res = b.CreateOr(kept, t);
        } else {
            Value *old = read(0);
            if (w)
                old = b.CreateAnd(old, c64(r, wmask));
            Value *t = b.CreateAnd(a, vm);
            t = b.CreateShl(t, c64(r, lsb));
            uint64_t keep = ~(vmask << lsb) & wmask;
            Value *kept = b.CreateAnd(old, c64(r, keep));
            res = b.CreateOr(kept, t);
        }
        if (w)
            res = b.CreateAnd(res, c64(r, wmask));
        write(0, res);
        return false;
    }

    case Opcode::kExtr: {
        bool w = op(0).reg.width == 32;
        unsigned lsb = (unsigned)op(3).imm;
        /* EXTR Rd,Rn,Rm,#lsb = (Rm >> lsb) | (Rn << (N-lsb)).  llvm.fshr(a,b,s) is
         * (b >> s) | (a << (N-s)), so the operands are (Rn, Rm) -- the original order. */
        if (w) {
            Function *fn = Intrinsic::getDeclaration(r.M, Intrinsic::fshr, {i32T(r)});
            Value *res = b.CreateCall(fn, {trunc32(r, read(1)), trunc32(r, read(2)), c32(r, lsb)});
            write(0, res);
        } else {
            Function *fn = Intrinsic::getDeclaration(r.M, Intrinsic::fshr, {i64T(r)});
            write(0, b.CreateCall(fn, {read(1), read(2), c64(r, lsb)}));
        }
        return false;
    }

    // --- multiply/divide ----------------------------------------------------
    case Opcode::kMul:
    case Opcode::kMadd:
    case Opcode::kMsub: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        Value *bv = read(2);
        Value *acc = insn.opcode == Opcode::kMul ? c64(r, 0) : read(3);
        if (!w && insn.mul_signed && op(1).reg.width == 32 && op(2).reg.width == 32) {
            a = b.CreateSExt(trunc32(r, a), i64T(r));
            bv = b.CreateSExt(trunc32(r, bv), i64T(r));
        }
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
            acc = trunc32(r, acc);
        }
        Value *prod = b.CreateMul(a, bv);
        Value *res = insn.opcode == Opcode::kMsub ? b.CreateSub(acc, prod) : b.CreateAdd(prod, acc);
        write(0, res);
        return false;
    }
    case Opcode::kSmulh:
    case Opcode::kUmulh: {
        Value *a = read(1);
        Value *bv = read(2);
        Type *wy = intT(r, 128);
        Value *aw = insn.opcode == Opcode::kSmulh ? b.CreateSExt(a, wy) : b.CreateZExt(a, wy);
        Value *bw = insn.opcode == Opcode::kSmulh ? b.CreateSExt(bv, wy) : b.CreateZExt(bv, wy);
        Value *hi =
            b.CreateTrunc(b.CreateLShr(b.CreateMul(aw, bw), ConstantInt::get(wy, 64)), i64T(r));
        write(0, hi);
        return false;
    }
    case Opcode::kUdiv:
    case Opcode::kSdiv: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        Value *bv = read(2);
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
        }
        Value *zero = w ? (Value *)c32(r, 0) : (Value *)c64(r, 0);
        Value *one = w ? (Value *)c32(r, 1) : (Value *)c64(r, 1);
        /* AArch64 defines division by zero as 0 (and SDIV overflow as the
         * dividend), but a host `div` traps, and the IR udiv/sdiv itself is UB
         * for a zero divisor, so the divisor fed to the instruction has to be
         * neutralized instead of only selecting a result afterwards. */
        Value *iszero = b.CreateICmpEQ(bv, zero);
        Value *ovf = nullptr;
        if (insn.opcode == Opcode::kSdiv) {
            Value *minv = w ? (Value *)c32(r, 0x80000000u) : (Value *)c64(r, 0x8000000000000000ull);
            Value *neg1 = w ? (Value *)c32(r, 0xffffffffu) : (Value *)c64(r, 0xffffffffffffffffull);
            ovf = b.CreateAnd(b.CreateICmpEQ(a, minv), b.CreateICmpEQ(bv, neg1));
        }
        Value *guarded = ovf != nullptr ? b.CreateOr(iszero, ovf) : iszero;
        Value *safe_bv = b.CreateSelect(guarded, one, bv);
        Value *div = insn.opcode == Opcode::kUdiv ? b.CreateUDiv(a, safe_bv) : b.CreateSDiv(a, safe_bv);
        Value *res = b.CreateSelect(iszero, zero, div);
        if (ovf != nullptr) {
            Value *minv = w ? (Value *)c32(r, 0x80000000u) : (Value *)c64(r, 0x8000000000000000ull);
            res = b.CreateSelect(ovf, minv, res);
        }
        write(0, res);
        return false;
    }

    // --- carry arithmetic ---------------------------------------------------
    case Opcode::kAdc:
    case Opcode::kSbc: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        Value *bv = read(2);
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
        }
        Value *ci = carryIn(r, w ? i32T(r) : i64T(r));
        Value *res;
        if (insn.opcode == Opcode::kAdc) {
            res = b.CreateAdd(b.CreateAdd(a, bv), ci);
            if (insn.sets_flags) {
                auto fl = adcFlags(r, a, bv, w);
                setFlags(r, std::get<1>(fl), std::get<2>(fl), std::get<3>(fl), std::get<4>(fl));
            }
        } else {
            Value *nb = b.CreateXor(bv, w ? (Value *)c32(r, 0xffffffffu)
                                          : (Value *)c64(r, 0xffffffffffffffffull));
            res = b.CreateAdd(b.CreateAdd(a, nb), ci);
            if (insn.sets_flags) {
                auto fl = sbcFlags(r, a, bv, w);
                setFlags(r, std::get<1>(fl), std::get<2>(fl), std::get<3>(fl), std::get<4>(fl));
            }
        }
        write(0, res);
        return false;
    }

    // --- conditional select ------------------------------------------------
    case Opcode::kCsel:
    case Opcode::kCsinc:
    case Opcode::kCsinv:
    case Opcode::kCsneg: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        Value *bv = read(2);
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
        }
        Value *cond = evalCond(r, insn.cond);
        Value *alt;
        switch (insn.opcode) {
        case Opcode::kCsel:
            alt = bv;
            break;
        case Opcode::kCsinc:
            alt = b.CreateAdd(bv, w ? (Value *)c32(r, 1) : (Value *)c64(r, 1));
            break;
        case Opcode::kCsinv:
            alt = b.CreateNot(bv);
            break;
        default:
            alt = b.CreateNeg(bv);
            break;
        }
        write(0, b.CreateSelect(cond, a, alt));
        return false;
    }
    case Opcode::kCset:
    case Opcode::kCsetm:
    case Opcode::kCinc:
    case Opcode::kCinv:
    case Opcode::kCneg: {
        bool w = op(0).reg.width == 32;
        Value *cond = evalCond(r, insn.cond);
        Value *one = w ? (Value *)c32(r, 1) : (Value *)c64(r, 1);
        Value *zero = w ? (Value *)c32(r, 0) : (Value *)c64(r, 0);
        Value *all = w ? (Value *)c32(r, 0xffffffffu) : (Value *)c64(r, 0xffffffffffffffffull);
        Value *res;
        if (insn.opcode == Opcode::kCset) {
            res = b.CreateSelect(cond, one, zero);
        } else if (insn.opcode == Opcode::kCsetm) {
            res = b.CreateSelect(cond, all, zero);
        } else {
            Value *src = read(1);
            if (w)
                src = trunc32(r, src);
            if (insn.opcode == Opcode::kCinc)
                res = b.CreateSelect(cond, b.CreateAdd(src, one), src);
            else if (insn.opcode == Opcode::kCinv)
                res = b.CreateSelect(cond, b.CreateNot(src), src);
            else
                res = b.CreateSelect(cond, b.CreateNeg(src), src);
        }
        write(0, res);
        return false;
    }
    case Opcode::kCcmp:
    case Opcode::kCcmn: {
        bool w = op(0).reg.width == 32;
        Value *a = read(0);
        Value *bv = opValue(r, op(1), w);
        if (w) {
            a = trunc32(r, a);
            bv = trunc32(r, bv);
        }
        auto fl = addSubFlags(r, a, bv, w, insn.opcode == Opcode::kCcmp);
        uint64_t imm = op(2).imm & 0xf;
        Value *n2 = b.getInt1((imm >> 3) & 1);
        Value *z2 = b.getInt1((imm >> 2) & 1);
        Value *c2 = b.getInt1((imm >> 1) & 1);
        Value *v2 = b.getInt1(imm & 1);
        Value *cond = evalCond(r, insn.cond);
        setFlags(
            r, b.CreateSelect(cond, std::get<0>(fl), n2), b.CreateSelect(cond, std::get<1>(fl), z2),
            b.CreateSelect(cond, std::get<2>(fl), c2), b.CreateSelect(cond, std::get<3>(fl), v2));
        return false;
    }

    // --- clz / rbit / rev ---------------------------------------------------
    case Opcode::kPacga: {
        /* Generic-key PAC: a helper returns PACGA(Xn, Xm)<63:32> (low half zero). The
         * modifier operand may be SP (Rm == 11111) and read() resolves it. */
        if (n != 3 || op(0).kind != OperandKind::kReg || op(1).kind != OperandKind::kReg ||
            op(2).kind != OperandKind::kReg)
            return true;
        Function *f = declFn(r, "xlt_pacga", i64T(r), {i64T(r), i64T(r)});
        write(0, b.CreateCall(f, {read(1), read(2)}));
        return false;
    }
    case Opcode::kClz:
    case Opcode::kCls:
    case Opcode::kRbit:
    case Opcode::kRev: {
        bool w = op(0).reg.width == 32;
        Type *ty = w ? i32T(r) : i64T(r);
        Value *a = read(1);
        if (w)
            a = trunc32(r, a);
        Value *res;
        if (insn.opcode == Opcode::kClz) {
            res = b.CreateCall(Intrinsic::getDeclaration(r.M, Intrinsic::ctlz, {ty}),
                               {a, b.getFalse()});
        } else if (insn.opcode == Opcode::kCls) {
            Value *shifted = b.CreateAShr(a, ConstantInt::get(ty, 1));
            Value *xored = b.CreateXor(a, shifted);
            Value *shifted_up = b.CreateShl(xored, ConstantInt::get(ty, 1));
            Value *lz = b.CreateCall(Intrinsic::getDeclaration(r.M, Intrinsic::ctlz, {ty}),
                                     {shifted_up, b.getFalse()});
            Value *max_cls = ConstantInt::get(ty, w ? 31 : 63);
            Value *is_zero = b.CreateICmpEQ(shifted_up, ConstantInt::get(ty, 0));
            res = b.CreateSelect(is_zero, max_cls, lz);
        } else if (insn.opcode == Opcode::kRbit) {
            res = b.CreateCall(Intrinsic::getDeclaration(r.M, Intrinsic::bitreverse, {ty}), {a});
        } else {
            res = b.CreateCall(Intrinsic::getDeclaration(r.M, Intrinsic::bswap, {ty}), {a});
        }
        write(0, res);
        return false;
    }
    case Opcode::kRev16: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        if (w)
            a = trunc32(r, a);
        uint64_t maskv = w ? 0x00ff00ffull : 0x00ff00ff00ff00ffull;
        Value *mask = w ? (Value *)c32(r, (uint32_t)maskv) : (Value *)c64(r, maskv);
        Value *sh = w ? (Value *)c32(r, 8) : (Value *)c64(r, 8);
        write(0, b.CreateOr(b.CreateShl(b.CreateAnd(a, mask), sh),
                            b.CreateAnd(b.CreateLShr(a, sh), mask)));
        return false;
    }
    case Opcode::kRev32: {
        bool w = op(0).reg.width == 32;
        Value *a = read(1);
        if (w) {
            a = trunc32(r, a);
            write(0,
                  b.CreateCall(Intrinsic::getDeclaration(r.M, Intrinsic::bswap, {i32T(r)}), {a}));
        } else {
            /* rev32 reverses the bytes inside each 32-bit half (the halves stay put). */
            Value *lo = b.CreateAnd(a, c64(r, 0xffffffffull));
            Value *hi = b.CreateLShr(a, c64(r, 32));
            Function *sw32 = Intrinsic::getDeclaration(r.M, Intrinsic::bswap, {i32T(r)});
            Value *rlo = b.CreateCall(sw32, {b.CreateTrunc(lo, i32T(r))});
            Value *rhi = b.CreateCall(sw32, {b.CreateTrunc(hi, i32T(r))});
            write(0, b.CreateOr(b.CreateZExt(rlo, i64T(r)),
                                b.CreateShl(b.CreateZExt(rhi, i64T(r)), c64(r, 32))));
        }
        return false;
    }

    // --- exclusive / acquire-release -----------------------------------------
    case Opcode::kLdxr:
    case Opcode::kLdaxr: {
        Value *addr = exclusiveAddress(r, insn);
        unsigned size = insn.access_width;
        if (!size)
            size = is_reg(0) && op(0).reg.width == 32 ? 4 : 8;
        if (!addr)
            return false;
        emitAlignFaultCheck(r, addr, size, pc);
        Value *v = emitLoad(r, addr, size);
        if (size < 8)
            v = b.CreateZExt(v, i64T(r));
        if (r.mmu_on) {
            clearStlbCache(r);
            Function *f = declFn(r, "xlt_mmu_excl_reserve_val", r.B.getVoidTy(),
                                 {i64T(r), i32T(r), i64T(r), i64T(r)});
            b.CreateCall(f, {addr, c32(r, size), v, c64(r, 0)});
        } else {
            emitExclusiveReserve(r, addr, size);
        }
        if (insn.opcode == Opcode::kLdaxr)
            b.CreateFence(AtomicOrdering::Acquire);
        write(0, v);
        return false;
    }
    case Opcode::kLdxp:
    case Opcode::kLdaxp: {
        Value *addr = exclusiveAddress(r, insn);
        unsigned size = insn.access_width;
        if (!size)
            size = is_reg(0) && op(0).reg.width == 32 ? 4 : 8;
        if (!addr || n < 3)
            return false;
        if (r.mmu_on) {
            /* Single-copy atomic 64/128-bit pair load + exclusive reservation so concurrent
             * STLXP/CASP on a peer vCPU can never produce a torn (v0, v1) pair. */
            clearStlbCache(r);
            AllocaInst *s0 = ensureSlowVal(r);
            AllocaInst *s1 = ensureSlowVal2(r);
            Function *f = declFn(r, "xlt_mmu_ldxp", i32T(r),
                                 {i64T(r), i64T(r), i32T(r), ptrT(r), ptrT(r)});
            Value *faulted = b.CreateCall(f, {c64(r, pc), addr, c32(r, size), s0, s1});
            BasicBlock *faultbb = BasicBlock::Create(r.C, "ldxp.fault", r.F);
            BasicBlock *okbb = BasicBlock::Create(r.C, "ldxp.ok", r.F);
            createWeightedBr(r, b.CreateICmpNE(faulted, c32(r, 0)), faultbb, okbb, false);
            b.SetInsertPoint(faultbb);
            emitExit(r, c64(r, pc));
            b.SetInsertPoint(okbb);
            Value *v0 = b.CreateAlignedLoad(i64T(r), s0, Align(8));
            Value *v1 = b.CreateAlignedLoad(i64T(r), s1, Align(8));
            if (insn.opcode == Opcode::kLdaxp)
                b.CreateFence(AtomicOrdering::Acquire);
            write(0, v0);
            write(1, v1);
            return false;
        }
        emitAlignFaultCheck(r, addr, size * 2, pc);
        Value *v0 = emitLoad(r, addr, size);
        Value *v1 = emitLoad(r, b.CreateAdd(addr, c64(r, size)), size);
        if (size < 8) {
            v0 = b.CreateZExt(v0, i64T(r));
            v1 = b.CreateZExt(v1, i64T(r));
        }
        emitExclusiveReserve(r, addr, size * 2);
        if (insn.opcode == Opcode::kLdaxp)
            b.CreateFence(AtomicOrdering::Acquire);
        write(0, v0);
        write(1, v1);
        return false;
    }
    case Opcode::kStxr:
    case Opcode::kStlxr: {
        Value *addr = exclusiveAddress(r, insn);
        unsigned size = insn.access_width;
        if (!size)
            size = is_reg(1) && op(1).reg.width == 32 ? 4 : 8;
        if (!addr || n < 3)
            return false;
        if (r.mmu_on) {
            clearStlbCache(r);
            Function *f = declFn(r, "xlt_mmu_stxr", i32T(r),
                                 {i64T(r), i64T(r), i32T(r), i64T(r)});
            Value *res = b.CreateCall(f, {c64(r, pc), addr, c32(r, size), read(1)});
            Value *faulted = b.CreateICmpEQ(res, c32(r, 2));
            BasicBlock *faultbb = BasicBlock::Create(r.C, "stxr.fault", r.F);
            BasicBlock *contbb = BasicBlock::Create(r.C, "stxr.cont", r.F);
            createWeightedBr(r, faulted, faultbb, contbb, false);
            b.SetInsertPoint(faultbb);
            emitExit(r, c64(r, pc));
            b.SetInsertPoint(contbb);
            write(0, b.CreateZExt(res, i64T(r)));
            return false;
        }
        Value *status = emitExclusiveClaim(r, addr, size, false);
        Value *ok = b.CreateICmpNE(status, c32(r, 0));
        BasicBlock *okbb = BasicBlock::Create(r.C, "x.ok", r.F);
        BasicBlock *failbb = BasicBlock::Create(r.C, "x.fail", r.F);
        BasicBlock *donebb = BasicBlock::Create(r.C, "x.done", r.F);
        b.CreateCondBr(ok, okbb, failbb);
        b.SetInsertPoint(okbb);
        /* The monitor passed: the architecture guarantees the alignment fault. */
        emitAlignFaultCheck(r, addr, size, pc, true);
        emitStore(r, addr, read(1), size, false);
        /* A successful store-exclusive is a store: it must invalidate other PEs' monitors on
         * this block (QEMU checks the monitor value on STXR; xlt relies on invalidation).
         * emitStore's gated notify cannot be used here: STXR's claim has already cleared this
         * vCPU's reservation, so xlt_excl_active may read 0 and skip the peer hook. */
        {
            Function *inv =
                declFn(r, "xlt_excl_invalidate", r.B.getVoidTy(), {i64T(r), i64T(r)});
            r.B.CreateCall(inv, {addr, c64(r, size)});
        }
        BasicBlock *okend = b.GetInsertBlock();
        b.CreateBr(donebb);
        b.SetInsertPoint(failbb);
        b.CreateBr(donebb);
        b.SetInsertPoint(donebb);
        PHINode *result = b.CreatePHI(i32T(r), 2);
        result->addIncoming(c32(r, 0), okend);
        result->addIncoming(c32(r, 1), failbb);
        write(0, b.CreateZExt(result, i64T(r)));
        return false;
    }
    case Opcode::kStxp:
    case Opcode::kStlxp: {
        Value *addr = exclusiveAddress(r, insn);
        unsigned size = insn.access_width;
        if (!size)
            size = is_reg(1) && op(1).reg.width == 32 ? 4 : 8;
        if (!addr || n < 4)
            return false;
        if (r.mmu_on) {
            clearStlbCache(r);
            Function *f = declFn(r, "xlt_mmu_stxp", i32T(r),
                                 {i64T(r), i64T(r), i32T(r), i64T(r), i64T(r)});
            Value *res = b.CreateCall(f, {c64(r, pc), addr, c32(r, size), read(1), read(2)});
            Value *faulted = b.CreateICmpEQ(res, c32(r, 2));
            BasicBlock *faultbb = BasicBlock::Create(r.C, "stxp.fault", r.F);
            BasicBlock *contbb = BasicBlock::Create(r.C, "stxp.cont", r.F);
            createWeightedBr(r, faulted, faultbb, contbb, false);
            b.SetInsertPoint(faultbb);
            emitExit(r, c64(r, pc));
            b.SetInsertPoint(contbb);
            write(0, b.CreateZExt(res, i64T(r)));
            return false;
        }
        Value *status = emitExclusiveClaim(r, addr, size, true);
        Value *ok = b.CreateICmpNE(status, c32(r, 0));
        BasicBlock *okbb = BasicBlock::Create(r.C, "x.ok", r.F);
        BasicBlock *failbb = BasicBlock::Create(r.C, "x.fail", r.F);
        BasicBlock *donebb = BasicBlock::Create(r.C, "x.done", r.F);
        b.CreateCondBr(ok, okbb, failbb);
        b.SetInsertPoint(okbb);
        emitAlignFaultCheck(r, addr, size * 2, pc, true);
        emitStore(r, addr, read(1), size, false);
        emitStore(r, b.CreateAdd(addr, c64(r, size)), read(2), size, false);
        {
            Function *inv =
                declFn(r, "xlt_excl_invalidate", r.B.getVoidTy(), {i64T(r), i64T(r)});
            r.B.CreateCall(inv, {addr, c64(r, size * 2)});
        }
        BasicBlock *okend = b.GetInsertBlock();
        b.CreateBr(donebb);
        b.SetInsertPoint(failbb);
        b.CreateBr(donebb);
        b.SetInsertPoint(donebb);
        PHINode *result = b.CreatePHI(i32T(r), 2);
        result->addIncoming(c32(r, 0), okend);
        result->addIncoming(c32(r, 1), failbb);
        write(0, b.CreateZExt(result, i64T(r)));
        return false;
    }
    case Opcode::kLdar:
    case Opcode::kLdapr: {
        Value *addr = exclusiveAddress(r, insn);
        unsigned size = insn.access_width;
        if (!size)
            size = is_reg(0) && op(0).reg.width == 32 ? 4 : 8;
        if (!addr)
            return false;
        Value *v = emitLoad(r, addr, size);
        b.CreateFence(AtomicOrdering::Acquire);
        if (size < 8)
            v = b.CreateZExt(v, i64T(r));
        write(0, v);
        return false;
    }
    case Opcode::kStlr: {
        Value *addr = exclusiveAddress(r, insn);
        unsigned size = insn.access_width;
        if (!size)
            size = is_reg(0) && op(0).reg.width == 32 ? 4 : 8;
        if (!addr)
            return false;
        b.CreateFence(AtomicOrdering::Release);
        emitStore(r, addr, read(0), size);
        /* ARMv8 STLR followed by LDAR is sequentially consistent; x86-64 TSO needs a
         * full fence after STLR to prevent StoreLoad reordering with a subsequent LDAR. */
        b.CreateFence(AtomicOrdering::SequentiallyConsistent);
        return false;
    }
    case Opcode::kClrex:
        emitExclusiveClear(r);
        return false;
    case Opcode::kLseAt: {
        Value *addr = exclusiveAddress(r, insn);
        const unsigned size = insn.access_width;
        if (addr == nullptr || size == 0 || n < 3)
            return false;
        emitAlignFaultCheck(r, addr, size, pc);
        if (insn.lse_order != 0) {
            Function *fence = declFn(r, "xlt_lse_fence", b.getVoidTy(), {i32T(r)});
            b.CreateCall(fence, {c32(r, insn.lse_order)});
        }
        /* M1.32cg (t171): one host atomic replaces the emitLoad -> xlt_lse_op -> emitStore
         * sequence, so a concurrent LSE access from another vCPU cannot be lost.  The helper
         * delivers guest faults itself; a non-zero return exits the block to the dispatcher. */
        AllocaInst *old_slot = ensureSlowVal(r);
        Function *f = declFn(r, "xlt_lse_atomic_rmw", i32T(r),
                             {i64T(r), i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), ptrT(r)});
        Value *faulted = b.CreateCall(f, {addr, c32(r, size), c32(r, insn.lse_op),
                                          c32(r, insn.lse_order), read(0), c64(r, r.cur_insn_pc),
                                          old_slot});
        BasicBlock *faultbb = BasicBlock::Create(r.C, "lse.fault", r.F);
        BasicBlock *okbb = BasicBlock::Create(r.C, "lse.ok", r.F);
        createWeightedBr(r, b.CreateICmpNE(faulted, c32(r, 0)), faultbb, okbb, false);
        b.SetInsertPoint(faultbb);
        emitExit(r, c64(r, r.cur_insn_pc));
        b.SetInsertPoint(okbb);
        Value *old64 = b.CreateAlignedLoad(i64T(r), old_slot, Align(8));
        if (op(2).kind == OperandKind::kReg && op(2).reg.valid() && !op(2).reg.is_zero())
            write(2, old64);
        if (insn.lse_order != 0) {
            Function *fence = declFn(r, "xlt_lse_fence", b.getVoidTy(), {i32T(r)});
            b.CreateCall(fence, {c32(r, insn.lse_order)});
        }
        return false;
    }
    case Opcode::kLseCas: {
        Value *addr = exclusiveAddress(r, insn);
        const unsigned size = insn.access_width;
        if (addr == nullptr || size == 0 || n < 3)
            return false;
        emitAlignFaultCheck(r, addr, size, pc);
        if (insn.lse_order != 0) {
            Function *fence = declFn(r, "xlt_lse_fence", b.getVoidTy(), {i32T(r)});
            b.CreateCall(fence, {c32(r, insn.lse_order)});
        }
        AllocaInst *old_slot = ensureSlowVal(r);
        Function *f = declFn(r, "xlt_lse_atomic_cas", i32T(r),
                             {i64T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), ptrT(r)});
        Value *faulted = b.CreateCall(f, {addr, c32(r, size), c32(r, insn.lse_order), read(0),
                                          read(1), c64(r, r.cur_insn_pc), old_slot});
        BasicBlock *faultbb = BasicBlock::Create(r.C, "cas.fault", r.F);
        BasicBlock *okbb = BasicBlock::Create(r.C, "cas.ok", r.F);
        createWeightedBr(r, b.CreateICmpNE(faulted, c32(r, 0)), faultbb, okbb, false);
        b.SetInsertPoint(faultbb);
        emitExit(r, c64(r, r.cur_insn_pc));
        b.SetInsertPoint(okbb);
        Value *old64 = b.CreateAlignedLoad(i64T(r), old_slot, Align(8));
        write(0, old64);
        if (insn.lse_order != 0) {
            Function *fence = declFn(r, "xlt_lse_fence", b.getVoidTy(), {i32T(r)});
            b.CreateCall(fence, {c32(r, insn.lse_order)});
        }
        return false;
    }
    case Opcode::kLseCasP: {
        Value *addr = exclusiveAddress(r, insn);
        const unsigned size = insn.access_width; /* bytes per half: 4 or 8 */
        if (addr == nullptr || size == 0 || n != 5)
            return false;
        emitAlignFaultCheck(r, addr, 2 * size, pc);
        if (insn.lse_order != 0) {
            Function *fence = declFn(r, "xlt_lse_fence", b.getVoidTy(), {i32T(r)});
            b.CreateCall(fence, {c32(r, insn.lse_order)});
        }
        /* M1.32cg (t171): the pair compare-swap is a single-copy atomic 2*size access;
         * the 16-byte case uses the host's cmpxchg16b (see lse_host_cas16). */
        AllocaInst *old_slot = ensureSlowVal(r);
        AllocaInst *old2_slot = ensureSlowVal2(r);
        Function *f = declFn(r, "xlt_lse_atomic_casp", i32T(r),
                             {i64T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              i64T(r), ptrT(r), ptrT(r)});
        Value *faulted = b.CreateCall(f, {addr, c32(r, size), c32(r, insn.lse_order), read(0),
                                          read(1), read(2), read(3), c64(r, r.cur_insn_pc),
                                          old_slot, old2_slot});
        BasicBlock *faultbb = BasicBlock::Create(r.C, "casp.fault", r.F);
        BasicBlock *okbb = BasicBlock::Create(r.C, "casp.ok", r.F);
        createWeightedBr(r, b.CreateICmpNE(faulted, c32(r, 0)), faultbb, okbb, false);
        b.SetInsertPoint(faultbb);
        emitExit(r, c64(r, r.cur_insn_pc));
        b.SetInsertPoint(okbb);
        Value *oldlo64 = b.CreateAlignedLoad(i64T(r), old_slot, Align(8));
        Value *oldhi64 = b.CreateAlignedLoad(i64T(r), old2_slot, Align(8));
        write(0, oldlo64);
        write(1, oldhi64);
        if (insn.lse_order != 0) {
            Function *fence = declFn(r, "xlt_lse_fence", b.getVoidTy(), {i32T(r)});
            b.CreateCall(fence, {c32(r, insn.lse_order)});
        }
        return false;
    }
    case Opcode::kLse: {
        if (r.mmu_on) {
            emitFallbackToP2(r, pc);
            return true;
        }
        Function *f = declFn(r, "xlt_lse_unsupported", b.getVoidTy(), {i64T(r), i64T(r)}, true);
        b.CreateCall(f, {c64(r, pc), c64(r, insn.raw)});
        b.CreateUnreachable();
        return true;
    }

    // --- loads/stores -------------------------------------------------------
    case Opcode::kStzero: {
        Value *addr = exclusiveAddress(r, insn);
        if (addr == nullptr)
            return false;
        for (unsigned off = 0; off < insn.access_width; off += 8)
            emitStore(r, b.CreateAdd(addr, c64(r, off)), c64(r, 0), 8, false);
        emitExit(r, c64(r, pc + 4));
        return true;
    }
    case Opcode::kFmov: {
        if (n != 2)
            return false;
        if (op(0).kind == OperandKind::kVec && op(1).kind == OperandKind::kReg) {
            writeFp(r, op(0), read(1));
            return false;
        }
        if (op(0).kind == OperandKind::kReg && op(1).kind == OperandKind::kVec) {
            writeRegRef(r, op(0).reg, readFp(r, op(1)));
            return false;
        }
        if (op(0).kind == OperandKind::kVec && op(1).kind == OperandKind::kVec) {
            /* Scalar FP register copy: low lane only, upper bits zeroed. */
            writeFp(r, op(0), readFp(r, op(1)));
            return false;
        }
        if (op(0).kind == OperandKind::kVec && op(1).kind == OperandKind::kImm) {
            Function *f = declFn(r, "xlt_fp_fmov_imm", i64T(r), {i64T(r), i32T(r)});
            writeFp(r, op(0), b.CreateCall(f, {c64(r, op(1).imm), c32(r, fpPrec(op(0).vec_width))}));
            return false;
        }
        return false;
    }
    case Opcode::kScvtf:
    case Opcode::kUcvtf: {
        const uint32_t fbits =
            (n == 3 && op(2).kind == OperandKind::kImm) ? static_cast<uint32_t>(op(2).imm) : 0u;
        Function *f =
            declFn(r, "xlt_fp_from_fixed", i64T(r), {i64T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
        if (insn.vec_scalar) {
            const uint32_t bits = insn.access_width * 8u;
            Value *v = b.CreateCall(f, {readFp(r, op(1)), c32(r, insn.opcode == Opcode::kScvtf),
                                        c32(r, bits), c32(r, fpPrec(insn.access_width)),
                                        c32(r, fbits)});
            writeFp(r, op(0), v);
            flushFpFlags(r);
            return false;
        }
        if ((n != 2 && n != 3) || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kReg)
            return false;
        Value *v = b.CreateCall(f, {read(1), c32(r, insn.opcode == Opcode::kScvtf),
                                    c32(r, op(1).reg.width), c32(r, fpPrec(op(0).vec_width)),
                                    c32(r, fbits)});
        writeFp(r, op(0), v);
        flushFpFlags(r);
        return false;
    }
    case Opcode::kFcvtzs:
    case Opcode::kFcvtzu: {
        const uint32_t rmode = insn.vec_op;
        const uint32_t fbits =
            (n == 3 && op(2).kind == OperandKind::kImm) ? static_cast<uint32_t>(op(2).imm) : 0u;
        Function *f = declFn(r, rmode != 0 ? "xlt_fp_to_int_rmode" : "xlt_fp_to_fixed", i64T(r),
                             {i64T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
        const uint32_t arg4 = rmode != 0 ? rmode : fbits;
        if (insn.vec_scalar) {
            const uint32_t bits = insn.access_width * 8u;
            Value *v = b.CreateCall(f, {readFp(r, op(1)), c32(r, fpPrec(insn.access_width)),
                                        c32(r, insn.opcode == Opcode::kFcvtzs), c32(r, bits),
                                        c32(r, arg4)});
            writeFp(r, op(0), v);
            flushFpFlags(r);
            return false;
        }
        if ((n != 2 && n != 3) || op(0).kind != OperandKind::kReg || op(1).kind != OperandKind::kVec)
            return false;
        Value *v =
            b.CreateCall(f, {readFp(r, op(1)), c32(r, fpPrec(op(1).vec_width)),
                             c32(r, insn.opcode == Opcode::kFcvtzs), c32(r, op(0).reg.width),
                             c32(r, arg4)});
        writeRegRef(r, op(0).reg, v);
        flushFpFlags(r);
        return false;
    }
    case Opcode::kFcvt: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_fp_convert", i64T(r), {i64T(r), i32T(r), i32T(r), i32T(r)});
        Value *fpcr32 = getFpcr(r);
        if (insn.vec_lanes) {
            if (op(0).vec_width == 4 && op(1).vec_width == 8) {
                Value *slo = getVlo(r, op(1).vec);
                Value *shi = getVhi(r, op(1).vec);
                Value *r0 = b.CreateAnd(b.CreateCall(f, {slo, c32(r, 1), c32(r, 0), fpcr32}),
                                        c64(r, 0xffffffffull));
                Value *r1 = b.CreateAnd(b.CreateCall(f, {shi, c32(r, 1), c32(r, 0), fpcr32}),
                                        c64(r, 0xffffffffull));
                Value *packed = b.CreateOr(r0, b.CreateShl(r1, c64(r, 32)));
                if (insn.vec_upper) {
                    setVec(r, op(0).vec, getVlo(r, op(0).vec), packed);
                } else {
                    setVec(r, op(0).vec, packed, c64(r, 0));
                }
                flushFpFlags(r);
                return false;
            }
            if (op(0).vec_width == 2 && op(1).vec_width == 4) {
                /* FCVTN/FCVTN2 Vd.4H/8H, Vn.4S */
                Value *slo = getVlo(r, op(1).vec);
                Value *shi = getVhi(r, op(1).vec);
                Value *h0 = b.CreateAnd(b.CreateCall(f, {b.CreateAnd(slo, c64(r, 0xffffffffull)),
                                                         c32(r, 0), c32(r, 2), fpcr32}),
                                        c64(r, 0xffffull));
                Value *h1 = b.CreateAnd(b.CreateCall(f, {b.CreateLShr(slo, c64(r, 32)),
                                                         c32(r, 0), c32(r, 2), fpcr32}),
                                        c64(r, 0xffffull));
                Value *h2 = b.CreateAnd(b.CreateCall(f, {b.CreateAnd(shi, c64(r, 0xffffffffull)),
                                                         c32(r, 0), c32(r, 2), fpcr32}),
                                        c64(r, 0xffffull));
                Value *h3 = b.CreateAnd(b.CreateCall(f, {b.CreateLShr(shi, c64(r, 32)),
                                                         c32(r, 0), c32(r, 2), fpcr32}),
                                        c64(r, 0xffffull));
                Value *packed = b.CreateOr(
                    b.CreateOr(h0, b.CreateShl(h1, c64(r, 16))),
                    b.CreateOr(b.CreateShl(h2, c64(r, 32)), b.CreateShl(h3, c64(r, 48))));
                if (insn.vec_upper) {
                    setVec(r, op(0).vec, getVlo(r, op(0).vec), packed);
                } else {
                    setVec(r, op(0).vec, packed, c64(r, 0));
                }
                flushFpFlags(r);
                return false;
            }
            if (op(0).vec_width == 4 && op(1).vec_width == 2) {
                /* FCVTL/FCVTL2 Vd.4S, Vn.4H/8H */
                Value *src = insn.vec_upper ? getVhi(r, op(1).vec) : getVlo(r, op(1).vec);
                Value *s0 = b.CreateAnd(b.CreateCall(f, {b.CreateAnd(src, c64(r, 0xffffull)),
                                                         c32(r, 2), c32(r, 0), fpcr32}),
                                        c64(r, 0xffffffffull));
                Value *s1 = b.CreateAnd(
                    b.CreateCall(f, {b.CreateAnd(b.CreateLShr(src, c64(r, 16)), c64(r, 0xffffull)),
                                     c32(r, 2), c32(r, 0), fpcr32}),
                    c64(r, 0xffffffffull));
                Value *s2 = b.CreateAnd(
                    b.CreateCall(f, {b.CreateAnd(b.CreateLShr(src, c64(r, 32)), c64(r, 0xffffull)),
                                     c32(r, 2), c32(r, 0), fpcr32}),
                    c64(r, 0xffffffffull));
                Value *s3 = b.CreateAnd(
                    b.CreateCall(f, {b.CreateLShr(src, c64(r, 48)), c32(r, 2), c32(r, 0), fpcr32}),
                    c64(r, 0xffffffffull));
                setVec(r, op(0).vec, b.CreateOr(s0, b.CreateShl(s1, c64(r, 32))),
                       b.CreateOr(s2, b.CreateShl(s3, c64(r, 32))));
                flushFpFlags(r);
                return false;
            }
            Value *src = insn.vec_upper ? getVhi(r, op(1).vec) : getVlo(r, op(1).vec);
            Value *d0 = b.CreateCall(f, {b.CreateAnd(src, c64(r, 0xffffffffull)), c32(r, 0),
                                         c32(r, 1), fpcr32});
            Value *d1 = b.CreateCall(f, {b.CreateLShr(src, c64(r, 32)), c32(r, 0), c32(r, 1),
                                         fpcr32});
            setVec(r, op(0).vec, d0, d1);
            flushFpFlags(r);
            return false;
        }
        writeFp(r, op(0),
                b.CreateCall(f, {readFp(r, op(1)), c32(r, fpPrec(op(1).vec_width)),
                                 c32(r, fpPrec(op(0).vec_width)), fpcr32}));
        flushFpFlags(r);
        return false;
    }
    case Opcode::kFadd:
    case Opcode::kFsub:
    case Opcode::kFmul:
    case Opcode::kFdiv:
    case Opcode::kFmin:
    case Opcode::kFmax:
    case Opcode::kFminnm:
    case Opcode::kFmaxnm:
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
    case Opcode::kFrint64x: {
        const bool binary = insn.opcode == Opcode::kFadd || insn.opcode == Opcode::kFsub ||
                            insn.opcode == Opcode::kFmul || insn.opcode == Opcode::kFdiv ||
                            insn.opcode == Opcode::kFmin || insn.opcode == Opcode::kFmax ||
                            insn.opcode == Opcode::kFminnm || insn.opcode == Opcode::kFmaxnm;
        if ((binary && n != 3) || (!binary && n != 2) || op(0).kind != OperandKind::kVec)
            return false;
        const uint32_t fop = insn.opcode == Opcode::kFadd    ? 0
                             : insn.opcode == Opcode::kFsub  ? 1
                             : insn.opcode == Opcode::kFmul  ? 2
                             : insn.opcode == Opcode::kFdiv  ? 3
                             : insn.opcode == Opcode::kFabs  ? 4
                             : insn.opcode == Opcode::kFneg  ? 5
                             : insn.opcode == Opcode::kFsqrt ? 6
                             : insn.opcode == Opcode::kFmin  ? 7
                             : insn.opcode == Opcode::kFmax  ? 8
                             : insn.opcode == Opcode::kFminnm ? 9
                                                              : 10;
        if (insn.vec_lanes) {
            /* Whole-vector SIMD 2-reg misc: fabs/fneg are bit operations on every lane;
             * fsqrt/frint run the scalar helper once per lane. */
            const uint8_t eb = insn.operands[0].vec_width;
            const bool is64 = vec_is_64(insn.operands[0].vas);
            Value *lo = getVlo(r, insn.operands[1].vec);
            Value *hi = getVhi(r, insn.operands[1].vec);
            if (insn.opcode == Opcode::kFabs || insn.opcode == Opcode::kFneg) {
                const uint64_t mask = eb == 8   ? 0x8000000000000000ULL
                                      : eb == 2 ? 0x8000800080008000ULL
                                                : 0x8000000080000000ULL;
                if (insn.opcode == Opcode::kFneg) {
                    lo = r.B.CreateXor(lo, c64(r, mask));
                    hi = is64 ? c64(r, 0) : r.B.CreateXor(hi, c64(r, mask));
                } else {
                    lo = r.B.CreateAnd(lo, c64(r, ~mask));
                    hi = is64 ? c64(r, 0) : r.B.CreateAnd(hi, c64(r, ~mask));
                }
            } else {
                const bool round =
                    insn.opcode >= Opcode::kFrinta && insn.opcode <= Opcode::kFrint64x;
                const uint32_t rop = insn.opcode == Opcode::kFrinta     ? 0
                                     : insn.opcode == Opcode::kFrintn   ? 1
                                     : insn.opcode == Opcode::kFrintp   ? 2
                                     : insn.opcode == Opcode::kFrintm   ? 3
                                     : insn.opcode == Opcode::kFrintz   ? 4
                                     : insn.opcode == Opcode::kFrint32z ? 6
                                     : insn.opcode == Opcode::kFrint32x ? 7
                                     : insn.opcode == Opcode::kFrint64z ? 8
                                     : insn.opcode == Opcode::kFrint64x ? 9
                                                                        : 5;
                const uint32_t prec = fpPrec(eb);
                Function *f = round ? declFn(r, "xlt_fp_round", i64T(r), {i32T(r), i64T(r), i32T(r), i32T(r)})
                                    : declFn(r, "xlt_fp_unary", i64T(r), {i32T(r), i64T(r), i32T(r), i32T(r)});
                auto lane = [&](Value *x) -> Value * {
                    const uint32_t op0 = round ? rop : 6; /* 6 = fsqrt */
                    return b.CreateCall(f, {c32(r, op0), x, c32(r, prec), getFpcr(r)});
                };
                if (eb == 8) {
                    lo = lane(lo);
                    hi = is64 ? c64(r, 0) : lane(hi);
                } else if (eb == 2) {
                    auto four = [&](Value *x) -> Value * {
                        Value *acc = c64(r, 0);
                        for (unsigned i = 0; i < 4; ++i) {
                            Value *lx = i == 0 ? x : r.B.CreateLShr(x, c64(r, i * 16));
                            Value *lv = r.B.CreateAnd(lx, c64(r, 0xffffULL));
                            Value *rv = r.B.CreateAnd(lane(lv), c64(r, 0xffffULL));
                            if (i != 0)
                                rv = r.B.CreateShl(rv, c64(r, i * 16));
                            acc = r.B.CreateOr(acc, rv);
                        }
                        return acc;
                    };
                    lo = four(lo);
                    hi = is64 ? c64(r, 0) : four(hi);
                } else {
                    const uint64_t m32 = 0xffffffffULL;
                    auto two = [&](Value *x) -> Value * {
                        Value *l0 = r.B.CreateAnd(x, c64(r, m32));
                        Value *l1 = r.B.CreateLShr(x, c64(r, 32));
                        Value *r0 = r.B.CreateAnd(lane(l0), c64(r, m32));
                        Value *r1 = r.B.CreateAnd(lane(l1), c64(r, m32));
                        return r.B.CreateOr(r0, r.B.CreateShl(r1, c64(r, 32)));
                    };
                    lo = two(lo);
                    hi = is64 ? c64(r, 0) : two(hi);
                }
            }
            setVec(r, insn.operands[0].vec, lo, hi);
            return false;
        }
        if (insn.opcode == Opcode::kFabs) {
            const uint64_t mask = op(0).vec_width == 8   ? ~(1ULL << 63)
                                  : op(0).vec_width == 4 ? 0x7fffffffULL
                                                         : 0x7fffULL;
            writeFp(r, op(0), b.CreateAnd(readFp(r, op(1)), c64(r, mask)));
            return false;
        }
        if (insn.opcode == Opcode::kFneg) {
            const uint64_t sign = op(0).vec_width == 8   ? (1ULL << 63)
                                  : op(0).vec_width == 4 ? (1ULL << 31)
                                                         : (1ULL << 15);
            const uint64_t mask = op(0).vec_width == 8   ? ~0ULL
                                  : op(0).vec_width == 4 ? 0xffffffffULL
                                                         : 0xffffULL;
            writeFp(r, op(0), b.CreateAnd(b.CreateXor(readFp(r, op(1)), c64(r, sign)), c64(r, mask)));
            return false;
        }
        Value *v;
        if (insn.opcode >= Opcode::kFrinta && insn.opcode <= Opcode::kFrint64x) {
            const uint32_t rop = insn.opcode == Opcode::kFrinta     ? 0
                                 : insn.opcode == Opcode::kFrintn   ? 1
                                 : insn.opcode == Opcode::kFrintp   ? 2
                                 : insn.opcode == Opcode::kFrintm   ? 3
                                 : insn.opcode == Opcode::kFrintz   ? 4
                                 : insn.opcode == Opcode::kFrint32z ? 6
                                 : insn.opcode == Opcode::kFrint32x ? 7
                                 : insn.opcode == Opcode::kFrint64z ? 8
                                 : insn.opcode == Opcode::kFrint64x ? 9
                                                                    : 5;
            Function *f = declFn(r, "xlt_fp_round", i64T(r), {i32T(r), i64T(r), i32T(r), i32T(r)});
            v = b.CreateCall(f, {c32(r, rop), readFp(r, op(1)), c32(r, fpPrec(op(0).vec_width)),
                                 getFpcr(r)});
        } else if (fop >= 7) {
            Function *f =
                declFn(r, "xlt_fp_minmax", i64T(r), {i32T(r), i64T(r), i64T(r), i32T(r), i32T(r)});
            v = b.CreateCall(f, {c32(r, fop - 7), readFp(r, op(1)), readFp(r, op(2)),
                                 c32(r, fpPrec(op(0).vec_width)), getFpcr(r)});
        } else if (binary && (op(0).vec_width == 4 || op(0).vec_width == 8)) {
            /* Fast path: when FPCR==0 and result is ordered (neither input nor output is NaN),
             * native IEEE-754 fadd/fsub/fmul/fdiv is bit-exact and avoids the C call. */
            const bool is_dbl = op(0).vec_width == 8;
            Type *fty = is_dbl ? Type::getDoubleTy(r.C) : Type::getFloatTy(r.C);
            Value *ra = readFp(r, op(1));
            Value *rb = readFp(r, op(2));
            Value *fa = b.CreateBitCast(is_dbl ? ra : trunc32(r, ra), fty);
            Value *fb = b.CreateBitCast(is_dbl ? rb : trunc32(r, rb), fty);
            Value *fres = fop == 0   ? b.CreateFAdd(fa, fb)
                          : fop == 1 ? b.CreateFSub(fa, fb)
                          : fop == 2 ? b.CreateFMul(fa, fb)
                                     : b.CreateFDiv(fa, fb);
            Value *fpcr = getFpcr(r);
            Value *fast_ok = b.CreateAnd(b.CreateICmpEQ(fpcr, c32(r, 0)),
                                         b.CreateFCmpORD(fres, fres));
            BasicBlock *fastbb = BasicBlock::Create(r.C, "fp.fast", r.F);
            BasicBlock *slowbb = BasicBlock::Create(r.C, "fp.slow", r.F);
            BasicBlock *mergebb = BasicBlock::Create(r.C, "fp.merge", r.F);
            createWeightedBr(r, fast_ok, fastbb, slowbb, true);

            b.SetInsertPoint(fastbb);
            Value *fbits = is_dbl ? b.CreateBitCast(fres, i64T(r))
                                  : zext32(r, b.CreateBitCast(fres, i32T(r)));
            b.CreateBr(mergebb);

            b.SetInsertPoint(slowbb);
            Function *f =
                declFn(r, "xlt_fp_binary", i64T(r), {i32T(r), i64T(r), i64T(r), i32T(r), i32T(r)});
            Value *sbits =
                b.CreateCall(f, {c32(r, fop), ra, rb, c32(r, fpPrec(op(0).vec_width)), fpcr});
            b.CreateBr(mergebb);

            b.SetInsertPoint(mergebb);
            PHINode *phi = b.CreatePHI(i64T(r), 2);
            phi->addIncoming(fbits, fastbb);
            phi->addIncoming(sbits, slowbb);
            v = phi;
        } else if (binary) {
            Function *f =
                declFn(r, "xlt_fp_binary", i64T(r), {i32T(r), i64T(r), i64T(r), i32T(r), i32T(r)});
            v = b.CreateCall(f, {c32(r, fop), readFp(r, op(1)), readFp(r, op(2)),
                                 c32(r, fpPrec(op(0).vec_width)), getFpcr(r)});
        } else {
            Function *f = declFn(r, "xlt_fp_unary", i64T(r), {i32T(r), i64T(r), i32T(r), i32T(r)});
            v = b.CreateCall(f, {c32(r, fop), readFp(r, op(1)), c32(r, fpPrec(op(0).vec_width)),
                                 getFpcr(r)});
        }
        writeFp(r, op(0), v);
        flushFpFlags(r);
        return false;
    }
    case Opcode::kFmadd:
    case Opcode::kFmsub:
    case Opcode::kFnmadd:
    case Opcode::kFnmsub: {
        /* ARM64 FP 4-register form (single rounding):
         *   FMADD:  +a + (+n)*m (0), FMSUB:  +a + (-n)*m (1),
         *   FNMADD: -a + (-n)*m (2), FNMSUB: -a + (+n)*m (3). */
        if (n != 4 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec || op(3).kind != OperandKind::kVec)
            return true;
        Value *fpcr32 = getFpcr(r);
        Value *dbl = c32(r, fpPrec(op(0).vec_width));
        Function *f = declFn(r, "xlt_fp_fma", i64T(r),
                             {i64T(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r)});
        const uint32_t fma_op = insn.opcode == Opcode::kFmadd    ? 0u
                                : insn.opcode == Opcode::kFmsub  ? 1u
                                : insn.opcode == Opcode::kFnmadd ? 2u
                                                                 : 3u;
        Value *v = b.CreateCall(f, {readFp(r, op(1)), readFp(r, op(2)), readFp(r, op(3)), dbl,
                                    c32(r, fma_op), fpcr32});
        writeFp(r, op(0), v);
        flushFpFlags(r);
        return false;
    }
    case Opcode::kFnmul: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Value *fpcr32 = getFpcr(r);
        Value *dbl = c32(r, fpPrec(op(0).vec_width));
        Function *bf =
            declFn(r, "xlt_fp_binary", i64T(r), {i32T(r), i64T(r), i64T(r), i32T(r), i32T(r)});
        Value *prod = b.CreateCall(bf, {c32(r, 2), readFp(r, op(1)), readFp(r, op(2)), dbl, fpcr32});
        Function *uf = declFn(r, "xlt_fp_unary", i64T(r), {i32T(r), i64T(r), i32T(r), i32T(r)});
        writeFp(r, op(0), b.CreateCall(uf, {c32(r, 5), prod, dbl, fpcr32}));
        flushFpFlags(r);
        return false;
    }
    case Opcode::kFcmp:
    case Opcode::kFcmpe: {
        if (n != 2 || op(0).kind != OperandKind::kVec ||
            (op(1).kind != OperandKind::kVec && op(1).kind != OperandKind::kImm))
            return false;
        Function *f = declFn(r, "xlt_fp_compare", i64T(r), {i64T(r), i64T(r), i32T(r)});
        Value *rhs = op(1).kind == OperandKind::kImm ? c64(r, 0) : readFp(r, op(1));
        Value *flags =
            b.CreateCall(f, {readFp(r, op(0)), rhs, c32(r, fpPrec(op(0).vec_width))});
        auto bit = [&](unsigned shift) {
            return b.CreateTrunc(b.CreateLShr(flags, c64(r, shift)), b.getInt1Ty());
        };
        setFlags(r, bit(3), bit(2), bit(1), bit(0));
        return false;
    }
    case Opcode::kFccmp:
    case Opcode::kFccmpe: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kImm)
            return false;
        Function *f = declFn(r, "xlt_fp_compare", i64T(r), {i64T(r), i64T(r), i32T(r)});
        Value *flags =
            b.CreateCall(f, {readFp(r, op(0)), readFp(r, op(1)), c32(r, fpPrec(op(0).vec_width))});
        auto bit = [&](unsigned shift) {
            return b.CreateTrunc(b.CreateLShr(flags, c64(r, shift)), b.getInt1Ty());
        };
        uint64_t imm = op(2).imm & 0xf;
        Value *cond = evalCond(r, insn.cond);
        setFlags(r, b.CreateSelect(cond, bit(3), b.getInt1((imm >> 3) & 1)),
                 b.CreateSelect(cond, bit(2), b.getInt1((imm >> 2) & 1)),
                 b.CreateSelect(cond, bit(1), b.getInt1((imm >> 1) & 1)),
                 b.CreateSelect(cond, bit(0), b.getInt1(imm & 1)));
        return false;
    }
    case Opcode::kFcsel: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Value *cond = evalCond(r, insn.cond);
        writeFp(r, op(0), b.CreateSelect(cond, readFp(r, op(1)), readFp(r, op(2))));
        return false;
    }
    case Opcode::kFjcvtzs: {
        Function *f = declFn(r, "xlt_fp_fjcvtzs", i64T(r), {i64T(r)});
        Value *packed = b.CreateCall(f, {readFp(r, op(1))});
        writeRegRef(r, op(0).reg, b.CreateAnd(packed, c64(r, 0xffffffffull)));
        Value *z = b.CreateTrunc(b.CreateLShr(packed, c64(r, 32)), b.getInt1Ty());
        setFlags(r, b.getFalse(), z, b.getFalse(), b.getFalse());
        flushFpFlags(r);
        return false;
    }
    case Opcode::kCfinv: {
        ensureFlags(r);
        setFlags(r, r.fl.n, r.fl.z, b.CreateNot(r.fl.c), r.fl.v);
        return false;
    }
    case Opcode::kAxflag: {
        ensureFlags(r);
        Value *nz = b.CreateOr(r.fl.z, r.fl.v);
        Value *nc = b.CreateAnd(r.fl.c, b.CreateNot(r.fl.v));
        setFlags(r, b.getFalse(), nz, nc, b.getFalse());
        return false;
    }
    case Opcode::kXaflag: {
        ensureFlags(r);
        Value *not_c = b.CreateNot(r.fl.c);
        Value *not_z = b.CreateNot(r.fl.z);
        Value *nn = b.CreateAnd(not_c, not_z);
        Value *nz = b.CreateAnd(r.fl.z, r.fl.c);
        Value *nc = b.CreateOr(r.fl.c, r.fl.z);
        Value *nv = b.CreateAnd(not_c, r.fl.z);
        setFlags(r, nn, nz, nc, nv);
        return false;
    }
    case Opcode::kSetf8:
    case Opcode::kSetf16: {
        ensureFlags(r);
        const unsigned msb = insn.opcode == Opcode::kSetf16 ? 15u : 7u;
        Value *val = read(0);
        Value *nbit = b.CreateTrunc(b.CreateLShr(val, c64(r, msb)), b.getInt1Ty());
        Value *zbit = b.CreateICmpEQ(b.CreateAnd(val, c64(r, (1ull << (msb + 1u)) - 1ull)), c64(r, 0));
        Value *m1 = b.CreateTrunc(b.CreateLShr(val, c64(r, msb + 1u)), b.getInt1Ty());
        Value *vbit = b.CreateXor(m1, nbit);
        setFlags(r, nbit, zbit, r.fl.c, vbit);
        return false;
    }
    case Opcode::kRmif: {
        ensureFlags(r);
        const unsigned rot = static_cast<unsigned>(op(1).imm) & 63u;
        const unsigned mask = static_cast<unsigned>(op(2).imm) & 0xfu;
        Value *val = read(0);
        Value *rotv = rot == 0 ? val
                               : b.CreateOr(b.CreateLShr(val, c64(r, rot)),
                                            b.CreateShl(val, c64(r, 64u - rot)));
        auto bit = [&](unsigned idx) {
            return b.CreateTrunc(b.CreateLShr(rotv, c64(r, idx)), b.getInt1Ty());
        };
        Value *nn = (mask & 8u) ? bit(3) : r.fl.n;
        Value *nz = (mask & 4u) ? bit(2) : r.fl.z;
        Value *nc = (mask & 2u) ? bit(1) : r.fl.c;
        Value *nv = (mask & 1u) ? bit(0) : r.fl.v;
        setFlags(r, nn, nz, nc, nv);
        return false;
    }
    case Opcode::kIns: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(0).vec_index < 0)
            return false;
        const unsigned width = op(0).vec_width;
        if (width == 0 || width > 8)
            return false;
        Value *lo = getVlo(r, op(0).vec);
        Value *hi = getVhi(r, op(0).vec);
        Value *src;
        if (op(1).kind == OperandKind::kVec) {
            if (op(1).vec_index < 0 || op(1).vec_width != width)
                return false;
            src = static_cast<unsigned>(op(1).vec_index) < (8 / width) ? getVlo(r, op(1).vec) : getVhi(r, op(1).vec);
            src = b.CreateLShr(src, c64(r, (op(1).vec_index % (8 / width)) * width * 8));
        } else {
            src = readRegRef(r, op(1).reg);
        }
        const unsigned lane_bits = width * 8;
        const uint64_t mask = width == 8 ? ~0ull : ((1ull << lane_bits) - 1ull);
        const unsigned shift = op(0).vec_index * lane_bits;
        src = b.CreateAnd(src, c64(r, mask));
        src = b.CreateShl(src, c64(r, shift % 64));
        Value *&dst = shift < 64 ? lo : hi;
        Value *clear = b.CreateAnd(dst, c64(r, ~(mask << (shift % 64))));
        dst = b.CreateOr(clear, src);
        setVec(r, op(0).vec, lo, hi);
        return false;
    }
    case Opcode::kUmov:
    case Opcode::kSmov: {
        if (n != 2 || op(0).kind != OperandKind::kReg || op(1).kind != OperandKind::kVec ||
            op(1).vec_index < 0)
            return false;
        const unsigned width = op(1).vec_width;
        if (width == 0 || width > 8)
            return false;
        const unsigned lanes = 8 / width;
        Value *v = static_cast<unsigned>(op(1).vec_index) < lanes ? getVlo(r, op(1).vec) : getVhi(r, op(1).vec);
        v = b.CreateLShr(v, c64(r, (op(1).vec_index % lanes) * width * 8));
        v = b.CreateAnd(v, c64(r, width == 8 ? ~0ull : ((1ull << (width * 8)) - 1ull)));
        if (insn.opcode == Opcode::kSmov) {
            const unsigned bits = width * 8;
            if (bits < 64)
                v = b.CreateSExt(b.CreateTrunc(v, b.getIntNTy(bits)), i64T(r));
        }
        writeRegRef(r, op(0).reg, v);
        return false;
    }
    case Opcode::kDup: {
        if (insn.vec_op == 1) {
            if (n != 2 || op(0).kind != OperandKind::kVec ||
                op(1).kind != OperandKind::kVec || op(1).vec_index < 0)
                return false;
            Function *f = declFn(r, "xlt_vec_dup_elem", r.B.getVoidTy(),
                                 {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), ptrT(r),
                                  ptrT(r)});
            Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
            r.B.CreateCall(f, {c32(r, insn.access_width), c32(r, insn.access_count),
                               c32(r, static_cast<unsigned>(op(1).vec_index)),
                               getVlo(r, op(1).vec), getVhi(r, op(1).vec), dlo, dhi},
                           "");
            setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
                   insn.access_count * insn.access_width <= 8
                       ? c64(r, 0)
                       : r.B.CreateLoad(i64T(r), dhi));
            return false;
        }
        const unsigned eb = insn.access_width;
        const unsigned lanes = insn.access_count;
        if (eb == 0 || lanes == 0 || lanes * eb > 16)
            return false;
        Value *src = read(1);
        uint64_t mask = eb == 8 ? ~0ull : ((1ull << (eb * 8)) - 1ull);
        Value *v = b.CreateAnd(src, c64(r, mask));
        if (eb == 1) {
            v = b.CreateMul(v, c64(r, 0x0101010101010101ull));
        } else if (eb == 2) {
            v = b.CreateOr(v, b.CreateShl(v, c64(r, 16)));
            v = b.CreateOr(v, b.CreateShl(v, c64(r, 32)));
        } else if (eb == 4) {
            v = b.CreateOr(v, b.CreateShl(v, c64(r, 32)));
        }
        Value *lo = v;
        Value *hi = lanes * eb > 8 ? v : c64(r, 0);
        setVec(r, op(0).vec, lo, hi);
        return false;
    }
    case Opcode::kVecMov: {
        if (n != 2 || op(0).kind != OperandKind::kReg || op(1).kind != OperandKind::kVec)
            return false;
        Value *v = getVlo(r, op(1).vec);
        writeRegRef(r, op(0).reg, v);
        return false;
    }
    case Opcode::kVecMovi:
    case Opcode::kVecMvni: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kImm)
            return false;
        Function *f = declFn(r, "xlt_vec_movi_imm", r.B.getVoidTy(),
                              {ptrT(r), ptrT(r), i64T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {dlo, dhi, c64(r, op(1).imm), c32(r, insn.access_width),
                           c32(r, insn.access_count)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecFmovImm: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kImm)
            return false;
        Function *f = declFn(r, "xlt_vec_fmov_imm", r.B.getVoidTy(),
                              {ptrT(r), ptrT(r), i64T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {dlo, dhi, c64(r, op(1).imm), c32(r, insn.access_width),
                           c32(r, insn.access_count)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecBicImm: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kImm)
            return false;
        Function *f = declFn(r, "xlt_vec_bic_imm", r.B.getVoidTy(),
                              {ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r),
                               i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {dlo, dhi, getVlo(r, op(0).vec), getVhi(r, op(0).vec),
                           c64(r, op(1).imm), c32(r, insn.access_width), c32(r, insn.access_count),
                           c32(r, op(1).shift_amount)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecCopy: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        setVec(r, op(0).vec, getVlo(r, op(1).vec), getVhi(r, op(1).vec));
        return false;
    }
    case Opcode::kVecAnd:
    case Opcode::kVecOrr:
    case Opcode::kVecEor:
    case Opcode::kVecBic:
    case Opcode::kVecOrn: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Value *alo = getVlo(r, op(1).vec), *ahi = getVhi(r, op(1).vec);
        Value *blo = getVlo(r, op(2).vec), *bhi = getVhi(r, op(2).vec);
        auto combine = [&](Value *a, Value *bv) -> Value * {
            if (insn.opcode == Opcode::kVecAnd) return b.CreateAnd(a, bv);
            if (insn.opcode == Opcode::kVecOrr) return b.CreateOr(a, bv);
            if (insn.opcode == Opcode::kVecEor) return b.CreateXor(a, bv);
            if (insn.opcode == Opcode::kVecBic) return b.CreateAnd(a, b.CreateNot(bv));
            return b.CreateOr(a, b.CreateNot(bv)); /* kVecOrn */
        };
        Value *lo = combine(alo, blo);
        Value *hi = insn.access_width == 8 ? c64(r, 0) : combine(ahi, bhi);
        setVec(r, op(0).vec, lo, hi);
        return false;
    }
    case Opcode::kVecOrrImm: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kImm)
            return false;
        Function *f = declFn(r, "xlt_vec_orr_imm", r.B.getVoidTy(),
                              {ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {dlo, dhi, getVlo(r, op(0).vec), getVhi(r, op(0).vec),
                           c64(r, op(1).imm), c32(r, insn.access_width), c32(r, insn.access_count),
                           c32(r, op(1).shift_amount)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecMul: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        const unsigned eb = op(0).vas != 0 ? vec_elem_size(op(0).vas) : insn.access_width;
        const unsigned lanes = insn.access_count;
        const int elem = (op(2).kind == OperandKind::kVec && op(2).vec_index >= 0) ? op(2).vec_index : -1;
        if (elem < 0 && insn.vec_op <= 2 && (eb == 1 || eb == 2 || eb == 4) &&
            (lanes * eb == 8 || lanes * eb == 16)) {
            const bool is64 = lanes * eb == 8;
            Value *va = packVec(r, getVlo(r, op(1).vec), is64 ? c64(r, 0) : getVhi(r, op(1).vec), eb);
            Value *vb = packVec(r, getVlo(r, op(2).vec), is64 ? c64(r, 0) : getVhi(r, op(2).vec), eb);
            Value *vp = b.CreateMul(va, vb);
            if (insn.vec_op == 1 || insn.vec_op == 2) {
                Value *vd = packVec(r, getVlo(r, op(0).vec), is64 ? c64(r, 0) : getVhi(r, op(0).vec), eb);
                vp = insn.vec_op == 1 ? b.CreateAdd(vd, vp) : b.CreateSub(vd, vp);
            }
            auto [dlo, dhi] = unpackVec(r, vp, eb);
            setVec(r, op(0).vec, dlo, is64 ? c64(r, 0) : dhi);
            return false;
        }
        Function *f = declFn(r, "xlt_vec_mul", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(2).vec), getVhi(r, op(2).vec), getVlo(r, op(0).vec),
                           getVhi(r, op(0).vec), c32(r, eb), c32(r, lanes), c32(r, static_cast<unsigned>(elem))});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecMulWide: {
        const bool scalar = op(0).vas == 0;
        const unsigned deb = scalar ? op(0).vec_width : vec_elem_size(op(0).vas);
        const unsigned seb = scalar ? op(1).vec_width : vec_elem_size(op(1).vas);
        const unsigned lanes = scalar ? 1u : (16u / deb);
        const unsigned so = (!scalar && insn.vec_upper) ? (16u / seb) / 2u : 0u;
        const int elem = (op(2).kind == OperandKind::kVec && op(2).vec_index >= 0) ? op(2).vec_index : -1;
        Function *f = declFn(r, "xlt_vec_mul_wide", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(2).vec), getVhi(r, op(2).vec), getVlo(r, op(0).vec),
                           getVhi(r, op(0).vec), c32(r, deb), c32(r, seb), c32(r, lanes), c32(r, 0), c32(r, so), c32(r, static_cast<unsigned>(elem))});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecWideAddSub: {
        const unsigned deb = vec_elem_size(op(0).vas), seb = vec_elem_size(op(2).vas);
        const unsigned lanes = 16 / deb, so = insn.vec_upper ? (16 / seb) / 2 : 0;
        Function *f = declFn(r, "xlt_vec_wide_addsub", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(2).vec), getVhi(r, op(2).vec), c32(r, deb), c32(r, seb), c32(r, lanes), c32(r, 0), c32(r, so)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecWidenShift: {
        const unsigned deb = vec_elem_size(op(0).vas), seb = vec_elem_size(op(1).vas);
        const unsigned lanes = 16 / deb, so = insn.vec_upper ? (16 / seb) / 2 : 0;
        Function *f = declFn(r, "xlt_vec_widen_shift", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           c32(r, deb), c32(r, seb), c32(r, lanes), c32(r, 0), c32(r, so),
                           c32(r, static_cast<unsigned>(op(2).imm))});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecNarrow: {
        const unsigned deb = vec_elem_size(op(0).vas), seb = vec_elem_size(op(1).vas);
        const unsigned lanes = 16 / seb, doff = insn.vec_upper ? (16 / deb) / 2 : 0;
        Function *f = declFn(r, "xlt_vec_narrow", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(0).vec), getVhi(r, op(0).vec), c32(r, deb), c32(r, seb),
                           c32(r, lanes), c32(r, doff)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               vec_is_64(op(0).vas) ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecAddhn: {
        const unsigned deb = vec_elem_size(op(0).vas), seb = vec_elem_size(op(1).vas);
        const unsigned lanes = 16 / seb, doff = insn.vec_upper ? (16 / deb) / 2 : 0;
        Function *f = declFn(r, "xlt_vec_addhn", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(2).vec), getVhi(r, op(2).vec), getVlo(r, op(0).vec),
                           getVhi(r, op(0).vec), c32(r, deb), c32(r, seb), c32(r, lanes), c32(r, doff)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               vec_is_64(op(0).vas) ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecShiftImm: {
        const unsigned deb = vec_elem_size(op(0).vas), seb = vec_elem_size(op(1).vas);
        const bool narrow = seb > deb;
        const unsigned lanes = narrow ? 16 / seb : 16 / deb;
        const unsigned doff = (narrow && insn.vec_upper) ? (16 / deb) / 2 : 0;
        Function *f = declFn(r, "xlt_vec_shift_imm", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(0).vec), getVhi(r, op(0).vec), c32(r, deb), c32(r, seb),
                           c32(r, lanes), c32(r, doff), c32(r, static_cast<unsigned>(op(2).imm))});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               vec_is_64(op(0).vas) ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecShiftReg: {
        const unsigned eb = vec_elem_size(op(0).vas);
        const unsigned lanes = (vec_is_64(op(0).vas) ? 8u : 16u) / eb;
        Function *f = declFn(r, "xlt_vec_shift_reg", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(2).vec), getVhi(r, op(2).vec), c32(r, eb), c32(r, lanes)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               vec_is_64(op(0).vas) ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecSat: {
        const bool scalar = op(0).vas == 0 && insn.access_count == 1;
        const unsigned eb = scalar ? insn.access_width : vec_elem_size(op(0).vas);
        const unsigned lanes = scalar ? 1u : (vec_is_64(op(0).vas) ? 8u : 16u) / eb;
        Function *f = declFn(r, "xlt_vec_sat", r.B.getVoidTy(),
            {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(2).vec), getVhi(r, op(2).vec), c32(r, eb), c32(r, lanes)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               (scalar || vec_is_64(op(0).vas)) ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecTbl: {
        if (n < 3 || n > 6 || op(0).kind != OperandKind::kVec)
            return false;
        for (unsigned i = 1; i < n; ++i) {
            if (op(i).kind != OperandKind::kVec)
                return false;
        }
        const unsigned width = insn.access_width != 0 ? insn.access_width : 16;
        const unsigned count = n - 2;
        Value *tlo[4] = {c64(r, 0), c64(r, 0), c64(r, 0), c64(r, 0)};
        Value *thi[4] = {c64(r, 0), c64(r, 0), c64(r, 0), c64(r, 0)};
        for (unsigned k = 0; k < count && k < 4; ++k) {
            tlo[k] = getVlo(r, op(1 + k).vec);
            thi[k] = getVhi(r, op(1 + k).vec);
        }
        Function *f = declFn(r, "xlt_vec_tbl", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              i64T(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              i64T(r), ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, width), c32(r, count),
                           getVlo(r, op(n - 1).vec), getVhi(r, op(n - 1).vec),
                           getVlo(r, op(0).vec), getVhi(r, op(0).vec), tlo[0], thi[0], tlo[1],
                           thi[1], tlo[2], thi[2], tlo[3], thi[3], dlo, dhi});
        Value *hi = width == 8 ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi);
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), hi);
        return false;
    }
    case Opcode::kVecZip: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_zip", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), getVlo(r, op(2).vec), getVhi(r, op(2).vec),
                           dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecFpMinMax: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_fp_minmax", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              i32T(r), ptrT(r), ptrT(r)});
        Value *fpcr = getFpcr(r);
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), getVlo(r, op(2).vec), getVhi(r, op(2).vec),
                           fpcr, dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        flushFpFlags(r);
        return false;
    }
    case Opcode::kVecFpMul: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_fp_mul", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r),
                              i64T(r), i64T(r), i64T(r), i32T(r), ptrT(r), ptrT(r)});
        Value *fpcr = getFpcr(r);
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count),
                           c32(r, static_cast<uint32_t>(static_cast<int32_t>(op(2).vec_index))),
                           getVlo(r, op(1).vec), getVhi(r, op(1).vec), getVlo(r, op(2).vec),
                           getVhi(r, op(2).vec), getVlo(r, op(0).vec), getVhi(r, op(0).vec),
                           fpcr, dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        flushFpFlags(r);
        return false;
    }
    case Opcode::kVecFpCmp: {
        if ((n != 2 && n != 3) || op(0).kind != OperandKind::kVec ||
            op(1).kind != OperandKind::kVec || (n == 3 && op(2).kind != OperandKind::kVec))
            return false;
        Function *f = declFn(r, "xlt_vec_fp_cmp", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r),
                              i64T(r), i32T(r), ptrT(r), ptrT(r)});
        Value *fpcr = getFpcr(r);
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        Value *blo = n == 3 ? getVlo(r, op(2).vec) : c64(r, 0);
        Value *bhi = n == 3 ? getVhi(r, op(2).vec) : c64(r, 0);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), c32(r, n == 2 ? 1u : 0u),
                           getVlo(r, op(1).vec), getVhi(r, op(1).vec), blo, bhi,
                           fpcr, dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        flushFpFlags(r);
        return false;
    }
    case Opcode::kVecFpPair: {
        if ((n != 2 && n != 3) || op(0).kind != OperandKind::kVec ||
            op(1).kind != OperandKind::kVec || (n == 3 && op(2).kind != OperandKind::kVec))
            return false;
        const uint32_t mode = n == 3 ? 0u : (insn.access_count >= 4 ? 2u : 1u);
        Function *f = declFn(r, "xlt_vec_fp_pair", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r),
                              i64T(r), i32T(r), ptrT(r), ptrT(r)});
        Value *fpcr = getFpcr(r);
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        Value *blo = n == 3 ? getVlo(r, op(2).vec) : c64(r, 0);
        Value *bhi = n == 3 ? getVhi(r, op(2).vec) : c64(r, 0);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), c32(r, mode),
                           getVlo(r, op(1).vec), getVhi(r, op(1).vec), blo, bhi,
                           fpcr, dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        flushFpFlags(r);
        return false;
    }
    case Opcode::kVecFpRecip: {
        if ((n != 2 && n != 3) || op(0).kind != OperandKind::kVec ||
            op(1).kind != OperandKind::kVec || (n == 3 && op(2).kind != OperandKind::kVec))
            return false;
        Function *f = declFn(r, "xlt_vec_fp_recip", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              i32T(r), ptrT(r), ptrT(r)});
        Value *fpcr = getFpcr(r);
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        Value *blo = n == 3 ? getVlo(r, op(2).vec) : c64(r, 0);
        Value *bhi = n == 3 ? getVhi(r, op(2).vec) : c64(r, 0);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), blo, bhi,
                           fpcr, dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        flushFpFlags(r);
        return false;
    }
    case Opcode::kVecRev: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        const unsigned width = insn.access_count * insn.access_width;
        Function *f = declFn(r, "xlt_vec_rev", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width), c32(r, width),
                           getVlo(r, op(1).vec), getVhi(r, op(1).vec), dlo, dhi});
        Value *hi = width == 8 ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi);
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), hi);
        return false;
    }
    case Opcode::kVecReduce: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_reduce", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), c64(r, 0));
        return false;
    }
    case Opcode::kVecAdalp: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_adalp", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), getVlo(r, op(0).vec), getVhi(r, op(0).vec),
                           dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecLdStruct:
    case Opcode::kVecStStruct: {
        const bool load = insn.opcode == Opcode::kVecLdStruct;
        int mem_index = -1;
        unsigned nvec = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (op(i).kind == OperandKind::kVec)
                ++nvec;
            else if (op(i).kind == OperandKind::kMem)
                mem_index = static_cast<int>(i);
        }
        if (mem_index < 0 || nvec == 0 || nvec > 4)
            return false;
        RegRef wb{};
        Value *base = nullptr;
        Value *addr = vectorAddress(r, insn, &wb, &base);
        if (addr == nullptr)
            return false;
        const unsigned eb = insn.access_width;
        const unsigned lanes = insn.access_count;
        const unsigned s = insn.vec_op;
        const bool replicate = insn.vec_replicate;
        int lane = -1;
        for (unsigned i = 0; i < n; ++i) {
            if (op(i).kind == OperandKind::kVec && op(i).vec_index >= 0)
                lane = op(i).vec_index;
        }
        const unsigned bytes = (replicate || lane >= 0) ? nvec * eb : nvec * lanes * eb;
        if (eb == 0 || lanes == 0 || bytes == 0 || bytes > 64 || nvec * 16 > 64)
            return false;
        Value *mbuf = ensureVecMbuf(r);
        Value *rbuf = ensureVecRbuf(r);
        const unsigned chunk_bytes = replicate || lane >= 0 ? nvec * eb : nvec * lanes * eb;
        auto copy_in = [&](Value *dst, Value *src, unsigned nbytes) {
            unsigned off = 0;
            while (off < nbytes) {
                unsigned chunk = 8;
                while (chunk > nbytes - off)
                    chunk >>= 1;
                Value *v = emitLoad(r, b.CreateAdd(src, c64(r, off)), chunk);
                Value *p = b.CreateGEP(i8T(r), dst, c64(r, off));
                b.CreateAlignedStore(v, p, Align(1));
                off += chunk;
            }
        };
        auto copy_out = [&](Value *dst, Value *src, unsigned nbytes) {
            unsigned off = 0;
            while (off < nbytes) {
                unsigned chunk = 8;
                while (chunk > nbytes - off)
                    chunk >>= 1;
                Value *p = b.CreateGEP(i8T(r), src, c64(r, off));
                Value *v = b.CreateAlignedLoad(intT(r, chunk * 8), p, Align(1));
                v = b.CreateZExt(v, i64T(r));
                emitStore(r, b.CreateAdd(dst, c64(r, off)), v, chunk);
                off += chunk;
            }
        };
        (void)chunk_bytes;
        if (load) {
            if (lane >= 0) {
                for (unsigned k = 0; k < nvec; ++k) {
                    const int reg = op(k).vec;
                    Value *plo = b.CreateGEP(i8T(r), rbuf, c64(r, k * 16));
                    Value *phi = b.CreateGEP(i8T(r), rbuf, c64(r, k * 16 + 8));
                    b.CreateAlignedStore(getVlo(r, reg), plo, Align(1));
                    b.CreateAlignedStore(getVhi(r, reg), phi, Align(1));
                }
            }
            copy_in(mbuf, addr, bytes);
            Function *f = declFn(r, "xlt_vec_ld_struct", r.B.getVoidTy(),
                                 {ptrT(r), ptrT(r), i32T(r), i32T(r), i32T(r), i32T(r), i32T(r),
                                  i32T(r)});
            r.B.CreateCall(f, {mbuf, rbuf, c32(r, nvec), c32(r, s), c32(r, eb), c32(r, lanes),
                               c32(r, replicate ? 1u : 0u), c32(r, static_cast<unsigned>(lane))});
            for (unsigned k = 0; k < nvec; ++k) {
                Value *plo = b.CreateGEP(i8T(r), rbuf, c64(r, k * 16));
                Value *phi = b.CreateGEP(i8T(r), rbuf, c64(r, k * 16 + 8));
                setVec(r, op(k).vec, b.CreateAlignedLoad(i64T(r), plo, Align(1)),
                       b.CreateAlignedLoad(i64T(r), phi, Align(1)));
            }
        } else {
            for (unsigned k = 0; k < nvec; ++k) {
                const int reg = op(k).vec;
                Value *plo = b.CreateGEP(i8T(r), rbuf, c64(r, k * 16));
                Value *phi = b.CreateGEP(i8T(r), rbuf, c64(r, k * 16 + 8));
                b.CreateAlignedStore(getVlo(r, reg), plo, Align(1));
                b.CreateAlignedStore(getVhi(r, reg), phi, Align(1));
            }
            Function *f = declFn(r, "xlt_vec_st_struct", r.B.getVoidTy(),
                                 {ptrT(r), ptrT(r), i32T(r), i32T(r), i32T(r), i32T(r), i32T(r)});
            r.B.CreateCall(f, {mbuf, rbuf, c32(r, nvec), c32(r, s), c32(r, eb), c32(r, lanes),
                               c32(r, static_cast<unsigned>(lane))});
            copy_out(addr, mbuf, bytes);
        }
        if (wb.valid() && insn.writeback) {
            Value *nv = b.CreateAdd(base, c64(r, (uint64_t)insn.writeback_disp));
            writeRegRef(r, wb, nv);
        }
        return false;
    }
    case Opcode::kVecAdd:
    case Opcode::kVecSub: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        const bool scalar = op(0).vas == 0 && insn.access_count == 1;
        const unsigned eb = insn.access_width;
        Value *alo = getVlo(r, op(1).vec), *blo = getVlo(r, op(2).vec);
        Value *ahi = scalar ? c64(r, 0) : getVhi(r, op(1).vec);
        Value *bhi = scalar ? c64(r, 0) : getVhi(r, op(2).vec);
        if (scalar && eb == 4) {
            alo = r.B.CreateAnd(alo, c64(r, 0xffffffffull));
            blo = r.B.CreateAnd(blo, c64(r, 0xffffffffull));
        }
        Value *va = packVec(r, alo, ahi, eb);
        Value *vb = packVec(r, blo, bhi, eb);
        Value *vr = insn.opcode == Opcode::kVecAdd ? b.CreateAdd(va, vb) : b.CreateSub(va, vb);
        auto [dlo, dhi] = unpackVec(r, vr, eb);
        if (scalar && eb == 4)
            dlo = b.CreateAnd(dlo, c64(r, 0xffffffffull));
        setVec(r, op(0).vec, dlo, (scalar || vec_is_64(op(0).vas)) ? c64(r, 0) : dhi);
        return false;
    }
    case Opcode::kVecNeg:
    case Opcode::kVecAbs: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        const bool hi_zero = vec_is_64(op(0).vas) || (op(0).vas == 0 && insn.access_count == 1);
        const unsigned eb = insn.access_width;
        if (insn.opcode == Opcode::kVecNeg && (eb == 1 || eb == 2 || eb == 4 || eb == 8)) {
            Value *va = packVec(r, getVlo(r, op(1).vec), hi_zero ? c64(r, 0) : getVhi(r, op(1).vec), eb);
            Value *vr = b.CreateSub(llvm::Constant::getNullValue(va->getType()), va);
            auto [dlo, dhi] = unpackVec(r, vr, eb);
            setVec(r, op(0).vec, dlo, hi_zero ? c64(r, 0) : dhi);
            return false;
        }
        Function *f = declFn(r, "xlt_vec_unary", r.B.getVoidTy(),
                              {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.opcode == Opcode::kVecNeg ? 0 : 1), dlo, dhi,
                           getVlo(r, op(1).vec), getVhi(r, op(1).vec), c32(r, eb)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               (insn.access_width * insn.access_count <= 8u) ? c64(r, 0)
                                                             : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecCnt:
    case Opcode::kVecRbit: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, insn.opcode == Opcode::kVecCnt ? "xlt_vec_cnt" : "xlt_vec_rbit",
                             r.B.getVoidTy(), {i32T(r), i64T(r), i64T(r), ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               insn.access_count == 8 ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecSqUnary: {
        if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_sq_unary", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               (insn.access_width * insn.access_count <= 8u) ? c64(r, 0)
                                                             : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecAbdAba: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_abd", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              i64T(r), i64T(r), ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), getVlo(r, op(2).vec), getVhi(r, op(2).vec),
                           getVlo(r, op(0).vec), getVhi(r, op(0).vec), dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               vec_is_64(op(0).vas) ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecMinMax:
    case Opcode::kVecMinMaxP: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        const bool pairwise = insn.opcode == Opcode::kVecMinMaxP;
        Function *f = declFn(r, pairwise ? "xlt_vec_minmaxp" : "xlt_vec_minmax",
                             r.B.getVoidTy(),
                             {i32T(r), i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              ptrT(r), ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), c32(r, insn.access_width),
                           c32(r, insn.access_count), getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), getVlo(r, op(2).vec), getVhi(r, op(2).vec),
                           dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               vec_is_64(op(0).vas) ? c64(r, 0) : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecCrypto: {
        /* SHA-1/SHA-256 state update: d is in/out, n and the .4S message are reads.
         * Two-operand forms (sha256su0, sha1h) carry a single source vector. */
        if (op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return true;
        const bool two_operand = n == 2;
        if (!two_operand && (n != 3 || op(2).kind != OperandKind::kVec))
            return true;
        Function *f = declFn(r, "xlt_vec_crypto", r.B.getVoidTy(),
                             {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        /* d is in/out: seed the slots with Vd before the helper runs. */
        r.B.CreateStore(getVlo(r, op(0).vec), dlo);
        r.B.CreateStore(getVhi(r, op(0).vec), dhi);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), getVlo(r, op(two_operand ? 1 : 2).vec),
                           getVhi(r, op(two_operand ? 1 : 2).vec)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecCrypto4: {
        /* FEAT_SHA3 eor3/bcax: Vd = f(Vn, Vm, Va). */
        if (n != 4 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec || op(3).kind != OperandKind::kVec)
            return true;
        Function *f = declFn(r, "xlt_vec_crypto4", r.B.getVoidTy(),
                             {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r),
                              i64T(r), i64T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), getVlo(r, op(2).vec), getVhi(r, op(2).vec),
                           getVlo(r, op(3).vec), getVhi(r, op(3).vec)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kCrc32: {
        /* FEAT_CRC32: Wd = crc(Wd, Wn, Wm/Xm).  Wd is in/out. */
        if (n != 3 || op(0).kind != OperandKind::kReg || op(1).kind != OperandKind::kReg ||
            op(2).kind != OperandKind::kReg)
            return true;
        Function *f = declFn(r, "xlt_crc32", i64T(r), {i32T(r), i64T(r), i64T(r)});
        Value *acc = read(1); /* Wn is the accumulator; Wm is the data (QEMU do_crc32) */
        Value *data = read(2);
        Value *res = r.B.CreateCall(f, {c32(r, insn.vec_op), acc, data});
        writeRegRef(r, op(0).reg, res);
        return false;
    }
    case Opcode::kVecAddp: {
        if (insn.vec_op == 1) {
            if (n != 2 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
                return false;
            Function *f = declFn(r, "xlt_vec_addp_scalar", r.B.getVoidTy(),
                                 {i32T(r), i64T(r), i64T(r), ptrT(r), ptrT(r)});
            Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
            r.B.CreateCall(f, {c32(r, insn.access_width), getVlo(r, op(1).vec),
                               getVhi(r, op(1).vec), dlo, dhi});
            setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), c64(r, 0));
            return false;
        }
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_addp", r.B.getVoidTy(),
                             {i32T(r), i32T(r), i64T(r), i64T(r), i64T(r), i64T(r), ptrT(r),
                              ptrT(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        r.B.CreateCall(f, {c32(r, insn.access_width), c32(r, insn.access_count),
                           getVlo(r, op(1).vec), getVhi(r, op(1).vec), getVlo(r, op(2).vec),
                           getVhi(r, op(2).vec), dlo, dhi});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecCmp: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec)
            return false;
        const bool zero = op(2).kind == OperandKind::kImm;
        if (!zero && op(2).kind != OperandKind::kVec)
            return false;
        Function *f = declFn(r, "xlt_vec_cmp", r.B.getVoidTy(),
                              {i32T(r), ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        Value *blo = zero ? c64(r, 0) : getVlo(r, op(2).vec);
        Value *bhi = zero ? c64(r, 0) : getVhi(r, op(2).vec);
        r.B.CreateCall(f, {c32(r, insn.vec_op), dlo, dhi, getVlo(r, op(1).vec),
                           getVhi(r, op(1).vec), blo, bhi, c32(r, insn.access_width),
                           c32(r, zero ? 1 : 0)});
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo),
               (insn.access_width * insn.access_count <= 8u) ? c64(r, 0)
                                                             : r.B.CreateLoad(i64T(r), dhi));
        return false;
    }
    case Opcode::kVecBsl:
    case Opcode::kVecBit:
    case Opcode::kVecBif: {
        if (n != 3 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec)
            return false;
        Value *oldlo = getVlo(r, op(0).vec), *oldhi = getVhi(r, op(0).vec);
        Value *vnlo = getVlo(r, op(1).vec), *vnhi = getVhi(r, op(1).vec);
        Value *vmlo = getVlo(r, op(2).vec), *vmhi = getVhi(r, op(2).vec);
        auto sel = [&](Value *t_val, Value *f_val, Value *mask) -> Value * {
            return b.CreateOr(b.CreateAnd(t_val, mask), b.CreateAnd(f_val, b.CreateNot(mask)));
        };
        Value *lo, *hi;
        if (insn.opcode == Opcode::kVecBsl) {
            lo = sel(vnlo, vmlo, oldlo);
            hi = insn.access_width == 8 ? c64(r, 0) : sel(vnhi, vmhi, oldhi);
        } else if (insn.opcode == Opcode::kVecBit) {
            lo = sel(vnlo, oldlo, vmlo);
            hi = insn.access_width == 8 ? c64(r, 0) : sel(vnhi, oldhi, vmhi);
        } else { /* kVecBif */
            lo = sel(oldlo, vnlo, vmlo);
            hi = insn.access_width == 8 ? c64(r, 0) : sel(oldhi, vnhi, vmhi);
        }
        setVec(r, op(0).vec, lo, hi);
        return false;
    }
    case Opcode::kVecExt: {
        if (n != 4 || op(0).kind != OperandKind::kVec || op(1).kind != OperandKind::kVec ||
            op(2).kind != OperandKind::kVec || op(3).kind != OperandKind::kImm)
            return false;
        Function *f = declFn(r, "xlt_vec_ext", r.B.getVoidTy(),
                              {ptrT(r), ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i32T(r), i32T(r)});
        Value *dlo = ensureVecDlo(r), *dhi = ensureVecDhi(r);
        const unsigned width = insn.access_width == 8 ? 8 : 16;
        r.B.CreateCall(f, {dlo, dhi, getVlo(r, op(1).vec), getVhi(r, op(1).vec),
                           getVlo(r, op(2).vec), getVhi(r, op(2).vec), c32(r, op(3).imm),
                           c32(r, width)});
        Value *hi = r.B.CreateLoad(i64T(r), dhi);
        if (width == 8)
            hi = c64(r, 0);
        setVec(r, op(0).vec, r.B.CreateLoad(i64T(r), dlo), hi);
        return false;
    }
    case Opcode::kVecLdrLit: {
        int li = -1;
        for (unsigned i = 1; i < n; ++i) {
            if (is_imm(i)) {
                li = static_cast<int>(i);
                break;
            }
        }
        if (li < 0 || op(0).kind != OperandKind::kVec)
            return false;
        Value *addr = c64(r, op(static_cast<unsigned>(li)).imm);
        const unsigned width = insn.access_width != 0 ? insn.access_width : 16;
        const int v0 = op(0).vec;
        Value *lo0 = nullptr;
        Value *hi0 = c64(r, 0);
        if (width == 16) {
            std::tie(lo0, hi0) = emitLoadPair(r, addr, 8);
        } else {
            lo0 = emitLoad(r, addr, width);
            if (width < 8)
                lo0 = b.CreateZExt(lo0, i64T(r));
        }
        setVec(r, v0, lo0, hi0);
        return false;
    }
    case Opcode::kVecLd: {
        const bool pair = insn.access_count == 2;
        if (n < 2 || op(0).kind != OperandKind::kVec ||
            !(op(1).kind == OperandKind::kMem ||
              (pair && n >= 3 && op(2).kind == OperandKind::kMem)))
            return false;
        RegRef wb{};
        Value *base = nullptr;
        Value *addr = vectorAddress(r, insn, &wb, &base);
        if (addr == nullptr)
            return false;
        const bool pre_wb = wb.valid() && insn.writeback && insn.writeback_disp != 0 &&
                            addr != base;
        Value *cache_key = pre_wb ? addr : base;
        const unsigned width = insn.access_width != 0 ? insn.access_width : 16;
        const int v0 = op(0).vec;
        Value *lo0 = nullptr;
        Value *hi0 = c64(r, 0);
        if (pair && (width == 4 || width == 8)) {
            Value *v0w = nullptr, *v1w = nullptr;
            std::tie(v0w, v1w) = emitLoadPair(r, addr, width, cache_key);
            if (width < 8) {
                v0w = b.CreateZExt(v0w, i64T(r));
                v1w = b.CreateZExt(v1w, i64T(r));
            }
            setVec(r, v0, v0w, c64(r, 0));
            setVec(r, op(1).vec, v1w, c64(r, 0));
        } else {
            if (width == 16) {
                std::tie(lo0, hi0) = emitLoadPair(r, addr, 8, cache_key);
            } else {
                lo0 = emitLoad(r, addr, width, cache_key);
                if (width < 8)
                    lo0 = b.CreateZExt(lo0, i64T(r));
            }
            setVec(r, v0, lo0, hi0);
            if (pair) {
                const int v1 = op(1).vec;
                Value *addr2 = b.CreateAdd(addr, c64(r, width));
                Value *lo1 = nullptr;
                Value *hi1 = c64(r, 0);
                if (width == 16) {
                    std::tie(lo1, hi1) = emitLoadPair(r, addr2, 8, cache_key);
                } else {
                    lo1 = emitLoad(r, addr2, width, cache_key);
                    if (width < 8)
                        lo1 = b.CreateZExt(lo1, i64T(r));
                }
                setVec(r, v1, lo1, hi1);
            }
        }
        if (wb.valid() && insn.writeback) {
            Value *nv = pre_wb ? addr : b.CreateAdd(base, c64(r, (uint64_t)insn.writeback_disp));
            writeRegRef(r, wb, nv);
        }
        return false;
    }
    case Opcode::kVecSt: {
        const bool pair = insn.access_count == 2;
        if (n < 2 || op(0).kind != OperandKind::kVec ||
            !(op(1).kind == OperandKind::kMem ||
              (pair && n >= 3 && op(2).kind == OperandKind::kMem)))
            return false;
        RegRef wb{};
        Value *base = nullptr;
        Value *addr = vectorAddress(r, insn, &wb, &base);
        if (addr == nullptr)
            return false;
        const bool pre_wb = wb.valid() && insn.writeback && insn.writeback_disp != 0 &&
                            addr != base;
        Value *cache_key = pre_wb ? addr : base;
        const unsigned width = insn.access_width != 0 ? insn.access_width : 16;
        const int v0 = op(0).vec;
        if (pair && (width == 4 || width == 8)) {
            emitStorePair(r, addr, getVlo(r, v0), getVlo(r, op(1).vec), width, cache_key);
        } else {
            if (width == 16) {
                emitStorePair(r, addr, getVlo(r, v0), getVhi(r, v0), 8, cache_key);
            } else {
                emitStore(r, addr, getVlo(r, v0), width, true, cache_key);
            }
            if (pair) {
                const int v1 = op(1).vec;
                Value *addr2 = b.CreateAdd(addr, c64(r, width));
                if (width == 16) {
                    emitStorePair(r, addr2, getVlo(r, v1), getVhi(r, v1), 8, cache_key);
                } else {
                    emitStore(r, addr2, getVlo(r, v1), width, true, cache_key);
                }
            }
        }
        if (wb.valid() && insn.writeback) {
            Value *nv = pre_wb ? addr : b.CreateAdd(base, c64(r, (uint64_t)insn.writeback_disp));
            writeRegRef(r, wb, nv);
        }
        return false;
    }
    case Opcode::kLdr:
    case Opcode::kStr:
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
    case Opcode::kLdur:
    case Opcode::kStur:
    case Opcode::kLdurb:
    case Opcode::kSturb:
    case Opcode::kLdurh:
    case Opcode::kSturh:
    case Opcode::kLdursb:
    case Opcode::kLdursh:
    case Opcode::kLdursw: {
        bool load = insn.opcode == Opcode::kLdr || insn.opcode == Opcode::kLdrb ||
                    insn.opcode == Opcode::kLdrh || insn.opcode == Opcode::kLdrsb ||
                    insn.opcode == Opcode::kLdrsh || insn.opcode == Opcode::kLdrsw ||
                    insn.opcode == Opcode::kLdp || insn.opcode == Opcode::kLdpsw ||
                    insn.opcode == Opcode::kLdur || insn.opcode == Opcode::kLdurb ||
                    insn.opcode == Opcode::kLdurh || insn.opcode == Opcode::kLdursb ||
                    insn.opcode == Opcode::kLdursh || insn.opcode == Opcode::kLdursw;
        bool pair = insn.opcode == Opcode::kLdp || insn.opcode == Opcode::kStp ||
                    insn.opcode == Opcode::kLdpsw;
        bool sext = insn.opcode == Opcode::kLdrsb || insn.opcode == Opcode::kLdrsh ||
                    insn.opcode == Opcode::kLdrsw || insn.opcode == Opcode::kLdpsw ||
                    insn.opcode == Opcode::kLdursb || insn.opcode == Opcode::kLdursh ||
                    insn.opcode == Opcode::kLdursw;
        unsigned size = insn.access_width;
        if (size == 0) {
            if (insn.opcode == Opcode::kLdrb || insn.opcode == Opcode::kStrb ||
                insn.opcode == Opcode::kLdrsb || insn.opcode == Opcode::kLdurb ||
                insn.opcode == Opcode::kSturb || insn.opcode == Opcode::kLdursb)
                size = 1;
            else if (insn.opcode == Opcode::kLdrh || insn.opcode == Opcode::kStrh ||
                     insn.opcode == Opcode::kLdrsh || insn.opcode == Opcode::kLdurh ||
                     insn.opcode == Opcode::kSturh || insn.opcode == Opcode::kLdursh)
                size = 2;
            else if (insn.opcode == Opcode::kLdrsw || insn.opcode == Opcode::kLdursw ||
                     insn.opcode == Opcode::kLdpsw)
                size = 4;
            else
                size = is_reg(0) && op(0).reg.width == 32 ? 4 : 8;
        }

        int mi = -1;
        for (unsigned i = 0; i < n; ++i) {
            if (is_mem(i)) {
                mi = (int)i;
                break;
            }
        }

        Value *addr = nullptr;
        Value *base_val = nullptr;
        Value *cache_key = nullptr;
        bool pre_wb = false;
        RegRef wb_reg;
        if (mi < 0) {
            int li = -1;
            for (unsigned i = 1; i < n; ++i) {
                if (is_imm(i)) {
                    li = (int)i;
                    break;
                }
            }
            addr = c64(r, li >= 0 ? op((unsigned)li).imm : 0);
        } else {
            const Operand &mo = insn.operands[mi];
            base_val = readRegRef(r, mo.base);
            if (insn.pac_auth)
                base_val = pac_authed_lower(r, base_val);
            addr = base_val;
            if (mo.index.valid()) {
                Value *idx = readRegRef(r, mo.index);
                if (mo.extend != ExtendType::kNone) {
                    idx = applyExt(r, idx, mo.extend);
                    if (mo.extend_amount)
                        idx = shiftValue(r, idx, ShiftType::kLsl, mo.extend_amount, false);
                } else if (mo.shift != ShiftType::kNone) {
                    idx = shiftValue(r, idx, mo.shift, mo.shift_amount, false);
                }
                addr = b.CreateAdd(addr, idx);
            }
            if (mo.disp)
                addr = b.CreateAdd(addr, c64(r, (uint64_t)(int64_t)mo.disp));
            if (insn.writeback && mo.base.valid()) {
                wb_reg = mo.base;
                pre_wb = !mo.index.valid() && mo.disp == insn.writeback_disp && mo.disp != 0;
            }
            if (!mo.index.valid()) {
                cache_key = pre_wb ? addr : base_val;
            }
        }

        /* 128-bit pair form: ldp/stp qN,qM (the vector operands are not scalar GPRs). */
        if ((insn.opcode == Opcode::kLdp || insn.opcode == Opcode::kStp) &&
            n >= 1 && op(0).kind == OperandKind::kVec) {
            const unsigned vd0 = op(0).vec;
            const unsigned vd1 = pair ? op(1).vec : vd0;
            if (load) {
                Value *lo = emitLoad(r, addr, 8, nullptr);
                Value *hi = emitLoad(r, b.CreateAdd(addr, c64(r, 8)), 8, nullptr);
                setVec(r, vd0, lo, hi);
                if (pair && vd1 != vd0) {
                    lo = emitLoad(r, b.CreateAdd(addr, c64(r, 16)), 8, nullptr);
                    hi = emitLoad(r, b.CreateAdd(addr, c64(r, 24)), 8, nullptr);
                    setVec(r, vd1, lo, hi);
                }
            } else {
                emitStore(r, addr, getVlo(r, vd0), 8, true, nullptr);
                emitStore(r, b.CreateAdd(addr, c64(r, 8)), getVhi(r, vd0), 8, true, nullptr);
                if (pair) {
                    emitStore(r, b.CreateAdd(addr, c64(r, 16)), getVlo(r, vd1), 8, true, nullptr);
                    emitStore(r, b.CreateAdd(addr, c64(r, 24)), getVhi(r, vd1), 8, true, nullptr);
                }
            }
            if (insn.writeback && wb_reg.valid()) {
                uint64_t delta = insn.post_index ? insn.writeback_disp : 0;
                if (insn.post_index)
                    writeRegRef(r, wb_reg, b.CreateAdd(addr, c64(r, delta)));
                else
                    writeRegRef(r, wb_reg, addr);
            }
            return false;
        }

        if (!pair) {
            if (load) {
                Value *v = emitLoad(r, addr, size, cache_key);
                if (sext)
                    v = b.CreateSExt(v, i64T(r));
                else if (size < 8)
                    v = b.CreateZExt(v, i64T(r));
                write(0, v);
            } else {
                emitStore(r, addr, read(0), size, true, cache_key);
            }
        } else {
            bool w = is_reg(0) && op(0).reg.width == 32;
            if (load) {
                auto [v0, v1] = emitLoadPair(r, addr, size, cache_key);
                if (sext) {
                    v0 = b.CreateSExt(v0, i64T(r));
                    v1 = b.CreateSExt(v1, i64T(r));
                } else {
                    v0 = b.CreateZExt(v0, i64T(r));
                    v1 = b.CreateZExt(v1, i64T(r));
                }
                write(0, v0);
                write(1, v1);
            } else {
                emitStorePair(r, addr, read(0), read(1), size, cache_key);
            }
            (void)w;
        }

        if (wb_reg.valid() && insn.writeback) {
            Value *nv =
                pre_wb ? addr : b.CreateAdd(base_val, c64(r, (uint64_t)insn.writeback_disp));
            writeRegRef(r, wb_reg, nv);
        }
        return false;
    }

    // --- unsupported / traps ------------------------------------------------
    case Opcode::kBrk:
    case Opcode::kSvc: {
        if (r.jit_mmu) {
            emitFallbackToP2(r, pc);
            return true;
        }
        Function *f = declFn(r, "xlt_unsupported", b.getVoidTy(), {i64T(r), i64T(r)}, true);
        b.CreateCall(f, {c64(r, pc), c64(r, insn.raw)});
        emitExit(r, c64(r, 0));
        return true;
    }
    case Opcode::kUnsupported:
    default: {
        if (r.mmu_on) {
            emitFallbackToP2(r, pc);
            return true;
        }
        Function *f = declFn(r, "xlt_unsupported", b.getVoidTy(), {i64T(r), i64T(r)}, true);
        b.CreateCall(f, {c64(r, pc), c64(r, insn.raw)});
        emitExit(r, c64(r, 0));
        return true;
    }
    }
}

void finalizeRegion(Region &r)
{
    if (r.exits.empty()) {
        r.B.SetInsertPoint(r.exit_bb);
        r.B.CreateRet(c64(r, 0));
        return;
    }
    r.B.SetInsertPoint(r.exit_bb);
    PHINode *phi = r.B.CreatePHI(i64T(r), (unsigned)r.exits.size(), "ret");
    bool any_chainable = false;
    bool all_chainable = true;
    for (auto &e : r.exits) {
        phi->addIncoming(e.next_pc, e.from_bb);
        any_chainable = any_chainable || e.chainable;
        all_chainable = all_chainable && e.chainable;
    }
    PHINode *can_chain_phi = nullptr;
    if (r.chain_state_addr != nullptr && any_chainable && !all_chainable) {
        can_chain_phi = r.B.CreatePHI(r.B.getInt1Ty(), (unsigned)r.exits.size(), "chain.ok");
        for (auto &e : r.exits)
            can_chain_phi->addIncoming(r.B.getInt1(e.chainable), e.from_bb);
    }

    /* P3.5/t249 direct patchable static-target jump slots: if every chainable exit in this
     * region has a compile-time constant target VA, embed self-contained JitDirectEdge slot(s)
     * in this object's own .data section (RIP-relative, position-independent, zero pool cap). */
    bool use_direct_edge = false;
    Value *single_edge_gv = nullptr;
    PHINode *edge_ptr_phi = nullptr;
    if (r.chain_state_addr != nullptr && any_chainable) {
        bool all_const = true;
        std::unordered_map<uint64_t, GlobalVariable *> unique_targets;
        for (auto &e : r.exits) {
            if (!e.chainable)
                continue;
            auto *ci = dyn_cast<ConstantInt>(e.next_pc);
            if (ci == nullptr) {
                all_const = false;
                break;
            }
            unique_targets.emplace(ci->getZExtValue(), nullptr);
        }
        if (all_const && !unique_targets.empty()) {
            StructType *edge_st =
                StructType::get(r.C, {i64T(r), i64T(r), ptrT(r), i64T(r)}, false);
            unsigned idx = 0;
            for (auto &kv : unique_targets) {
                Constant *init = ConstantStruct::get(
                    edge_st, {ConstantInt::get(i64T(r), 0), ConstantInt::get(i64T(r), kv.first),
                              ConstantPointerNull::get(PointerType::getUnqual(r.C)),
                              ConstantInt::get(i64T(r), 0)});
                auto *gv = cast<GlobalVariable>(
                    r.M->getOrInsertGlobal("xlt.de." + std::to_string(idx++), edge_st));
                gv->setLinkage(GlobalValue::InternalLinkage);
                gv->setInitializer(init);
                gv->setAlignment(Align(32));
                kv.second = gv;
            }
            use_direct_edge = true;
            if (unique_targets.size() == 1) {
                single_edge_gv = unique_targets.begin()->second;
            } else {
                edge_ptr_phi = r.B.CreatePHI(ptrT(r), (unsigned)r.exits.size(), "edge.ptr");
                for (auto &e : r.exits) {
                    Value *ep = ConstantPointerNull::get(PointerType::getUnqual(r.C));
                    if (e.chainable) {
                        uint64_t tva = cast<ConstantInt>(e.next_pc)->getZExtValue();
                        ep = unique_targets[tva];
                    }
                    edge_ptr_phi->addIncoming(ep, e.from_bb);
                }
            }
        }
    }
    for (int i : r.written) {
        if (i < 4 || r.a_x[i] == nullptr)
            continue;
        Value *v = r.B.CreateAlignedLoad(i64T(r), r.a_x[i], Align(8));
        r.B.CreateAlignedStore(v, cpuField(r, (unsigned)offsetof(CpuRegs, x) + i * 8), Align(8));
    }
    for (int i = 0; i < 32; i++) {
        if (!r.v_written[i] || r.a_vlo[i] == nullptr)
            continue;
        const unsigned off = (unsigned)offsetof(CpuRegs, v) + (unsigned)i * sizeof(VecReg);
        r.B.CreateAlignedStore(r.B.CreateAlignedLoad(i64T(r), r.a_vlo[i], Align(8)),
                               cpuField(r, off), Align(8));
        r.B.CreateAlignedStore(r.B.CreateAlignedLoad(i64T(r), r.a_vhi[i], Align(8)),
                               cpuField(r, off + 8), Align(8));
    }
    if (r.any_flag_write && r.a_nz != nullptr) {
        Value *v = r.B.CreateAlignedLoad(i32T(r), r.a_nz, Align(4));
        r.B.CreateAlignedStore(v, cpuField(r, (unsigned)offsetof(CpuRegs, nzcv)), Align(4));
    }
    if (r.any_fp_op) {
        emitFlushFpFlagsNow(r);
    }
    /* Hot registers (sp, x0..x3) travel in x86-64 argument registers across musttail
     * chained hops and are only spilled to CpuRegs when returning to the C++ dispatcher. */
    Value *cur_sp =
        (r.sp_written && r.a_sp != nullptr) ? r.B.CreateAlignedLoad(i64T(r), r.a_sp, Align(8))
                                            : r.sp_arg;
    Value *cur_x[4];
    for (int i = 0; i < 4; i++) {
        cur_x[i] = (r.written.count(i) && r.a_x[i] != nullptr)
                       ? r.B.CreateAlignedLoad(i64T(r), r.a_x[i], Align(8))
                       : r.x_arg[i];
    }
    auto emitFlushHotRegs = [&]() {
        /* The P2/exception paths restore SP from the sp_el0/sp_el1 bank, so a block
         * that wrote SP must publish the new value through xlt_sp_write (which also
         * updates the active bank) instead of a raw CpuRegs.sp store. */
        if (r.sp_written && r.a_sp != nullptr) {
            Function *sf = declFn(r, "xlt_sp_write", r.B.getVoidTy(), {i64T(r)});
            r.B.CreateCall(sf, {cur_sp});
        }
        r.B.CreateAlignedStore(cur_sp, cpuField(r, (unsigned)offsetof(CpuRegs, sp)), Align(8));
        for (int i = 0; i < 4; i++) {
            r.B.CreateAlignedStore(
                cur_x[i], cpuField(r, (unsigned)offsetof(CpuRegs, x) + (unsigned)i * 8), Align(8));
        }
    };
    if (r.chain_state_addr == nullptr || !any_chainable) {
        emitFlushHotRegs();
        r.B.CreateRet(phi);
        return;
    }

    /* P3.4 direct tail-call block chaining: probe JitChainState::slots[] or local
     * JitDirectEdge and jump directly into the next block via `musttail`. */
    Value *cs = externSym(r, "xlt_sym_chain_state", i8T(r));
    Value *budget_p = r.B.CreateGEP(i8T(r), cs, c64(r, offsetof(JitChainState, budget)));
    Value *budget = r.B.CreateAlignedLoad(i64T(r), budget_p, Align(8));
    Value *try_chain = r.B.CreateICmpNE(budget, c64(r, 0));
    if (can_chain_phi != nullptr)
        try_chain = r.B.CreateAnd(can_chain_phi, try_chain);

    BasicBlock *probe_bb = BasicBlock::Create(r.C, "chain.probe", r.F);
    BasicBlock *hit_bb = BasicBlock::Create(r.C, "chain.hit", r.F);
    BasicBlock *miss_bb = BasicBlock::Create(r.C, "chain.miss", r.F);
    BasicBlock *ret_bb = BasicBlock::Create(r.C, "chain.ret", r.F);
    createWeightedBr(r, try_chain, probe_bb, ret_bb, true);

    r.B.SetInsertPoint(probe_bb);
    Value *ent = nullptr;
    size_t fn_off = offsetof(JitChainEntry, fn);
    size_t insns_off = offsetof(JitChainEntry, insns);
    auto *active_ep = r.B.CreateAlignedLoad(
        i64T(r), r.B.CreateGEP(i8T(r), cs, c64(r, offsetof(JitChainState, active_epoch_mode))),
        Align(8));
    active_ep->setOrdering(AtomicOrdering::Acquire);
    if (use_direct_edge) {
        fn_off = offsetof(JitDirectEdge, fn);
        insns_off = offsetof(JitDirectEdge, insns);
        ent = edge_ptr_phi != nullptr ? (Value *)edge_ptr_phi : single_edge_gv;
        Value *key_ep = r.B.CreateAlignedLoad(
            i64T(r), r.B.CreateGEP(i8T(r), ent, c64(r, offsetof(JitDirectEdge, key_epoch))),
            Align(8));
        cast<LoadInst>(key_ep)->setOrdering(AtomicOrdering::Acquire);
        createWeightedBr(r, r.B.CreateICmpEQ(key_ep, active_ep), hit_bb, miss_bb, true);
    } else {
        BasicBlock *probe1_bb = BasicBlock::Create(r.C, "chain.probe1", r.F);
        Value *idx = r.B.CreateAnd(
            r.B.CreateXor(r.B.CreateLShr(phi, c64(r, 2)), r.B.CreateLShr(phi, c64(r, 16))),
            c64(r, kChainBucketMask));
        Value *slots_base = r.B.CreateGEP(i8T(r), cs, c64(r, offsetof(JitChainState, slots)));
        Value *bucket = r.B.CreateGEP(i8T(r), slots_base, r.B.CreateShl(idx, c64(r, 6)));
        Value *ent0 = bucket;
        Value *key_va = r.B.CreateAlignedLoad(i64T(r), ent0, Align(8));
        cast<LoadInst>(key_va)->setOrdering(AtomicOrdering::Acquire);
        Value *key_ep = r.B.CreateAlignedLoad(
            i64T(r), r.B.CreateGEP(i8T(r), ent0, c64(r, offsetof(JitChainEntry, key_epoch))),
            Align(8));
        cast<LoadInst>(key_ep)->setOrdering(AtomicOrdering::Acquire);
        Value *mismatch = r.B.CreateOr(r.B.CreateXor(key_va, phi), r.B.CreateXor(key_ep, active_ep));
        createWeightedBr(r, r.B.CreateICmpEQ(mismatch, c64(r, 0)), hit_bb, probe1_bb, true);
        r.B.SetInsertPoint(probe1_bb);
        Value *ent1 = r.B.CreateGEP(i8T(r), bucket, c64(r, 32));
        Value *key_va1 = r.B.CreateAlignedLoad(i64T(r), ent1, Align(8));
        cast<LoadInst>(key_va1)->setOrdering(AtomicOrdering::Acquire);
        Value *key_ep1 = r.B.CreateAlignedLoad(
            i64T(r), r.B.CreateGEP(i8T(r), ent1, c64(r, offsetof(JitChainEntry, key_epoch))),
            Align(8));
        cast<LoadInst>(key_ep1)->setOrdering(AtomicOrdering::Acquire);
        Value *mismatch1 =
            r.B.CreateOr(r.B.CreateXor(key_va1, phi), r.B.CreateXor(key_ep1, active_ep));
        createWeightedBr(r, r.B.CreateICmpEQ(mismatch1, c64(r, 0)), hit_bb, miss_bb, true);
        r.B.SetInsertPoint(hit_bb);
        PHINode *ent_phi = r.B.CreatePHI(ptrT(r), 2, "chain.ent");
        ent_phi->addIncoming(ent0, probe_bb);
        ent_phi->addIncoming(ent1, probe1_bb);
        ent = ent_phi;
    }

    r.B.SetInsertPoint(hit_bb);
    Value *fn_ptr =
        r.B.CreateAlignedLoad(ptrT(r), r.B.CreateGEP(i8T(r), ent, c64(r, fn_off)), Align(8));
    if (!use_direct_edge) {
        /* WP-C2a: JitChainEntry::fn with bit 0 = 1 holds a direct_jit fast_code entry
         * (not a standard BlockFn ABI); fall back to miss_bb before touching budget. */
        BasicBlock *std_hit_bb = BasicBlock::Create(r.C, "chain.hit.std", r.F);
        Value *is_fast = r.B.CreateICmpNE(
            r.B.CreateAnd(r.B.CreatePtrToInt(fn_ptr, i64T(r)), c64(r, 1)), c64(r, 0));
        createWeightedBr(r, is_fast, miss_bb, std_hit_bb, false);
        r.B.SetInsertPoint(std_hit_bb);
    }
    r.B.CreateAlignedStore(r.B.CreateSub(budget, c64(r, 1)), budget_p, Align(8));
    Value *tgt_insns =
        r.B.CreateAlignedLoad(i64T(r), r.B.CreateGEP(i8T(r), ent, c64(r, insns_off)), Align(8));
    Value *cinsns_p = r.B.CreateGEP(i8T(r), cs, c64(r, offsetof(JitChainState, chained_insns)));
    r.B.CreateAlignedStore(
        r.B.CreateAdd(r.B.CreateAlignedLoad(i64T(r), cinsns_p, Align(8)), tgt_insns), cinsns_p,
        Align(8));
    if (r.sp_written && r.a_sp != nullptr) {
        /* A block that wrote SP must publish it to the active P2 SP bank even when
         * chaining straight into the next region; otherwise a later ERET (which does
         * not save the active SP) leaves the bank stale for the next exception. */
        Function *sf = declFn(r, "xlt_sp_write", r.B.getVoidTy(), {i64T(r)});
        r.B.CreateCall(sf, {cur_sp});
    }
    FunctionType *block_ft = FunctionType::get(
        i64T(r), {ptrT(r), i64T(r), i64T(r), i64T(r), i64T(r), i64T(r)}, false);
    CallInst *tc = r.B.CreateCall(
        block_ft, fn_ptr, {r.cpu_arg, cur_sp, cur_x[0], cur_x[1], cur_x[2], cur_x[3]});
    tc->setTailCallKind(CallInst::TCK_MustTail);
    r.B.CreateRet(tc);

    r.B.SetInsertPoint(miss_bb);
    emitFlushHotRegs();
    if (use_direct_edge) {
        Value *pend_p =
            r.B.CreateGEP(i8T(r), cs, c64(r, offsetof(JitChainState, pending_patch_edge)));
        r.B.CreateAlignedStore(ent, pend_p, Align(8));
    }
    Value *cmiss_p = r.B.CreateGEP(i8T(r), cs, c64(r, offsetof(JitChainState, chain_misses)));
    r.B.CreateAlignedStore(
        r.B.CreateAdd(r.B.CreateAlignedLoad(i64T(r), cmiss_p, Align(8)), c64(r, 1)), cmiss_p,
        Align(8));
    static const bool env_cm_stats = []() -> bool {
        const char *v = std::getenv("XLT_CHAIN_MISS_STATS");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    if (env_cm_stats) {
        const size_t kidx = use_direct_edge ? 5u : 6u;
        Value *km_p = r.B.CreateGEP(
            i8T(r), cs,
            c64(r, offsetof(JitChainState, chain_miss_kind) + kidx * sizeof(uint64_t)));
        r.B.CreateAlignedStore(
            r.B.CreateAdd(r.B.CreateAlignedLoad(i64T(r), km_p, Align(8)), c64(r, 1)), km_p,
            Align(8));
    }
    r.B.CreateRet(phi);

    r.B.SetInsertPoint(ret_bb);
    emitFlushHotRegs();
    r.B.CreateRet(phi);
}

void buildEntry(Region &r, uint64_t entry_pc)
{
    BasicBlock *entry = BasicBlock::Create(r.C, "entry", r.F);
    r.entry_bb = entry;
    r.B.SetInsertPoint(entry);
    r.exit_bb = BasicBlock::Create(r.C, "exit", r.F);
    Constant *w_hi = ConstantInt::get(i32T(r), 999u);
    Constant *w_lo = ConstantInt::get(i32T(r), 1u);
    r.likely_md = MDNode::get(r.C, {MDString::get(r.C, "branch_weights"),
                                    ConstantAsMetadata::get(w_hi),
                                    ConstantAsMetadata::get(w_lo)});
    r.unlikely_md = MDNode::get(r.C, {MDString::get(r.C, "branch_weights"),
                                      ConstantAsMetadata::get(w_lo),
                                      ConstantAsMetadata::get(w_hi)});
    if (r.ram_host_const != nullptr) {
        r.ram_base = ConstantExpr::getIntToPtr(
            ConstantInt::get(i64T(r),
                             static_cast<uint64_t>(
                                 reinterpret_cast<uintptr_t>(r.ram_host_const))),
            ptrT(r));
    } else if (r.ram_region_index >= 0) {
        /* relocatable: host pointer is read from the runtime region table */
        Value *tbl = externSym(r, "xlt_sym_ram_regions", ptrT(r));
        Value *slot = r.B.CreateGEP(ptrT(r), tbl, c64(r, static_cast<uint64_t>(r.ram_region_index)));
        r.ram_base = r.B.CreateAlignedLoad(ptrT(r), slot, Align(8));
    } else {
        r.ram_base = externSym(r, "xlt_sym_ram", i8T(r));
    }
    if (r.soft_tlb && r.has_tlb_state && r.mmu_mode >= 1 && r.mmu_mode <= 3) {
        Value *ts = externSym(r, "xlt_sym_tlb_state", i8T(r));
        const size_t tbl_off = offsetof(JitTlbState, tables) +
                               static_cast<size_t>(r.mmu_mode - 1) * sizeof(JitTlbEntry) *
                                   kSoftTlbEntries;
        r.tlb_base = tbl_off == 0 ? ts : r.B.CreateGEP(i8T(r), ts, c64(r, tbl_off));
        const size_t ep_lo_off = (r.mmu_mode == 3) ? offsetof(JitTlbState, tlb_epoch_el0)
                                                   : offsetof(JitTlbState, tlb_epoch);
        const size_t ep_hi_off = (r.mmu_mode == 3) ? offsetof(JitTlbState, tlb_epoch_el0_hi)
                                                   : offsetof(JitTlbState, tlb_epoch_hi);
        Value *ep_ptr = r.B.CreateGEP(i8T(r), ts, c64(r, ep_lo_off));
        auto *ep_ld = r.B.CreateAlignedLoad(i64T(r), ep_ptr, Align(8));
        ep_ld->setOrdering(AtomicOrdering::Acquire);
        r.tlb_epoch = ep_ld;
        Value *ephi_ptr = r.B.CreateGEP(i8T(r), ts, c64(r, ep_hi_off));
        auto *ephi_ld = r.B.CreateAlignedLoad(i64T(r), ephi_ptr, Align(8));
        ephi_ld->setOrdering(AtomicOrdering::Acquire);
        Value *ap_ptr = r.B.CreateGEP(i8T(r), ts, c64(r, offsetof(JitTlbState, asid_shift)));
        Value *aphi_ptr = r.B.CreateGEP(i8T(r), ts, c64(r, offsetof(JitTlbState, asid_shift_hi)));
        r.asid_lo = r.B.CreateAlignedLoad(i64T(r), ap_ptr, Align(8));
        r.asid_hi = r.B.CreateAlignedLoad(i64T(r), aphi_ptr, Align(8));
        r.tlb_gen_lo = r.B.CreateOr(r.tlb_epoch, r.asid_lo);
        r.tlb_gen_hi = r.B.CreateOr(ephi_ld, r.asid_hi);
        if (r.tlb_hits_addr != nullptr) {
            r.tlb_hits_ptr = r.B.CreateGEP(i8T(r), ts, c64(r, offsetof(JitTlbState, tlb_hits)));
        }
    } else if (r.soft_tlb && r.tlb_table_addr != nullptr && r.tlb_epoch_addr != nullptr) {
        r.tlb_base = r.B.CreateIntToPtr(c64(r, (uint64_t)(uintptr_t)r.tlb_table_addr), ptrT(r));
        Value *ep_ptr = r.B.CreateIntToPtr(c64(r, (uint64_t)(uintptr_t)r.tlb_epoch_addr), ptrT(r));
        auto *ep_ld = r.B.CreateAlignedLoad(i64T(r), ep_ptr, Align(8));
        ep_ld->setOrdering(AtomicOrdering::Acquire);
        r.tlb_epoch = ep_ld;
        r.tlb_gen_lo = r.tlb_epoch;
        r.tlb_gen_hi = r.tlb_epoch;
        if (r.tlb_hits_addr != nullptr) {
            r.tlb_hits_ptr =
                r.B.CreateIntToPtr(c64(r, (uint64_t)(uintptr_t)r.tlb_hits_addr), ptrT(r));
        }
    }
    /* M1.22: block-entry trace (only emitted when XLT_BLOCK_TRACE is set at translate time). */
    if (block_trace_on()) {
        FunctionType *tft = FunctionType::get(Type::getVoidTy(r.C), {i64T(r), i64T(r), i64T(r),
                                                                     i64T(r), i64T(r), i64T(r),
                                                                     i32T(r)},
                                              false);
        FunctionCallee tr = r.M->getOrInsertFunction("xlt_block_trace", tft);
        Value *nz = r.B.CreateAlignedLoad(i32T(r), cpuField(r, (unsigned)offsetof(CpuRegs, nzcv)),
                                          Align(4));
        r.B.CreateCall(tr, {c64(r, entry_pc), r.F->getArg(1), r.F->getArg(2), r.F->getArg(3),
                            r.F->getArg(4), r.F->getArg(5), nz});
    }
    /* M1.27: call-trace return check — a block entered at a pending call's return address
     * means the callee came back; the engine prints the result and disarms. */
    if (call_trace_on()) {
        FunctionType *ctt = FunctionType::get(Type::getVoidTy(r.C), {i64T(r)}, false);
        FunctionCallee ct = r.M->getOrInsertFunction("xlt_call_trace_check", ctt);
        r.B.CreateCall(ct, {c64(r, entry_pc)});
    }
    /* M1.27: last-PC ring — record the block entry so a fatal dump shows the block stream. */
    if (last_pcs_on()) {
        FunctionType *lpt = FunctionType::get(Type::getVoidTy(r.C), {i64T(r), i32T(r)}, false);
        FunctionCallee lp = r.M->getOrInsertFunction("xlt_last_pcs_record", lpt);
        /* The block's first instruction word, not a placeholder: a dump then shows what the
         * block starts with even when the guest later patched the page.  Fetch it the same
         * way the block body does: under MMU-on the word lives at the translated physical
         * address (r.pa_page), and the host buffer is indexed by guest physical address
         * relative to r.ram_base_addr, not by the 4K page base (which was the bug making
         * every JIT entry read a NOP). */
        uint32_t entry_word = 0;
        if (r.mmu_on) {
            const uint64_t pa = r.pa_page | (entry_pc & 0xfffULL);
            if (r.ram != nullptr && pa >= r.ram_base_addr &&
                pa + 4 <= r.ram_base_addr + r.ram_size_addr)
                std::memcpy(&entry_word, r.ram + (pa - r.ram_base_addr), sizeof(entry_word));
            else if (!p2_read_phys_u32(pa, &entry_word))
                entry_word = static_cast<uint32_t>(xlt_host_probe_read(pa, 4));
        } else if (r.ram != nullptr && entry_pc >= r.ram_base_addr &&
                   entry_pc + 4 <= r.ram_base_addr + r.ram_size_addr) {
            std::memcpy(&entry_word, r.ram + (entry_pc - r.ram_base_addr),
                        sizeof(entry_word));
        }
        r.B.CreateCall(lp, {c64(r, entry_pc), c32(r, entry_word)});
    }
    /* All guest register allocas (x0-x30, v0-v31, sp, nzcv, slow_val, loop_budget) are
     * materialized lazily into entry_bb before its terminator on first use. */
    r.B.CreateBr(ensureBB(r, entry_pc));
}

} // namespace

std::unique_ptr<llvm::Module> translate_region(LLVMContext &context, uint64_t entry_pc,
                                               uint8_t *ram, uint64_t ram_base, uint64_t ram_size,
                                               uint64_t *instruction_count, std::string *error,
                                               const TranslateOptions &opts)
{
    const std::string fn_name = opts.sym_name.empty() ? ("g" + std::to_string(entry_pc))
                                                      : opts.sym_name;
    auto module = std::make_unique<Module>("r" + std::to_string(entry_pc), context);
    Type *i64 = Type::getInt64Ty(context);
    FunctionType *ft = FunctionType::get(
        i64, {PointerType::getUnqual(context), i64, i64, i64, i64, i64}, false);
    Function *fn = Function::Create(ft, Function::ExternalLinkage, fn_name, module.get());
    fn->getArg(0)->setName("cpu");
    fn->getArg(1)->setName("sp");
    fn->getArg(2)->setName("x0");
    fn->getArg(3)->setName("x1");
    fn->getArg(4)->setName("x2");
    fn->getArg(5)->setName("x3");

    Region r(context, module.get(), fn);
    r.ram = ram;
    r.ram_host_const = opts.ram_host_const;
    r.ram_base_addr = ram_base;
    r.ram_region_index = opts.ram_region_index;
    r.ram_region_base = opts.ram_region_base;
    r.ram_size_addr = ram_size;
    r.jit_mmu = opts.jit_mmu;
    r.mmu_on = opts.jit_mmu && opts.mmu_on;
    r.soft_tlb = r.mmu_on && opts.soft_tlb;
    r.mmu_mode = opts.mmu_mode;
    r.has_tlb_state = (opts.tlb_state != nullptr);
    r.tlb_table_addr = opts.tlb_table;
    r.tlb_epoch_addr = opts.tlb_epoch_ptr;
    r.tlb_hits_addr = opts.tlb_hits_ptr;
    r.chain_state_addr = opts.chain_state;
    r.page_base = entry_pc & ~0xfffULL;
    r.page_end = r.page_base + 0x1000ULL;
    r.pa_page = opts.pa_page & ~0xfffULL;
    r.cpu_arg = fn->getArg(0);
    r.sp_arg = fn->getArg(1);
    for (int i = 0; i < 4; i++)
        r.x_arg[i] = fn->getArg(2 + i);
    uint64_t count = 0;
    r.instruction_count = &count;
    r.page_splits = opts.page_splits;
    buildEntry(r, entry_pc);
    uint64_t last_reg_page = std::numeric_limits<uint64_t>::max();
    if (r.jit_mmu) {
        last_reg_page = entry_pc & ~0xfffULL;
        p2_register_compiled_page(last_reg_page, r.mmu_on ? r.pa_page : last_reg_page);
    }

    while (!r.wl.empty()) {
        uint64_t pc = r.wl.front();
        r.wl.pop_front();
        if (r.done.count(pc))
            continue;
        r.done.insert(pc);
        r.B.SetInsertPoint(r.bbs[pc]);
        for (int i = 0; i < 31; i++) {
            r.rvalid[i] = false;
            r.rv[i] = nullptr;
        }
        for (int i = 0; i < 32; i++) {
            r.vvalid[i] = false;
            r.vlo[i] = nullptr;
            r.vhi[i] = nullptr;
        }
        r.spvalid = false;
        r.fpcr_val = nullptr;
        r.fl = Flags();
        clearStlbCache(r);
        uint64_t p = pc;
        bool ended = false;
        while (!ended) {
            if (p != pc && r.bbs.count(p)) {
                flushFlags(r);
                r.B.CreateBr(r.bbs[p]);
                break;
            }
            uint32_t word = 0;
            if (!r.mmu_on) {
                const uint64_t cur_page = p & ~0xfffULL;
                if (r.jit_mmu && cur_page != last_reg_page) {
                    p2_register_compiled_page(cur_page, cur_page);
                    last_reg_page = cur_page;
                }
                if (opts.touched_pages != nullptr && cur_page != r.page_base) {
                    if (std::find(opts.touched_pages->begin(), opts.touched_pages->end(),
                                  cur_page) == opts.touched_pages->end()) {
                        opts.touched_pages->push_back(cur_page);
                    }
                }
            }
            if (r.mmu_on) {
                const uint64_t pa = r.pa_page | (p & 0xfffULL);
                if (pa >= r.ram_base_addr && pa + 4 <= r.ram_base_addr + r.ram_size_addr) {
                    std::memcpy(&word, ram + (pa - r.ram_base_addr), 4);
                } else if (!p2_read_phys_u32(pa, &word)) {
                    word = static_cast<uint32_t>(xlt_host_probe_read(pa, 4));
                }
            } else if (p >= r.ram_base_addr && p + 4 <= r.ram_base_addr + r.ram_size_addr) {
                std::memcpy(&word, ram + (p - r.ram_base_addr), 4);
            } else {
                /* Firmware can execute from pflash or another MMIO-backed region.
                 * Ask the host for the instruction word instead of rejecting the
                 * region; generated loads/stores already use the same path.
                 */
                word = static_cast<uint32_t>(xlt_host_probe_read(p, 4));
            }
            Insn insn = decode(p, word);
            ++count;
            ended = lift(r, insn, p);
            p += 4;
            if (!ended && r.mmu_on && p >= r.page_end) {
                if (r.page_splits != nullptr)
                    (*r.page_splits)++;
                emitExit(r, c64(r, p), true);
                ended = true;
            }
            // Bound straight-line runs; huge single MMU blocks inflate SoftTLB BB counts
            // and make LLVM's register allocator superlinear. With musttail block chaining,
            // 96-insn MMU regions chain across splits with negligible runtime overhead.
            if (!ended && opts.dump_split_pc != ~0ULL && p == opts.dump_split_pc) {
                /* XLT_DUMP_AT_PC: split so the dump pc is a block boundary. */
                emitExit(r, c64(r, p), true);
                ended = true;
            }
            if (!ended && opts.regs_split_lo != ~0ULL && p == opts.regs_split_lo) {
                /* XLT_REGS_TRACE window start: make it a block boundary so the dispatcher
                 * routes the window through the interpreter. */
                emitExit(r, c64(r, p), true);
                ended = true;
            }
            if (!ended && opts.regs_split_hi != ~0ULL && p == opts.regs_split_hi) {
                /* XLT_REGS_TRACE window end: resume the JIT right after the window. */
                emitExit(r, c64(r, p), true);
                ended = true;
            }
            if (!ended && opts.stop_split_pc != ~0ULL && p == opts.stop_split_pc) {
                /* Debug split: leave the PC at a block boundary so the dispatcher's
                 * XLT_STOP_PC / XLT_P2_AFTER_PC checks can see it. */
                emitExit(r, c64(r, p), true);
                ended = true;
            }
            static const uint64_t run_cap_env =
                std::getenv("XLT_RUN_CAP") != nullptr
                    ? std::strtoull(std::getenv("XLT_RUN_CAP"), nullptr, 0) * 4ULL
                    : 0ULL;
            const uint64_t run_cap_bytes =
                run_cap_env != 0 ? run_cap_env
                                 : (r.mmu_on ? (96ULL * 4ULL) : (256ULL * 4ULL));
            if (!ended && p - pc > run_cap_bytes) {
                emitExit(r, c64(r, p), true);
                ended = true;
            }
        }
    }

    finalizeRegion(r);
    if (instruction_count)
        *instruction_count = count;
    if (std::getenv("XLT_VERIFY_IR") != nullptr) {
        std::string verify_error;
        raw_string_ostream os(verify_error);
        if (verifyModule(*module, &os)) {
            if (error)
                *error = "LLVM verification failed for region 0x" +
                         std::to_string((unsigned long long)entry_pc) + ": " + os.str();
            return nullptr;
        }
    }
    return module;
}

} // namespace xlt
