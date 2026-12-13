// SPDX-License-Identifier: MIT
/*
 * jit.h — the LLVM ORC wrapper used by the xlt engine.
 *
 * Every module gets a fresh analysis-manager set and a fresh PassBuilder. A long-lived
 * ModuleAnalysisManager caches results keyed by pointers that ORC recycles, which is the crash
 * the prototype hit; keeping the managers local to get() avoids it.
 */
#ifndef XLT_JIT_H
#define XLT_JIT_H

#include "lift.h"
#include "xlt.h"

#include <cstdint>
#include <memory>
#include <string>

namespace xlt
{

class Jit
{
  public:
    Jit();
    ~Jit();
    Jit(const Jit &) = delete;
    Jit &operator=(const Jit &) = delete;

    /* Initialise LLJIT and register the host helper symbols. */
    bool init(std::string *error);

    /* Translate, optimise and JIT the region at pc. Returns nullptr on failure. */
    BlockFn get(uint64_t pc, uint8_t *ram, uint64_t ram_base, uint64_t ram_size,
                uint64_t *instruction_count, std::string *error,
                const TranslateOptions &opts = TranslateOptions{});

    /* Sentinel code_epoch for MMU blocks tracked per 4 KiB physical page so unchanged
     * pages survive IC IALLU while modified pages are reclaimed individually. */
    static constexpr uint64_t kContentValidatedEpoch = ~static_cast<uint64_t>(0) - 2ULL;

    /* Reclaim all ORC JIT modules bound to code_epoch < min_live_epoch via ResourceTracker.
     * Must only be called when no translated block from those epochs is on the call stack. */
    uint64_t reclaim_before(uint64_t min_live_epoch);
    /* Reclaim all content-validated ORC JIT modules bound to a modified 4 KiB physical page. */
    uint64_t reclaim_page(uint64_t pa_page);
    uint64_t live_modules() const;
    uint64_t reclaimed_modules() const;
    uint64_t reclaimed_epochs() const;

    /* Persistent on-disk ELF object cache maintenance and counters. */
    void invalidate_page_digests();
    void flush_disk_cache();
    uint64_t disk_cache_hits() const;
    uint64_t disk_cache_writes() const;

    /* Timings of the most recent get(), in nanoseconds. */
    struct Timing {
        uint64_t translate_ns = 0;
        uint64_t opt_jit_ns = 0;
    };
    const Timing &timing() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace xlt

#endif /* XLT_JIT_H */
