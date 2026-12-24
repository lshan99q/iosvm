// SPDX-License-Identifier: MIT
/*
 * minijit.h — lightweight x86-64 backend for the integer subset of the LLVM IR
 * emitted by lift.cpp.  LLVM's SelectionDAG/FastISel pipeline costs ~0.5 ms per
 * module even for a handful of instructions, which dominates xlt's boot time
 * (~10k-100k blocks).  This backend walks the (unoptimised) IR directly and
 * emits stack-slot based x86-64 code for the common opcodes.  Unsupported IR
 * returns false and the caller falls back to LLVM.
 */
#ifndef XLT_MINIJIT_H
#define XLT_MINIJIT_H

#include <cstdint>
#include <functional>
#include <string>

namespace llvm
{
class Module;
class Function;
}

namespace xlt
{

/* Compile the module's single defined function into executable memory.
 * resolve() must return the absolute address of external symbols used by the
 * function (helper functions and runtime globals).  On success *code is a
 * pointer to the emitted function (same ABI as the LLVM-compiled block). */
bool mini_compile(llvm::Module &module, llvm::Function *entry,
                  const std::function<bool(const std::string &, uint64_t *)> &resolve,
                  void **code, std::string *error, const char **unsupported_reason,
                  size_t *code_size = nullptr);

/* Stats for diagnostics. */
struct MiniStats
{
    uint64_t compiled = 0;
    uint64_t failed = 0;
    uint64_t bytes = 0;
};
MiniStats mini_stats();

} // namespace xlt

#endif
