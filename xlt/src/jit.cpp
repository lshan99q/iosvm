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

#include "fp.h"

#include "exclusive.h"
#include "libxlt.h"
#include "lift.h"

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/Error.h"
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
        ResourceTrackerSP hot_rt;
        ResourceTrackerSP cold_rt;
        uint64_t modules = 0;
    };
    std::unique_ptr<LLJIT> jit;      /* Hot tier (CodeGenOptLevel::Default) */
    std::unique_ptr<LLJIT> cold_jit; /* Cold tier (CodeGenOptLevel::None / FastISel) */
    std::unique_ptr<ThreadSafeContext> tsctx;
    std::unordered_map<uint64_t, EpochTracker> epoch_trackers;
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
        targets_initialized = true;
    }

    auto jtmb = JITTargetMachineBuilder::detectHost();
    if (!jtmb) {
        if (error)
            *error = "target machine: " + toString(jtmb.takeError());
        return false;
    }
    jtmb->setCodeGenOptLevel(std::getenv("XLT_OPT") != nullptr ? CodeGenOptLevel::Default
                                                               : CodeGenOptLevel::Less);
    auto jit = LLJITBuilder().setJITTargetMachineBuilder(std::move(*jtmb)).create();
    if (!jit) {
        if (error)
            *error = "LLJIT: " + toString(jit.takeError());
        return false;
    }
    impl_->jit = std::move(*jit);

    auto cold_jtmb = JITTargetMachineBuilder::detectHost();
    if (!cold_jtmb) {
        if (error)
            *error = "cold target machine: " + toString(cold_jtmb.takeError());
        return false;
    }
    cold_jtmb->setCodeGenOptLevel(CodeGenOptLevel::None);
    auto cjit = LLJITBuilder().setJITTargetMachineBuilder(std::move(*cold_jtmb)).create();
    if (!cjit) {
        if (error)
            *error = "cold LLJIT: " + toString(cjit.takeError());
        return false;
    }
    impl_->cold_jit = std::move(*cjit);
    impl_->tsctx = std::make_unique<ThreadSafeContext>(std::make_unique<LLVMContext>());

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
        add_symbol("xlt_sysreg_read", &xlt_sysreg_read);
        add_symbol("xlt_sysreg_write", &xlt_sysreg_write);
        add_symbol("xlt_pstate_write", &xlt_pstate_write);
        add_symbol("xlt_sp_write", &xlt_sp_write);
        add_symbol("xlt_fp_binary", &xlt_fp_binary);
        add_symbol("xlt_fp_unary", &xlt_fp_unary);
        add_symbol("xlt_fp_minmax", &xlt_fp_minmax);
        add_symbol("xlt_vec_fp_minmax", &xlt_vec_fp_minmax);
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
        symbols[target.mangleAndIntern("xlt_excl_active")] =
            ExecutorSymbolDef(ExecutorAddr::fromPtr(&xlt_excl_active), JITSymbolFlags::Exported);
        if (auto err = target.getMainJITDylib().define(absoluteSymbols(std::move(symbols)))) {
            if (err_out)
                *err_out = "define host symbols: " + toString(std::move(err));
            return false;
        }
        return true;
    };
    if (!define_symbols(*impl_->jit, error) || !define_symbols(*impl_->cold_jit, error))
        return false;
    return true;
}

BlockFn Jit::get(uint64_t pc, uint8_t *ram, uint64_t ram_base, uint64_t ram_size,
                 uint64_t *instruction_count, std::string *error, const TranslateOptions &opts)
{
    uint64_t t0 = nowNs();
    auto module = translate_region(*impl_->tsctx->getContext(), pc, ram, ram_base, ram_size,
                                   instruction_count, error, opts);
    uint64_t t1 = nowNs();
    if (!module)
        return nullptr;

    const char *opt_env = std::getenv("XLT_OPT");
    if (opt_env == nullptr && opts.jit_mmu && opts.opt_tier == 0) {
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
    std::string base_name = "g" + std::to_string(pc);
    std::string name =
        opts.jit_mmu ? (base_name + "_" + std::to_string(module_serial++)) : base_name;
    if (opts.jit_mmu) {
        if (Function *entry = module->getFunction(base_name))
            entry->setName(name);
    }
    const bool use_cold =
        (opt_env != nullptr && std::atoi(opt_env) == 0) ||
        (opt_env == nullptr && opts.jit_mmu && opts.opt_tier == 0);
    LLJIT &target_jit = use_cold ? *impl_->cold_jit : *impl_->jit;

    if (opts.jit_mmu) {
        auto &tracker = impl_->epoch_trackers[opts.code_epoch];
        ResourceTrackerSP &rt = use_cold ? tracker.cold_rt : tracker.hot_rt;
        if (!rt) {
            rt = target_jit.getMainJITDylib().createResourceTracker();
        }
        if (auto err =
                target_jit.addIRModule(rt, ThreadSafeModule(std::move(module), *impl_->tsctx))) {
            if (error)
                *error = "addIRModule: " + toString(std::move(err));
            return nullptr;
        }
        tracker.modules++;
        impl_->live_module_count++;
    } else {
        if (auto err =
                target_jit.addIRModule(ThreadSafeModule(std::move(module), *impl_->tsctx))) {
            if (error)
                *error = "addIRModule: " + toString(std::move(err));
            return nullptr;
        }
    }
    auto sym = target_jit.lookup(name);
    if (!sym) {
        if (error)
            *error = "lookup " + name + ": " + toString(sym.takeError());
        return nullptr;
    }

    uint64_t t2 = nowNs();
    impl_->timing.translate_ns = t1 - t0;
    impl_->timing.opt_jit_ns = t2 - t1;
    return sym->toPtr<BlockFn>();
}

uint64_t Jit::reclaim_before(uint64_t min_live_epoch)
{
    uint64_t freed = 0;
    for (auto it = impl_->epoch_trackers.begin(); it != impl_->epoch_trackers.end();) {
        if (it->first < min_live_epoch) {
            if (it->second.hot_rt) {
                if (auto err = it->second.hot_rt->remove()) {
                    consumeError(std::move(err));
                }
            }
            if (it->second.cold_rt) {
                if (auto err = it->second.cold_rt->remove()) {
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
    return freed;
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
