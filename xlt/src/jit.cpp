// SPDX-License-Identifier: MIT
#include "vec.h"
/*
 * jit.cpp — LLVM ORC LLJIT wrapper.
 *
 * Each region is a separate module. The analysis managers and PassBuilder are created per
 * module (not cached in the JIT object): LLVM's managers key results by module/function pointer
 * addresses, and ORC recycles those addresses after taking ownership of a module. A long-lived
 * manager was the cause of a prototype SIGSEGV.
 */
#include "jit.h"

#include "code_cache.h"
#include "fp.h"

#include "exclusive.h"
#include "libxlt.h"
#include "lift.h"
#include "p2.h"

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/ExecutionEngine/Orc/CompileUtils.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/ADCE.h"
#include "llvm/Transforms/Scalar/DCE.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

using namespace llvm;
using namespace llvm::orc;

namespace xlt
{
namespace
{

uint64_t nowNs()
{
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

OptimizationLevel optimizationLevel()
{
    const char *env = std::getenv("XLT_OPT");
    if (!env)
        return OptimizationLevel::O2;
    switch (std::atoi(env)) {
    case 0:
        return OptimizationLevel::O0;
    case 1:
        return OptimizationLevel::O1;
    case 3:
        return OptimizationLevel::O3;
    default:
        return OptimizationLevel::O2;
    }
}

} // namespace

struct Jit::Impl {
    struct EpochTracker {
        ResourceTrackerSP rt;
        uint64_t modules = 0;
    };
    std::unique_ptr<LLJIT> jit; /* Single object linker + symbol table + executable allocator */
    std::unique_ptr<TargetMachine> hot_tm;
    std::unique_ptr<TargetMachine> cold_tm;
    std::unique_ptr<SimpleCompiler> hot_compiler;
    std::unique_ptr<SimpleCompiler> cold_compiler;
    std::unique_ptr<LLVMContext> ctx;
    static constexpr size_t kPinnedModules = 8192; /* disk hits kept across epoch flushes */
    static constexpr uint64_t kPinnedEpoch = ~static_cast<uint64_t>(0);
    std::unordered_map<uint64_t, EpochTracker> epoch_trackers;
    std::unordered_map<uint64_t, EpochTracker> page_trackers;
    std::unordered_map<uint64_t, std::vector<std::string>> page_syms;
    ResourceTrackerSP pinned_rt;
    std::unordered_set<std::string> pinned_syms;
    std::unordered_map<std::string, uint64_t> loaded_syms;
    std::unordered_map<uint64_t, Sha256Digest> page_digests;
    DiskCodeCache disk_cache;
    void *sym_ram = nullptr;
    void *sym_tlb_state = nullptr;
    void *sym_chain_state = nullptr;
    uint64_t live_module_count = 0;
    uint64_t reclaimed_module_count = 0;
    uint64_t reclaimed_epoch_count = 0;
    Timing timing;
};

Jit::Jit() : impl_(std::make_unique<Impl>()) {}

Jit::~Jit() = default;

bool Jit::init(std::string *error)
{
    static bool targets_initialized = false;
    if (!targets_initialized) {
        InitializeNativeTarget();
        InitializeNativeTargetAsmPrinter();
        InitializeNativeTargetAsmParser();
        /* LoopStrengthReduce pulls in ScalarEvolution, whose per-loop analysis dominates the
         * cost of compiling a promoted Hot block (~30-40 ms/block on XNU-sized functions).
         * Disabling it measured -24% total compile on bench.a64.elf with no execution change
         * (identical guest cycle counts), so keep it off for every tier. */
        static const char *cl_args[] = {"xlt", "-disable-lsr"};
        cl::ParseCommandLineOptions(2, cl_args, "", nullptr, nullptr,
                                    /*LongOptionsUseDoubleDash=*/false);
        targets_initialized = true;
    }

    auto jtmb = JITTargetMachineBuilder::detectHost();
    if (!jtmb) {
        if (error)
            *error = "target machine: " + toString(jtmb.takeError());
        return false;
    }
    jtmb->setRelocationModel(Reloc::PIC_);
    jtmb->setCodeModel(CodeModel::Small);
    jtmb->setCodeGenOptLevel(std::getenv("XLT_OPT") != nullptr ? CodeGenOptLevel::Default
                                                               : CodeGenOptLevel::Less);
    auto hot_tm = jtmb->createTargetMachine();
    if (!hot_tm) {
        if (error)
            *error = "hot TargetMachine: " + toString(hot_tm.takeError());
        return false;
    }

    auto cold_jtmb = JITTargetMachineBuilder::detectHost();
    if (!cold_jtmb) {
        if (error)
            *error = "cold target machine: " + toString(cold_jtmb.takeError());
        return false;
    }
    cold_jtmb->setRelocationModel(Reloc::PIC_);
    cold_jtmb->setCodeModel(CodeModel::Small);
    cold_jtmb->setCodeGenOptLevel(CodeGenOptLevel::None);
    cold_jtmb->getOptions().EnableFastISel = true;
    auto cold_tm = cold_jtmb->createTargetMachine();
    if (!cold_tm) {
        if (error)
            *error = "cold TargetMachine: " + toString(cold_tm.takeError());
        return false;
    }

    auto jit = LLJITBuilder().setJITTargetMachineBuilder(std::move(*jtmb)).create();
    if (!jit) {
        if (error)
            *error = "LLJIT: " + toString(jit.takeError());
        return false;
    }
    impl_->jit = std::move(*jit);
    impl_->hot_tm = std::move(*hot_tm);
    impl_->cold_tm = std::move(*cold_tm);
    impl_->hot_compiler = std::make_unique<SimpleCompiler>(*impl_->hot_tm);
    impl_->cold_compiler = std::make_unique<SimpleCompiler>(*impl_->cold_tm);
    impl_->ctx = std::make_unique<LLVMContext>();
    impl_->epoch_trackers.clear();
    impl_->loaded_syms.clear();
    impl_->page_digests.clear();
    impl_->disk_cache.close();
    if (code_cache_enabled_by_env()) {
        impl_->disk_cache.open();
    }
    impl_->sym_ram = nullptr;
    impl_->sym_tlb_state = nullptr;
    impl_->sym_chain_state = nullptr;
    impl_->live_module_count = 0;

    auto define_symbols = [&](LLJIT &target, std::string *err_out) -> bool {
        SymbolMap symbols;
        auto add_symbol = [&](const char *name, auto fn) {
            symbols[target.mangleAndIntern(name)] =
                ExecutorSymbolDef(ExecutorAddr::fromPtr(fn), JITSymbolFlags::Exported);
        };
        add_symbol("xlt_bad_mem", &xlt_bad_mem);
        add_symbol("xlt_unsupported", &xlt_unsupported);
        add_symbol("xlt_at_unsupported", &xlt_at_unsupported);
        add_symbol("xlt_semihost", &xlt_semihost);
        add_symbol("xlt_cntvct", &xlt_cntvct);
        add_symbol("xlt_host_read", &xlt_host_read);
        add_symbol("xlt_host_write", &xlt_host_write);
        add_symbol("xlt_host_probe_read", &xlt_host_probe_read);
        add_symbol("xlt_flat_faulted", &xlt_flat_faulted);
        add_symbol("xlt_sysreg_read", &xlt_sysreg_read);
        add_symbol("xlt_sysreg_write", &xlt_sysreg_write);
        add_symbol("xlt_pstate_write", &xlt_pstate_write);
        add_symbol("xlt_sp_write", &xlt_sp_write);
        add_symbol("xlt_fp_binary", &xlt_fp_binary);
        add_symbol("xlt_fp_fma", &xlt_fp_fma);
        add_symbol("xlt_fp_unary", &xlt_fp_unary);
        add_symbol("xlt_fp_minmax", &xlt_fp_minmax);
        add_symbol("xlt_vec_fp_minmax", &xlt_vec_fp_minmax);
        add_symbol("xlt_vec_fp_unary", &xlt_vec_fp_unary);
        add_symbol("xlt_vec_cnt", &xlt_vec_cnt);
        add_symbol("xlt_vec_rbit", &xlt_vec_rbit);
        add_symbol("xlt_vec_sq_unary", &xlt_vec_sq_unary);
        add_symbol("xlt_vec_abd", &xlt_vec_abd);
        add_symbol("xlt_vec_addp", &xlt_vec_addp);
        add_symbol("xlt_vec_addp_scalar", &xlt_vec_addp_scalar);
        add_symbol("xlt_vec_minmax", &xlt_vec_minmax);
        add_symbol("xlt_vec_minmaxp", &xlt_vec_minmaxp);
        add_symbol("xlt_vec_dup_elem", &xlt_vec_dup_elem);
        add_symbol("xlt_fp_round", &xlt_fp_round);
        add_symbol("xlt_fp_take_flags", &xlt_fp_take_flags);
        add_symbol("xlt_fpsr_or", &xlt::xlt_fpsr_or);
        add_symbol("xlt_fp_compare", &xlt_fp_compare);
        add_symbol("xlt_fp_from_int", &xlt_fp_from_int);
        add_symbol("xlt_fp_to_int", &xlt_fp_to_int);
        add_symbol("xlt_fp_to_int_rm", &xlt_fp_to_int_rm);
        add_symbol("xlt_fp_convert", &xlt_fp_convert);
        add_symbol("xlt_vec_logic", &xlt_vec_logic);
        add_symbol("xlt_vec_arith", &xlt_vec_arith);
        add_symbol("xlt_vec_unary", &xlt_vec_unary);
        add_symbol("xlt_vec_cmp", &xlt_vec_cmp);
        add_symbol("xlt_vec_bsl", &xlt_vec_bsl);
        add_symbol("xlt_vec_ext", &xlt_vec_ext);
        add_symbol("xlt_vec_movi", &xlt_vec_movi);
        add_symbol("xlt_vec_movi_imm", &xlt_vec_movi_imm);
        add_symbol("xlt_vec_fmov_imm", &xlt_vec_fmov_imm);
        add_symbol("xlt_vec_bic_imm", &xlt_vec_bic_imm);
        add_symbol("xlt_vec_orr_imm", &xlt_vec_orr_imm);
        add_symbol("xlt_vec_mul", &xlt_vec_mul);
        add_symbol("xlt_vec_mul_wide", &xlt_vec_mul_wide);
        add_symbol("xlt_vec_wide_addsub", &xlt_vec_wide_addsub);
        add_symbol("xlt_vec_widen_shift", &xlt_vec_widen_shift);
        add_symbol("xlt_vec_narrow", &xlt_vec_narrow);
        add_symbol("xlt_vec_addhn", &xlt_vec_addhn);
        add_symbol("xlt_vec_shift_imm", &xlt_vec_shift_imm);
        add_symbol("xlt_vec_shift_reg", &xlt_vec_shift_reg);
        add_symbol("xlt_vec_sat", &xlt_vec_sat);
        add_symbol("xlt_vec_tbl", &xlt_vec_tbl);
        add_symbol("xlt_vec_zip", &xlt_vec_zip);
        add_symbol("xlt_vec_rev", &xlt_vec_rev);
        add_symbol("xlt_vec_reduce", &xlt_vec_reduce);
        add_symbol("xlt_vec_adalp", &xlt_vec_adalp);
        add_symbol("xlt_vec_crypto", &xlt_vec_crypto);
        add_symbol("xlt_lse_op", &xlt_lse_op);
        add_symbol("xlt_lse_cas_match", &xlt_lse_cas_match);
        add_symbol("xlt_lse_fence", &xlt_lse_fence);
        add_symbol("xlt_vec_ld_struct", &xlt_vec_ld_struct);
        add_symbol("xlt_vec_st_struct", &xlt_vec_st_struct);
        add_symbol("xlt_fp_fmov_imm", &xlt_fp_fmov_imm);
        add_symbol("xlt_hvc", &xlt_hvc);
        add_symbol("xlt_lse_unsupported", &xlt_lse_unsupported);
        add_symbol("xlt_lse_align_fault", &xlt_lse_align_fault);
        add_symbol("xlt_mmu_slow_ld", &xlt_mmu_slow_ld);
        add_symbol("xlt_mmu_slow_st", &xlt_mmu_slow_st);
        add_symbol("xlt_record_sync_fault", &xlt_record_sync_fault);
        add_symbol("xlt_record_align_fault", &xlt_record_align_fault);
        add_symbol("xlt_request_p2_step", &xlt_request_p2_step);
        add_symbol("xlt_tlbi", &xlt_tlbi);
        add_symbol("xlt_tlbi_op", &xlt_tlbi_op);
        add_symbol("xlt_ic_invalidate", &xlt_ic_invalidate);
        add_symbol("xlt_ic_ivau", &xlt_ic_ivau);
        add_symbol("xlt_mmu_excl_reserve", &xlt_mmu_excl_reserve);
        add_symbol("xlt_mmu_excl_claim", &xlt_mmu_excl_claim);
        add_symbol("xlt_mmu_excl_claim_pair", &xlt_mmu_excl_claim_pair);
        add_symbol("xlt_excl_reserve", &xlt_excl_reserve);
        add_symbol("xlt_excl_claim", &xlt_excl_claim);
        add_symbol("xlt_excl_claim_pair", &xlt_excl_claim_pair);
        add_symbol("xlt_excl_invalidate", &xlt_excl_invalidate);
        add_symbol("xlt_excl_clrex", &xlt_excl_clrex);
        add_symbol("xlt_pcrec_enter", &xlt_pcrec_enter);
        add_symbol("xlt_pcrec_exit", &xlt_pcrec_exit);
        symbols[target.mangleAndIntern("xlt_excl_active")] =
            ExecutorSymbolDef(ExecutorAddr::fromPtr(&xlt_excl_active), JITSymbolFlags::Exported);
        if (auto err = target.getMainJITDylib().define(absoluteSymbols(std::move(symbols)))) {
            if (err_out)
                *err_out = "define host symbols: " + toString(std::move(err));
            return false;
        }
        return true;
    };
    if (!define_symbols(*impl_->jit, error))
        return false;
    return true;
}

BlockFn Jit::get(uint64_t pc, uint8_t *ram, uint64_t ram_base, uint64_t ram_size,
                 uint64_t *instruction_count, std::string *error, const TranslateOptions &opts)
{
    auto define_rt_sym = [&](const char *sym_name, void *addr, void *&cached_slot) -> bool {
        if (addr == nullptr || cached_slot == addr)
            return true;
        if (cached_slot != nullptr) {
            if (error)
                *error = std::string("runtime symbol ") + sym_name + " changed address";
            return false;
        }
        SymbolMap sm;
        sm[impl_->jit->mangleAndIntern(sym_name)] =
            ExecutorSymbolDef(ExecutorAddr::fromPtr(addr), JITSymbolFlags::Exported);
        if (auto err = impl_->jit->getMainJITDylib().define(absoluteSymbols(std::move(sm)))) {
            if (error)
                *error = std::string("define ") + sym_name + ": " + toString(std::move(err));
            return false;
        }
        cached_slot = addr;
        return true;
    };
    if (!define_rt_sym("xlt_sym_ram", ram, impl_->sym_ram) ||
        !define_rt_sym("xlt_sym_tlb_state", opts.tlb_state, impl_->sym_tlb_state) ||
        !define_rt_sym("xlt_sym_chain_state", opts.chain_state, impl_->sym_chain_state)) {
        return nullptr;
    }

    uint64_t t0 = nowNs();

    const char *opt_env = std::getenv("XLT_OPT");
    /* t368: first-tier (cold-block) codegen policy.
     *   fastisel (default) - FastISel codegen + Promote/EarlyCSE/DCE/SimplifyCFG
     *   lean               - FastISel codegen + the targeted scalar O1 pass set
     *   o1                 - O1 codegen machine + the O1 module pipeline
     * XLT_TIER1 accepts those names (unknown values fall back to fastisel). */
    const char *tier1_env = std::getenv("XLT_TIER1");
    int tier1_policy = 0;
    if (tier1_env != nullptr) {
        if (std::strcmp(tier1_env, "lean") == 0)
            tier1_policy = 1;
        else if (std::strcmp(tier1_env, "o1") == 0)
            tier1_policy = 2;
    }
    const bool first_tier_block = opt_env == nullptr && opts.jit_mmu && opts.opt_tier == 0;
    const bool use_cold =
        (opt_env != nullptr && std::atoi(opt_env) == 0) ||
        (opt_env == nullptr && opts.jit_mmu && opts.opt_tier == 0);
    const uint8_t req_tier = use_cold ? 0u : (opts.opt_tier == 1u ? 1u : 2u);
    const bool mmu_on = opts.jit_mmu && opts.mmu_on;
    const bool soft_tlb = mmu_on && opts.soft_tlb;
    const uint64_t code_page = mmu_on ? (opts.pa_page & ~0xfffULL) : (pc & ~0xfffULL);

    auto hash_guest_page = [&](uint64_t pg, Sha256Digest *out) -> bool {
        auto it = impl_->page_digests.find(pg);
        if (it != impl_->page_digests.end()) {
            *out = it->second;
            return true;
        }
        if (ram != nullptr && pg >= ram_base && pg + 4096ULL <= ram_base + ram_size) {
            *out = sha256_bytes(ram + (pg - ram_base), 4096u);
            impl_->page_digests.emplace(pg, *out);
            return true;
        }
        /* Pflash ROM window (0x00000000..0x04000000) is side-effect-free read-only code. */
        if (pg < 0x04000000ULL) {
            uint32_t buf[1024];
            for (uint32_t i = 0; i < 1024u; i++) {
                uint64_t a = pg + static_cast<uint64_t>(i) * 4ULL;
                uint32_t w = 0;
                if (!mmu_on || !p2_read_phys_u32(a, &w)) {
                    w = static_cast<uint32_t>(xlt_host_probe_read(a, 4));
                }
                buf[i] = w;
            }
            *out = sha256_bytes(buf, sizeof(buf));
            impl_->page_digests.emplace(pg, *out);
            return true;
        }
        return false;
    };

    auto hash_extra_pages = [&](const uint64_t *pages, size_t n, Sha256Digest *out) -> bool {
        if (n == 0) {
            *out = Sha256Digest{};
            return true;
        }
        Sha256 h;
        for (size_t i = 0; i < n; i++) {
            Sha256Digest pd;
            if (!hash_guest_page(pages[i], &pd))
                return false;
            h.update_u64(pages[i]);
            h.update(pd.bytes.data(), 32);
        }
        *out = h.finish();
        return true;
    };

    auto make_cache_key = [&](const Sha256Digest &page_digest, uint8_t tier) -> Sha256Digest {
        Sha256 h;
        const std::string ver = code_cache_version_tag();
        h.update(ver.data(), ver.size());
        h.update_u64(pc);
        h.update_u8(tier);
        const uint32_t cfg = (opts.jit_mmu ? 1u : 0u) | (mmu_on ? 2u : 0u) | (soft_tlb ? 4u : 0u) |
                             (opts.tlb_hits_ptr != nullptr ? 8u : 0u) |
                             (opts.chain_state != nullptr ? 16u : 0u) |
                             (opts.tlb_state != nullptr ? 32u : 0u) |
                             (static_cast<uint32_t>(opts.mmu_mode) << 8);
        h.update_u32(cfg);
        if (!mmu_on) {
            h.update_u64(ram_base);
            h.update_u64(ram_size);
        }
        h.update(page_digest.bytes.data(), 32);
        return h.finish();
    };

    auto load_object = [&](std::unique_ptr<MemoryBuffer> obj_buf, const std::string &sym_name,
                           bool from_disk) -> BlockFn {
        if (impl_->loaded_syms.count(sym_name) != 0) {
            auto sym = impl_->jit->lookup(sym_name);
            if (sym)
                return sym->toPtr<BlockFn>();
            consumeError(sym.takeError());
        }
        if (opts.jit_mmu && from_disk && impl_->pinned_syms.size() < Impl::kPinnedModules) {
            /* Objects restored from the disk cache were verified against the guest page digest,
             * so keeping them alive across code-epoch flushes is safe and avoids re-materialising
             * them through ORC on every SMC/IC IALLU. */
            if (!impl_->pinned_rt) {
                impl_->pinned_rt = impl_->jit->getMainJITDylib().createResourceTracker();
            }
            if (auto err = impl_->jit->addObjectFile(impl_->pinned_rt, std::move(obj_buf))) {
                if (error)
                    *error = "addObjectFile: " + toString(std::move(err));
                return nullptr;
            }
            impl_->pinned_syms.insert(sym_name);
            impl_->live_module_count++;
            impl_->loaded_syms[sym_name] = Impl::kPinnedEpoch;
        } else if (opts.jit_mmu && opts.code_epoch == Jit::kContentValidatedEpoch) {
            const uint64_t pg = opts.pa_page & ~0xfffULL;
            auto &tracker = impl_->page_trackers[pg];
            if (!tracker.rt) {
                tracker.rt = impl_->jit->getMainJITDylib().createResourceTracker();
            }
            if (auto err = impl_->jit->addObjectFile(tracker.rt, std::move(obj_buf))) {
                if (error)
                    *error = "addObjectFile: " + toString(std::move(err));
                return nullptr;
            }
            tracker.modules++;
            impl_->live_module_count++;
            impl_->loaded_syms[sym_name] = Jit::kContentValidatedEpoch;
            impl_->page_syms[pg].push_back(sym_name);
        } else if (opts.jit_mmu) {
            auto &tracker = impl_->epoch_trackers[opts.code_epoch];
            if (!tracker.rt) {
                tracker.rt = impl_->jit->getMainJITDylib().createResourceTracker();
            }
            if (auto err = impl_->jit->addObjectFile(tracker.rt, std::move(obj_buf))) {
                if (error)
                    *error = "addObjectFile: " + toString(std::move(err));
                return nullptr;
            }
            tracker.modules++;
            impl_->live_module_count++;
            impl_->loaded_syms[sym_name] = opts.code_epoch;
        } else {
            if (auto err = impl_->jit->addObjectFile(std::move(obj_buf))) {
                if (error)
                    *error = "addObjectFile: " + toString(std::move(err));
                return nullptr;
            }
            impl_->loaded_syms[sym_name] = 0;
        }
        auto sym = impl_->jit->lookup(sym_name);
        if (!sym) {
            if (error)
                *error = "lookup " + sym_name + ": " + toString(sym.takeError());
            return nullptr;
        }
        return sym->toPtr<BlockFn>();
    };

    const bool cache_active =
        impl_->disk_cache.is_open() && std::getenv("XLT_DUMP_IR") == nullptr &&
        std::getenv("XLT_VERIFY_IR") == nullptr;
    Sha256Digest page_digest{};
    Sha256Digest req_key{};
    bool can_cache = false;
    if (cache_active && hash_guest_page(code_page, &page_digest)) {
        can_cache = true;
        req_key = make_cache_key(page_digest, req_tier);

        /* On cold miss, prefer an already-cached Hot (tier 2) object from a prior run so
         * repeated boots run hot loops at full speed immediately with zero promotions. */
        DiskCacheLookupResult hit_res{};
        Sha256Digest hit_key{};
        bool disk_hit = false;
        if (req_tier == 0 && opt_env == nullptr) {
            Sha256Digest hot_key = make_cache_key(page_digest, 2u);
            if (impl_->disk_cache.lookup(hot_key, &hit_res)) {
                hit_key = hot_key;
                disk_hit = true;
            }
        }
        if (!disk_hit && impl_->disk_cache.lookup(req_key, &hit_res)) {
            hit_key = req_key;
            disk_hit = true;
        }
        if (disk_hit && hit_res.extra_page_count > 0) {
            Sha256Digest cur_extra{};
            if (!hash_extra_pages(hit_res.extra_pages, hit_res.extra_page_count, &cur_extra) ||
                cur_extra != hit_res.extra_digest) {
                disk_hit = false;
            }
        }
        if (disk_hit) {
            const std::string sym_name = "xlt_b_" + hit_key.hex(12);
            auto buf = MemoryBuffer::getMemBufferCopy(
                StringRef(reinterpret_cast<const char *>(hit_res.obj_data), hit_res.obj_size),
                sym_name);
            BlockFn fn = load_object(std::move(buf), sym_name, true);
            if (fn != nullptr) {
                if (opts.jit_mmu) {
                    const uint64_t va_pg = pc & ~0xfffULL;
                    p2_register_compiled_page(va_pg, mmu_on ? (opts.pa_page & ~0xfffULL) : va_pg);
                    for (uint8_t i = 0; i < hit_res.extra_page_count; i++) {
                        p2_register_compiled_page(hit_res.extra_pages[i], hit_res.extra_pages[i]);
                    }
                }
                if (instruction_count != nullptr)
                    *instruction_count = hit_res.insns;
                if (opts.page_splits != nullptr)
                    *opts.page_splits += hit_res.page_splits;
                if (opts.out_tier != nullptr)
                    *opts.out_tier = hit_res.opt_tier;
                uint64_t t2 = nowNs();
                impl_->timing.translate_ns = 0;
                impl_->timing.opt_jit_ns = t2 - t0;
                return fn;
            }
        }
    }

    TranslateOptions local_opts = opts;
    uint64_t region_splits = 0;
    std::vector<uint64_t> extra_pages;
    if (can_cache) {
        local_opts.sym_name = "xlt_b_" + req_key.hex(12);
        local_opts.page_splits = &region_splits;
        if (!mmu_on)
            local_opts.touched_pages = &extra_pages;
    }

    auto module = translate_region(*impl_->ctx, pc, ram, ram_base, ram_size, instruction_count,
                                   error, local_opts);
    uint64_t t1 = nowNs();
    if (!module)
        return nullptr;
    if (can_cache && opts.page_splits != nullptr)
        *opts.page_splits += region_splits;

    const bool cold_machine = use_cold && !(first_tier_block && tier1_policy == 2);
    TargetMachine &tm = cold_machine ? *impl_->cold_tm : *impl_->hot_tm;
    SimpleCompiler &compiler = cold_machine ? *impl_->cold_compiler : *impl_->hot_compiler;
    module->setDataLayout(tm.createDataLayout());
    module->setTargetTriple(tm.getTargetTriple().str());

    if (first_tier_block && tier1_policy == 1) {
        /* FastISel codegen plus the targeted scalar O1 pass set (no module/loop/CGSCC
         * pipeline): the extra InstCombine/ADCE rounds cost a few hundred us per block
         * and clean up the lifter's address arithmetic before FastISel sees it. */
        ModuleAnalysisManager mam;
        mam.registerPass([] { return PassInstrumentationAnalysis(); });
        FunctionAnalysisManager fam;
        fam.registerPass([] { return PassInstrumentationAnalysis(); });
        fam.registerPass([&] { return ModuleAnalysisManagerFunctionProxy(mam); });
        fam.registerPass([] { return DominatorTreeAnalysis(); });
        fam.registerPass([] { return PostDominatorTreeAnalysis(); });
        fam.registerPass([] { return AssumptionAnalysis(); });
        fam.registerPass([] { return TargetIRAnalysis(); });
        fam.registerPass([] { return TargetLibraryAnalysis(); });
        fam.registerPass([] { return AAManager(); });
        fam.registerPass([] { return OptimizationRemarkEmitterAnalysis(); });
        FunctionPassManager fpm;
        fpm.addPass(PromotePass());
        fpm.addPass(EarlyCSEPass(false));
        fpm.addPass(InstCombinePass());
        fpm.addPass(SimplifyCFGPass());
        fpm.addPass(ADCEPass());
        for (Function &fn : *module) {
            if (!fn.isDeclaration())
                fpm.run(fn, fam);
        }
    } else if (first_tier_block && tier1_policy == 2) {
        /* Direct O1: full O1 module pipeline on the O1 codegen machine. */
        LoopAnalysisManager lam;
        FunctionAnalysisManager fam;
        CGSCCAnalysisManager cgam;
        ModuleAnalysisManager mam;
        PassBuilder pb;
        pb.registerModuleAnalyses(mam);
        pb.registerCGSCCAnalyses(cgam);
        pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam);
        pb.crossRegisterProxies(lam, fam, cgam, mam);
        ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(OptimizationLevel::O1);
        mpm.run(*module, mam);
    } else if (first_tier_block) {
        /* Cold-block tier: direct FunctionAnalysisManager with only the 4 analyses
         * required by Mem2Reg/EarlyCSE/DCE/SimplifyCFG, skipping PassBuilder + 40+
         * unused module/loop/CGSCC analyses. */
        FunctionAnalysisManager fam;
        fam.registerPass([] { return PassInstrumentationAnalysis(); });
        fam.registerPass([] { return DominatorTreeAnalysis(); });
        fam.registerPass([] { return AssumptionAnalysis(); });
        fam.registerPass([] { return TargetIRAnalysis(); });
        fam.registerPass([] { return TargetLibraryAnalysis(); });
        FunctionPassManager fpm;
        fpm.addPass(PromotePass());
        fpm.addPass(EarlyCSEPass(false));
        fpm.addPass(DCEPass());
        fpm.addPass(SimplifyCFGPass());
        for (Function &fn : *module) {
            if (!fn.isDeclaration())
                fpm.run(fn, fam);
        }
    } else if (opt_env == nullptr && opts.jit_mmu && opts.opt_tier != 1) {
        /* Hot-block tier: targeted scalar JIT pipeline on a lean FunctionAnalysisManager
         * without quadratic module/loop/SLP passes or full PassBuilder setup. */
        ModuleAnalysisManager mam;
        mam.registerPass([] { return PassInstrumentationAnalysis(); });
        FunctionAnalysisManager fam;
        fam.registerPass([] { return PassInstrumentationAnalysis(); });
        fam.registerPass([&] { return ModuleAnalysisManagerFunctionProxy(mam); });
        fam.registerPass([] { return DominatorTreeAnalysis(); });
        fam.registerPass([] { return PostDominatorTreeAnalysis(); });
        fam.registerPass([] { return AssumptionAnalysis(); });
        fam.registerPass([] { return TargetIRAnalysis(); });
        fam.registerPass([] { return TargetLibraryAnalysis(); });
        fam.registerPass([] { return AAManager(); });
        fam.registerPass([] { return OptimizationRemarkEmitterAnalysis(); });
        FunctionPassManager fpm;
        fpm.addPass(PromotePass());
        fpm.addPass(EarlyCSEPass(false));
        fpm.addPass(InstCombinePass());
        fpm.addPass(SimplifyCFGPass());
        fpm.addPass(ADCEPass());
        for (Function &fn : *module) {
            if (!fn.isDeclaration())
                fpm.run(fn, fam);
        }
    } else {
        LoopAnalysisManager lam;
        FunctionAnalysisManager fam;
        CGSCCAnalysisManager cgam;
        ModuleAnalysisManager mam;
        PassBuilder pb;
        pb.registerModuleAnalyses(mam);
        pb.registerCGSCCAnalyses(cgam);
        pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam);
        pb.crossRegisterProxies(lam, fam, cgam, mam);
        if (opt_env != nullptr) {
            ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(optimizationLevel());
            mpm.run(*module, mam);
        } else if (opts.jit_mmu && opts.opt_tier == 1) {
            ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(OptimizationLevel::O1);
            mpm.run(*module, mam);
        } else {
            ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(OptimizationLevel::O2);
            mpm.run(*module, mam);
        }
    }

    if (const char *dump = std::getenv("XLT_DUMP_IR")) {
        if (!dump[0] || std::atoll(dump) == (long long)pc || !std::strcmp(dump, "all"))
            module->print(errs(), nullptr);
    }

    static std::atomic<uint64_t> module_serial{0};
    std::string base_name =
        local_opts.sym_name.empty() ? ("g" + std::to_string(pc)) : local_opts.sym_name;
    std::string name = (opts.jit_mmu && local_opts.sym_name.empty())
                           ? (base_name + "_" + std::to_string(module_serial++))
                           : base_name;
    if (name != base_name) {
        if (Function *entry = module->getFunction(base_name))
            entry->setName(name);
    }

    auto obj = compiler(*module);
    if (!obj) {
        if (error)
            *error = "compile " + name + ": " + toString(obj.takeError());
        return nullptr;
    }

    if (can_cache && extra_pages.size() <= 4u) {
        Sha256Digest extra_digest{};
        if (hash_extra_pages(extra_pages.data(), extra_pages.size(), &extra_digest)) {
            const uint64_t icount = instruction_count != nullptr ? *instruction_count : 0ULL;
            impl_->disk_cache.put(
                req_key, icount, static_cast<uint32_t>(region_splits), req_tier, extra_pages,
                extra_digest, reinterpret_cast<const uint8_t *>((*obj)->getBufferStart()),
                (*obj)->getBufferSize());
        }
    }

    BlockFn fn = load_object(std::move(*obj), name, false);
    if (fn == nullptr)
        return nullptr;
    if (opts.out_tier != nullptr)
        *opts.out_tier = req_tier;

    uint64_t t2 = nowNs();
    impl_->timing.translate_ns = t1 - t0;
    impl_->timing.opt_jit_ns = t2 - t1;
    return fn;
}

uint64_t Jit::reclaim_page(uint64_t pa_page)
{
    const uint64_t pg = pa_page & ~0xfffULL;
    auto it = impl_->page_trackers.find(pg);
    if (it == impl_->page_trackers.end())
        return 0;
    const uint64_t freed = it->second.modules;
    if (it->second.rt) {
        if (auto err = it->second.rt->remove()) {
            consumeError(std::move(err));
        }
    }
    impl_->live_module_count -= freed;
    impl_->reclaimed_module_count += freed;
    impl_->page_trackers.erase(it);
    auto sit = impl_->page_syms.find(pg);
    if (sit != impl_->page_syms.end()) {
        for (const auto &sym : sit->second)
            impl_->loaded_syms.erase(sym);
        impl_->page_syms.erase(sit);
    }
    return freed;
}

uint64_t Jit::reclaim_before(uint64_t min_live_epoch)
{
    uint64_t freed = 0;
    for (auto it = impl_->epoch_trackers.begin(); it != impl_->epoch_trackers.end();) {
        if (it->first < min_live_epoch) {
            if (it->second.rt) {
                if (auto err = it->second.rt->remove()) {
                    consumeError(std::move(err));
                }
            }
            freed += it->second.modules;
            impl_->live_module_count -= it->second.modules;
            impl_->reclaimed_module_count += it->second.modules;
            impl_->reclaimed_epoch_count++;
            it = impl_->epoch_trackers.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = impl_->loaded_syms.begin(); it != impl_->loaded_syms.end();) {
        if (it->second != Impl::kPinnedEpoch && it->second < min_live_epoch)
            it = impl_->loaded_syms.erase(it);
        else
            ++it;
    }
    return freed;
}

void Jit::invalidate_page_digests()
{
    impl_->page_digests.clear();
}

void Jit::flush_disk_cache()
{
    impl_->disk_cache.flush();
}

uint64_t Jit::disk_cache_hits() const
{
    return impl_->disk_cache.hits();
}

uint64_t Jit::disk_cache_writes() const
{
    return impl_->disk_cache.writes();
}

uint64_t Jit::live_modules() const
{
    return impl_->live_module_count;
}

uint64_t Jit::reclaimed_modules() const
{
    return impl_->reclaimed_module_count;
}

uint64_t Jit::reclaimed_epochs() const
{
    return impl_->reclaimed_epoch_count;
}

const Jit::Timing &Jit::timing() const
{
    return impl_->timing;
}

} // namespace xlt
