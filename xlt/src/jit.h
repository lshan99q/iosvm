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

    /* Host RAM region table (pointer array) published to translated code through the
     * xlt_sym_ram_regions symbol. Must be called before init(). */
    void set_ram_region_table(void *const *table, size_t count);

    /* Initialise LLJIT and register the host helper symbols. */
    bool init(std::string *error);

    /* Translate, optimise and JIT the region at pc. Returns nullptr on failure. */
    /* `ram_region_index`: >= 0 selects a host RAM region table entry; generated code loads
     * the host pointer from the table, which keeps objects relocatable across processes. */
    BlockFn get(uint64_t pc, uint8_t *ram, uint64_t ram_base, uint64_t ram_size,
                uint64_t *instruction_count, std::string *error,
                const TranslateOptions &opts = TranslateOptions{}, int ram_region_index = -1);

    /* Reclaim all ORC JIT modules bound to code_epoch < min_live_epoch via ResourceTracker.
     * Must only be called when no translated block from those epochs is on the call stack. */
    uint64_t reclaim_before(uint64_t min_live_epoch);
    uint64_t live_modules() const;
    uint64_t reclaimed_modules() const;
    uint64_t reclaimed_epochs() const;
    uint64_t slab_count() const;
    uint64_t slab_bytes() const;

    /* Persistent on-disk ELF object cache maintenance and counters. */
    void invalidate_page_digests();
    void flush_disk_cache();
    uint64_t disk_cache_hits() const;
    uint64_t disk_cache_writes() const;

    /* Timings of the most recent get(), in nanoseconds. */
    struct Timing {
        uint64_t translate_ns = 0; /* IR construction */
        uint64_t pass_ns = 0;      /* LLVM optimization pipeline */
        uint64_t codegen_ns = 0;   /* object emission + symbol resolution */
        uint64_t codegen_obj_ns = 0; /* object emission only */
        uint64_t load_ns = 0;        /* ORC addObjectFile + symbol lookup */
        uint64_t diskput_ns = 0;     /* disk cache key/store */
        uint64_t opt_jit_ns = 0;   /* pass_ns + codegen_ns (kept as one total) */
    };
    /* Thread-safe snapshot (M1.32bu: guarded by the per-Jit mutex). */
    Timing timing() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace xlt

#endif /* XLT_JIT_H */
