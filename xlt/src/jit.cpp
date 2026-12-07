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

#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"

#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <atomic>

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
    std::unique_ptr<LLJIT> jit;
    std::unique_ptr<ThreadSafeContext> tsctx;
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
    jtmb->setCodeGenOptLevel(CodeGenOptLevel::Default);
    auto jit = LLJITBuilder().setJITTargetMachineBuilder(std::move(*jtmb)).create();
    if (!jit) {
        if (error)
            *error = "LLJIT: " + toString(jit.takeError());
        return false;
    }
    impl_->jit = std::move(*jit);
    impl_->tsctx = std::make_unique<ThreadSafeContext>(std::make_unique<LLVMContext>());

    SymbolMap symbols;
    auto add_symbol = [&](const char *name, auto fn) {
        symbols[impl_->jit->mangleAndIntern(name)] =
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
    add_symbol("xlt_excl_reserve", &xlt_excl_reserve);
    add_symbol("xlt_excl_claim", &xlt_excl_claim);
    add_symbol("xlt_excl_claim_pair", &xlt_excl_claim_pair);
    add_symbol("xlt_excl_invalidate", &xlt_excl_invalidate);
    add_symbol("xlt_excl_clrex", &xlt_excl_clrex);
    symbols[impl_->jit->mangleAndIntern("xlt_excl_active")] =
        ExecutorSymbolDef(ExecutorAddr::fromPtr(&xlt_excl_active), JITSymbolFlags::Exported);
    if (auto err = impl_->jit->getMainJITDylib().define(absoluteSymbols(std::move(symbols)))) {
        if (error)
            *error = "define host symbols: " + toString(std::move(err));
        return false;
    }
    return true;
}

BlockFn Jit::get(uint64_t pc, uint8_t *ram, uint64_t ram_base, uint64_t ram_size,
                 uint64_t *instruction_count, std::string *error)
{
    uint64_t t0 = nowNs();
    auto module = translate_region(*impl_->tsctx->getContext(), pc, ram, ram_base, ram_size,
                                   instruction_count, error);
    uint64_t t1 = nowNs();
    if (!module)
        return nullptr;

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
    ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(optimizationLevel());
    mpm.run(*module, mam);

    if (const char *dump = std::getenv("XLT_DUMP_IR")) {
        if (!dump[0] || std::atoll(dump) == (long long)pc || !std::strcmp(dump, "all"))
            module->print(errs(), nullptr);
    }

    std::string name = "g" + std::to_string(pc);
    if (auto err = impl_->jit->addIRModule(ThreadSafeModule(std::move(module), *impl_->tsctx))) {
        if (error)
            *error = "addIRModule: " + toString(std::move(err));
        return nullptr;
    }
    auto sym = impl_->jit->lookup(name);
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

const Jit::Timing &Jit::timing() const
{
    return impl_->timing;
}

} // namespace xlt
