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

#include <mutex>

#include "minijit.h"
#include "code_cache.h"
#include "crash_diag.h"
#include "direct_jit.h"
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
#include "llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h"
#include "llvm/ExecutionEngine/Orc/CompileUtils.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h"
#include "llvm/ExecutionEngine/Orc/Shared/AllocationActions.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/Memory.h"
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

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace llvm;
using namespace llvm::orc;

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
static std::mutex g_hwmmu_rej_by_pc_mu;
static std::unordered_map<uint64_t, std::string> g_hwmmu_rej_by_pc;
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

#if defined(__unix__) || defined(__APPLE__)
/* Sub-page slab JITLinkMemoryManager: packs all segments of each translated block contiguously
 * inside large RWX slabs (default 16 MiB).
 *
 * LLVM's default InProcessMemoryManager calls mmap + mprotect per module (2-3 VMAs and 8-12 KiB
 * per ~300-byte xlt block). On iOS 27 userspace bring-up (t178y, SpringBoard + UIKit across
 * 2 AP vCPUs + SEP), ~200k+ live blocks exhausted Linux's vm.max_map_count (1,048,576) and
 * bloated RSS by >4 GiB with page-padding waste. Packing blocks into 16 MiB slabs cuts VMA
 * count by >10,000x, slashes JIT RAM usage by ~10-30x, guarantees +/-16 MiB proximity for
 * CodeModel::Small relocations, and unmaps full slabs immediately when ResourceTracker::remove()
 * drains an epoch.
 *
 * Opt-out via XLT_JIT_SLAB=0 (falls back to LLVM's default InProcessMemoryManager). Slab size
 * is tunable via XLT_JIT_SLAB_BYTES (default 16 MiB, clamped to [64 KiB, 256 MiB]). */
class SlabJITLinkMemoryManager final : public jitlink::JITLinkMemoryManager
{
  public:
    explicit SlabJITLinkMemoryManager(size_t slab_size, size_t page_size)
        : slab_size_(slab_size), page_size_(page_size)
    {
    }

    ~SlabJITLinkMemoryManager() override
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (Slab *s : slabs_) {
            if (s != nullptr) {
                if (s->base != nullptr)
                    ::munmap(s->base, s->capacity);
                delete s;
            }
        }
        slabs_.clear();
        current_slab_ = nullptr;
        active_slabs_.store(0, std::memory_order_relaxed);
        active_bytes_.store(0, std::memory_order_relaxed);
    }

    static bool rwx_mmap_supported(size_t page_size)
    {
        void *p = ::mmap(nullptr, page_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return false;
        ::munmap(p, page_size);
        return true;
    }

    uint64_t active_slabs() const { return active_slabs_.load(std::memory_order_relaxed); }
    uint64_t active_bytes() const { return active_bytes_.load(std::memory_order_relaxed); }

    void allocate(const jitlink::JITLinkDylib * /*JD*/, jitlink::LinkGraph &G,
                  OnAllocatedFunction OnAllocated) override
    {
        jitlink::BasicLayout BL(G);

        /* Pass 1: inspect segments to compute worst-case size & max alignment. */
        size_t max_align = 16;
        size_t total_raw = 0;
        bool has_alloc = false;
        for (auto &KV : BL.segments()) {
            if (KV.first.getMemLifetime() == orc::MemLifetime::NoAlloc)
                continue;
            has_alloc = true;
            const size_t align = std::max<size_t>(16, KV.second.Alignment.value());
            if (align > max_align)
                max_align = align;
            total_raw = alignTo(total_raw, align);
            total_raw += KV.second.ContentSize + KV.second.ZeroFillSize;
        }

        if (!has_alloc) {
            if (auto Err = BL.apply()) {
                OnAllocated(std::move(Err));
                return;
            }
            OnAllocated(std::make_unique<SlabInFlightAlloc>(*this, nullptr, nullptr, 0,
                                                            std::move(BL)));
            return;
        }

        auto compute_end_offset = [&](const Slab *s) -> size_t {
            const uintptr_t base_addr = reinterpret_cast<uintptr_t>(s->base);
            uintptr_t cur = base_addr + s->used;
            for (auto &KV : BL.segments()) {
                if (KV.first.getMemLifetime() == orc::MemLifetime::NoAlloc)
                    continue;
                const size_t align = std::max<size_t>(16, KV.second.Alignment.value());
                cur = alignTo(cur, align);
                cur += KV.second.ContentSize + KV.second.ZeroFillSize;
            }
            return static_cast<size_t>(cur - base_addr);
        };

        Slab *chosen = nullptr;
        size_t start_used = 0;
        size_t end_used = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (current_slab_ != nullptr) {
                const size_t cand_end = compute_end_offset(current_slab_);
                if (cand_end <= current_slab_->capacity) {
                    chosen = current_slab_;
                    start_used = chosen->used;
                    end_used = cand_end;
                }
            }
            if (chosen == nullptr) {
                /* Reserve enough space for alignment slack if max_align > page_size_. */
                const size_t slack = max_align > page_size_ ? max_align : 0;
                const size_t req = alignTo(std::max(slab_size_, total_raw + slack), page_size_);
                void *mem = ::mmap(nullptr, req, PROT_READ | PROT_WRITE | PROT_EXEC,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (mem == MAP_FAILED) {
                    const int err_no = errno;
                    OnAllocated(make_error<StringError>(
                        "SlabJITLinkMemoryManager: mmap(" + std::to_string(req) +
                            ") failed: " + std::string(std::strerror(err_no)),
                        inconvertibleErrorCode()));
                    return;
                }
                auto *s = new Slab{};
                s->base = static_cast<uint8_t *>(mem);
                s->capacity = req;
                s->used = 0;
                s->live_allocs = 0;
                slabs_.push_back(s);
                active_slabs_.fetch_add(1, std::memory_order_relaxed);
                active_bytes_.fetch_add(req, std::memory_order_relaxed);
                /* If the old current_slab_ had no live allocations (e.g. a single oversized
                 * allocation forced a bigger slab), keep the larger one as current only if it
                 * is a normal slab; otherwise retire the empty old slab. */
                if (current_slab_ != nullptr && current_slab_->live_allocs == 0) {
                    retire_slab_locked(current_slab_);
                }
                current_slab_ = s;
                chosen = s;
                start_used = 0;
                end_used = compute_end_offset(chosen);
                if (end_used > chosen->capacity) {
                    retire_slab_locked(chosen);
                    current_slab_ = nullptr;
                    OnAllocated(make_error<StringError>(
                        "SlabJITLinkMemoryManager: layout exceeded allocated slab capacity",
                        inconvertibleErrorCode()));
                    return;
                }
            }
            chosen->used = end_used;
            chosen->live_allocs++;
        }

        /* Pass 2: assign WorkingMem and Addr to each segment inside chosen slab. */
        const uintptr_t base_addr = reinterpret_cast<uintptr_t>(chosen->base);
        uintptr_t cur = base_addr + start_used;
        for (auto &KV : BL.segments()) {
            if (KV.first.getMemLifetime() == orc::MemLifetime::NoAlloc)
                continue;
            auto &Seg = KV.second;
            const size_t align = std::max<size_t>(16, Seg.Alignment.value());
            cur = alignTo(cur, align);
            char *ptr = reinterpret_cast<char *>(cur);
            Seg.WorkingMem = ptr;
            Seg.Addr = orc::ExecutorAddr::fromPtr(ptr);
            if (Seg.ZeroFillSize > 0) {
                std::memset(ptr + Seg.ContentSize, 0, Seg.ZeroFillSize);
            }
            cur += Seg.ContentSize + Seg.ZeroFillSize;
        }

        if (auto Err = BL.apply()) {
            release_alloc(chosen, start_used, end_used);
            OnAllocated(std::move(Err));
            return;
        }

        OnAllocated(std::make_unique<SlabInFlightAlloc>(
            *this, chosen, chosen->base + start_used, end_used - start_used, std::move(BL)));
    }

    using jitlink::JITLinkMemoryManager::allocate;

    void deallocate(std::vector<FinalizedAlloc> Allocs,
                    OnDeallocatedFunction OnDeallocated) override
    {
        Error Err = Error::success();
        std::vector<Slab *> to_release;
        to_release.reserve(Allocs.size());
        for (auto &Alloc : Allocs) {
            auto *Info = Alloc.release().toPtr<FinalizedAllocInfo *>();
            if (Info == nullptr)
                continue;
            if (!Info->dealloc_actions.empty()) {
                Err = joinErrors(std::move(Err),
                                 orc::shared::runDeallocActions(Info->dealloc_actions));
            }
            if (Info->slab != nullptr)
                to_release.push_back(Info->slab);
            delete Info;
        }
        if (!to_release.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            for (Slab *s : to_release) {
                if (s->live_allocs > 0)
                    s->live_allocs--;
                if (s->live_allocs == 0) {
                    if (s == current_slab_) {
                        s->used = 0;
                    } else {
                        retire_slab_locked(s);
                    }
                }
            }
        }
        OnDeallocated(std::move(Err));
    }

    using jitlink::JITLinkMemoryManager::deallocate;

  private:
    struct Slab {
        uint8_t *base = nullptr;
        size_t capacity = 0;
        size_t used = 0;
        uint64_t live_allocs = 0;
    };

    struct FinalizedAllocInfo {
        Slab *slab = nullptr;
        std::vector<orc::shared::WrapperFunctionCall> dealloc_actions;
    };

    class SlabInFlightAlloc final : public jitlink::JITLinkMemoryManager::InFlightAlloc
    {
      public:
        SlabInFlightAlloc(SlabJITLinkMemoryManager &parent, Slab *slab, void *range_base,
                          size_t range_size, jitlink::BasicLayout BL)
            : parent_(parent), slab_(slab), range_base_(range_base), range_size_(range_size),
              BL_(std::move(BL))
        {
        }

        void finalize(OnFinalizedFunction OnFinalized) override
        {
            if (range_base_ != nullptr && range_size_ > 0) {
                sys::Memory::InvalidateInstructionCache(range_base_, range_size_);
            }
            auto DeallocActions = orc::shared::runFinalizeActions(BL_.graphAllocActions());
            if (!DeallocActions) {
                parent_.release_alloc(slab_, 0, 0);
                slab_ = nullptr;
                OnFinalized(DeallocActions.takeError());
                return;
            }
            auto *Info = new FinalizedAllocInfo{slab_, std::move(*DeallocActions)};
            slab_ = nullptr;
            OnFinalized(FinalizedAlloc(orc::ExecutorAddr::fromPtr(Info)));
        }

        void abandon(OnAbandonedFunction OnAbandoned) override
        {
            parent_.release_alloc(slab_, 0, 0);
            slab_ = nullptr;
            OnAbandoned(Error::success());
        }

      private:
        SlabJITLinkMemoryManager &parent_;
        Slab *slab_;
        void *range_base_;
        size_t range_size_;
        jitlink::BasicLayout BL_;
    };

    void retire_slab_locked(Slab *s)
    {
        auto it = std::find(slabs_.begin(), slabs_.end(), s);
        if (it != slabs_.end())
            slabs_.erase(it);
        if (s->base != nullptr) {
            ::munmap(s->base, s->capacity);
            active_slabs_.fetch_sub(1, std::memory_order_relaxed);
            active_bytes_.fetch_sub(s->capacity, std::memory_order_relaxed);
        }
        delete s;
    }

    void release_alloc(Slab *s, size_t rollback_start, size_t expected_end)
    {
        if (s == nullptr)
            return;
        std::lock_guard<std::mutex> lk(mu_);
        if (expected_end != 0 && s->used == expected_end)
            s->used = rollback_start;
        if (s->live_allocs > 0)
            s->live_allocs--;
        if (s->live_allocs == 0) {
            if (s == current_slab_) {
                s->used = 0;
            } else {
                retire_slab_locked(s);
            }
        }
    }

    size_t slab_size_;
    size_t page_size_;
    mutable std::mutex mu_;
    std::vector<Slab *> slabs_;
    Slab *current_slab_ = nullptr;
    std::atomic<uint64_t> active_slabs_{0};
    std::atomic<uint64_t> active_bytes_{0};
};

bool slab_allocator_enabled()
{
    const char *env = std::getenv("XLT_JIT_SLAB");
    if (env == nullptr || env[0] == '\0')
        return true;
    return std::strcmp(env, "0") != 0 && std::strcmp(env, "false") != 0 &&
           std::strcmp(env, "off") != 0;
}

size_t slab_allocator_bytes(size_t page_size)
{
    constexpr size_t kMinSlab = 64ULL << 10;
    constexpr size_t kDefaultSlab = 16ULL << 20;
    constexpr size_t kMaxSlab = 256ULL << 20;
    size_t req = kDefaultSlab;
    if (const char *env = std::getenv("XLT_JIT_SLAB_BYTES")) {
        if (env[0] != '\0') {
            const unsigned long long parsed = std::strtoull(env, nullptr, 0);
            if (parsed > 0)
                req = static_cast<size_t>(parsed);
        }
    }
    req = std::clamp(req, kMinSlab, kMaxSlab);
    return alignTo(req, page_size);
}
#endif

/* XLT_JITMAP: optional guest-PC -> machine-code map for profiling.  Records every block
 * compiled by the mini backend; when the host profiler writes its raw PC samples at exit,
 * xlt_jitmap_dump_hot() attributes them to blocks and dumps the hottest blocks' code. */
struct JitMapEntry {
    uint64_t pc;
    uintptr_t base;
    uint32_t size;
    uint32_t kind; /* 0 = mini */
};
std::mutex g_jmap_mu;
std::vector<JitMapEntry> g_jmap;
std::string g_jmap_file;
std::once_flag g_jmap_once;

void jmap_record(uint64_t pc, const void *code, size_t size, uint32_t kind)
{
    std::call_once(g_jmap_once, []() {
        const char *f = std::getenv("XLT_JITMAP");
        if (f != nullptr && f[0] != '\0') g_jmap_file = f;
    });
    if (g_jmap_file.empty()) return;
    std::lock_guard<std::mutex> lk(g_jmap_mu);
    g_jmap.push_back({pc, reinterpret_cast<uintptr_t>(code), static_cast<uint32_t>(size), kind});
}

} // namespace

void jmap_record_direct(uint64_t pc, const void *code, size_t size)
{
    jmap_record(pc, code, size, 1);
}

extern "C" void xlt_jitmap_dump_hot(const uintptr_t *pcs, size_t n)
{
    if (g_jmap_file.empty()) return;
    std::vector<JitMapEntry> ents;
    {
        std::lock_guard<std::mutex> lk(g_jmap_mu);
        ents = g_jmap;
    }
    if (ents.empty()) return;
    std::sort(ents.begin(), ents.end(), [](const JitMapEntry &a, const JitMapEntry &b) {
        return a.base < b.base;
    });
    std::vector<uint64_t> counts(ents.size(), 0);
    for (size_t i = 0; i < n; i++) {
        const uintptr_t pc = pcs[i];
        size_t lo = 0, hi = ents.size();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (ents[mid].base <= pc)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo == 0) continue;
        const JitMapEntry &e = ents[lo - 1];
        if (pc >= e.base && pc < e.base + e.size) counts[lo - 1]++;
    }
    std::vector<size_t> order(ents.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&](size_t a, size_t b) { return counts[a] > counts[b]; });
    FILE *f = std::fopen(g_jmap_file.c_str(), "w");
    if (f == nullptr) return;
    size_t written = 0;
    for (size_t oi = 0; oi < order.size(); oi++) {
        const size_t i = order[oi];
        if (counts[i] == 0) break;
        std::fprintf(f, "BLOCK %zu pc=%llx base=%llx size=%u kind=%u samples=%llu\n", oi,
                     (unsigned long long)ents[i].pc, (unsigned long long)ents[i].base,
                     ents[i].size, ents[i].kind, (unsigned long long)counts[i]);
        if (oi < 128) {
            const uint8_t *p = reinterpret_cast<const uint8_t *>(ents[i].base);
            const size_t lim = std::min<size_t>(ents[i].size, 65536);
            for (size_t off = 0; off < lim; off += 32) {
                std::fprintf(f, "B ");
                const size_t end = std::min<size_t>(off + 32, lim);
                for (size_t k = off; k < end; k++) std::fprintf(f, "%02x", p[k]);
                std::fprintf(f, "\n");
            }
        }
        written++;
    }
    std::fprintf(f, "TOTAL samples=%zu blocks_with_samples=%zu blocks=%zu\n", n, written,
                 ents.size());
    std::fclose(f);
}

/* M1.32bu: one Jit (and with it one LLVMContext, LLJIT, two TargetMachines and their
 * SimpleCompilers) belongs to a single LibXlt / engine and is shared by all of that
 * engine's vCPUs.  The QEMU accelerator runs each vCPU on its own host thread and holds
 * only a per-vCPU engine lock around xlt_engine_run_vcpu(), so two vCPUs of the same
 * engine can reach Jit::get() at the same time.  LLVM's context, the ORC LLJIT object
 * layer, the TargetMachine and the analysis managers are not thread-safe, and the
 * timing/digest/symbol maps below are plain containers: concurrent get() calls raced and
 * produced the t150a/b/c SIGSEGV (EVT::isExtendedVector with a null LLVMTy -> LLVM
 * unreachable/segfault, non-deterministic 2/3).  Every public Jit entry point therefore
 * takes the per-Jit mutex `mu`; the lock is never recursive (no Jit entry point calls
 * another public Jit entry point), and it is leaf-most in the lock order: it is taken
 * after the accelerator's per-vCPU engine lock and never wraps back to it (callbacks
 * into p2 look up the thread-local engine, and those touch only that vCPU's P2Engine).
 * A cache hit still goes through LLJIT::lookup / the digest + symbol maps, so it is
 * serialized as well; the critical section is a hash lookup + an ORC lookup, no compile. */
struct Jit::Impl {
    mutable std::mutex mu;
    struct EpochTracker {
        ResourceTrackerSP rt;
        uint64_t modules = 0;
    };
    std::unique_ptr<LLJIT> jit; /* Single object linker + symbol table + executable allocator */
#if defined(__unix__) || defined(__APPLE__)
    SlabJITLinkMemoryManager *slab_mm = nullptr; /* Non-owning observer into LLJIT's ObjectLinkingLayer */
#endif
    std::unique_ptr<TargetMachine> hot_tm;
    std::unique_ptr<TargetMachine> cold_tm;
    std::unique_ptr<SimpleCompiler> hot_compiler;
    std::unique_ptr<SimpleCompiler> cold_compiler;
    std::unique_ptr<LLVMContext> ctx;
    std::unordered_map<uint64_t, EpochTracker> epoch_trackers;
    std::unordered_map<std::string, uint64_t> loaded_syms;
    std::unordered_map<uint64_t, Sha256Digest> page_digests;
    std::shared_ptr<DiskCodeCache> disk_cache;
    uint64_t local_disk_hits = 0;
    uint64_t local_disk_writes = 0;
    void *const *ram_region_table = nullptr;
    size_t ram_region_count = 0;
    void *sym_ram = nullptr;
    void *sym_tlb_state = nullptr;
    void *sym_chain_state = nullptr;
    /* External symbol table for the mini JIT (name -> absolute address). */
    std::unordered_map<std::string, uint64_t> symbol_addrs;
    bool minijit_enabled = false;
    /* Lock-free: the dispatcher samples live_modules() every block while an async JIT
     * worker may hold mu for a full translate+codegen. */
    std::atomic<uint64_t> live_module_count{0};
    uint64_t reclaimed_module_count = 0;
    uint64_t reclaimed_epoch_count = 0;
    Timing timing;
};

Jit::Jit() : impl_(std::make_unique<Impl>()) {}

Jit::~Jit() = default;

bool Jit::init(std::string *error)
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    /* Called from every engine's init, and engines are created on their own vCPU threads
     * concurrently (AP and SEP come up in parallel), so a plain bool check raced and the
     * second thread called ParseCommandLineOptions again -- LLVM then aborts with
     * "Option 'h' registered more than once". std::call_once serialises it. */
    static std::once_flag targets_once;
    bool targets_initialized = false;
    std::call_once(targets_once, [&]() {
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
    });

    auto jtmb = JITTargetMachineBuilder::detectHost();
    if (!jtmb) {
        if (error)
            *error = "target machine: " + toString(jtmb.takeError());
        return false;
    }
    jtmb->setRelocationModel(Reloc::PIC_);
    jtmb->setCodeModel(CodeModel::Small);
    {
        /* Default stays Less (t47 measured None 4.5x faster in the QEMU accel binary, but in
         * this tree None is slower and fails the page-attribute regression, so it is opt-in
         * via XLT_CODEGEN_OPT=none until that is understood). */
        const char *cg = std::getenv("XLT_CODEGEN_OPT");
        CodeGenOptLevel level = std::getenv("XLT_OPT") != nullptr ? CodeGenOptLevel::Default
                                                                 : CodeGenOptLevel::Less;
        if (cg != nullptr && std::strcmp(cg, "none") == 0)
            level = CodeGenOptLevel::None;
        else if (cg != nullptr && std::strcmp(cg, "default") == 0)
            level = CodeGenOptLevel::Default;
        jtmb->setCodeGenOptLevel(level);
    }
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

#if defined(__unix__) || defined(__APPLE__)
    impl_->slab_mm = nullptr;
    SlabJITLinkMemoryManager *created_slab_mm = nullptr;
    const size_t host_page = []() -> size_t {
        long ps = ::sysconf(_SC_PAGESIZE);
        return ps > 0 ? static_cast<size_t>(ps) : 4096u;
    }();
    const bool use_slab =
        slab_allocator_enabled() && SlabJITLinkMemoryManager::rwx_mmap_supported(host_page);
    LLJITBuilder builder;
    builder.setJITTargetMachineBuilder(std::move(*jtmb));
    if (use_slab) {
        const size_t slab_bytes = slab_allocator_bytes(host_page);
        builder.setObjectLinkingLayerCreator(
            [&created_slab_mm, slab_bytes,
             host_page](ExecutionSession &ES, const Triple &) -> Expected<std::unique_ptr<ObjectLayer>> {
                auto mm = std::make_unique<SlabJITLinkMemoryManager>(slab_bytes, host_page);
                created_slab_mm = mm.get();
                return std::make_unique<ObjectLinkingLayer>(ES, std::move(mm));
            });
    }
    auto jit = builder.create();
#else
    auto jit = LLJITBuilder().setJITTargetMachineBuilder(std::move(*jtmb)).create();
#endif
    if (!jit) {
        if (error)
            *error = "LLJIT: " + toString(jit.takeError());
        return false;
    }
    impl_->jit = std::move(*jit);
#if defined(__unix__) || defined(__APPLE__)
    impl_->slab_mm = created_slab_mm;
#endif
    impl_->hot_tm = std::move(*hot_tm);
    impl_->cold_tm = std::move(*cold_tm);
    impl_->hot_compiler = std::make_unique<SimpleCompiler>(*impl_->hot_tm);
    impl_->cold_compiler = std::make_unique<SimpleCompiler>(*impl_->cold_tm);
    impl_->ctx = std::make_unique<LLVMContext>();
    impl_->epoch_trackers.clear();
    impl_->loaded_syms.clear();
    impl_->page_digests.clear();
    impl_->disk_cache.reset();
    impl_->local_disk_hits = 0;
    impl_->local_disk_writes = 0;
    if (code_cache_enabled_by_env()) {
        impl_->disk_cache = DiskCodeCache::shared_open();
    }
    impl_->sym_ram = nullptr;
    impl_->sym_tlb_state = nullptr;
    impl_->sym_chain_state = nullptr;
    impl_->live_module_count.store(0, std::memory_order_relaxed);
    impl_->symbol_addrs.clear();
    {
        const char *mj = std::getenv("XLT_MINIJIT");
        impl_->minijit_enabled = mj != nullptr && mj[0] != 0 && std::strcmp(mj, "0") != 0;
    }

    auto define_symbols = [&](LLJIT &target, std::string *err_out) -> bool {
        SymbolMap symbols;
        auto add_symbol = [&](const char *name, auto fn) {
            symbols[target.mangleAndIntern(name)] =
                ExecutorSymbolDef(ExecutorAddr::fromPtr(fn), JITSymbolFlags::Exported);
            impl_->symbol_addrs[name] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn));
        };
        /* Published lazily: the region table address is stable for the JIT's lifetime. */
        if (impl_->ram_region_table != nullptr) {
            symbols[target.mangleAndIntern("xlt_sym_ram_regions")] = ExecutorSymbolDef(
                ExecutorAddr::fromPtr(const_cast<void *const *>(impl_->ram_region_table)),
                JITSymbolFlags::Exported);
            impl_->symbol_addrs["xlt_sym_ram_regions"] =
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(impl_->ram_region_table));
        }
        add_symbol("xlt_bad_mem", &xlt_bad_mem);
        add_symbol("xlt_block_trace", &xlt_block_trace);
        add_symbol("xlt_last_pcs_record", &xlt_last_pcs_record);
        /* M1.27: XLT_CALL_TRACE — the bl/blr arm hook and the block-prologue return
         * check; without these the JIT cannot materialise a block that references them. */
        add_symbol("xlt_call_trace_arm", &xlt_call_trace_arm);
        add_symbol("xlt_call_trace_check", &xlt_call_trace_check);
        add_symbol("xlt_store_trace", &xlt_store_trace);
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
        add_symbol("xlt_sysreg_trapped", &xlt_sysreg_trapped);
        add_symbol("xlt_pstate_write", &xlt_pstate_write);
        add_symbol("xlt_sp_write", &xlt_sp_write);
        add_symbol("xlt_current_tlb_table", &xlt_current_tlb_table);
        add_symbol("xlt_fp_binary", &xlt_fp_binary);
        add_symbol("xlt_fp_unary", &xlt_fp_unary);
        add_symbol("xlt_vec_int_op", &xlt_vec_int_op);
        add_symbol("xlt_vec_fp_binop", &xlt_vec_fp_binop);
        add_symbol("xlt_fp_minmax", &xlt_fp_minmax);
        add_symbol("xlt_vec_fp_minmax", &xlt_vec_fp_minmax);
        add_symbol("xlt_vec_fp_mul", &xlt_vec_fp_mul);
        add_symbol("xlt_vec_fp_cmp", &xlt_vec_fp_cmp);
        add_symbol("xlt_vec_fp_pair", &xlt_vec_fp_pair);
        add_symbol("xlt_vec_fp_recip", &xlt_vec_fp_recip);
        add_symbol("xlt_vec_cnt", &xlt_vec_cnt);
        add_symbol("xlt_vec_rbit", &xlt_vec_rbit);
        add_symbol("xlt_vec_sq_unary", &xlt_vec_sq_unary);
        add_symbol("xlt_vec_abd", &xlt_vec_abd);
        add_symbol("xlt_vec_addp", &xlt_vec_addp);
        add_symbol("xlt_vec_addp_scalar", &xlt_vec_addp_scalar);
        add_symbol("xlt_vec_minmax", &xlt_vec_minmax);
        add_symbol("xlt_vec_minmaxp", &xlt_vec_minmaxp);
        add_symbol("xlt_vec_crypto", &xlt_vec_crypto);
        add_symbol("xlt_vec_crypto4", &xlt_vec_crypto4);
        add_symbol("xlt_crc32", &xlt_crc32);
        add_symbol("xlt_call_trace_check", &xlt_call_trace_check);
        add_symbol("xlt_call_trace_arm", &xlt_call_trace_arm);
        add_symbol("xlt_store_trace", &xlt_store_trace);
        add_symbol("xlt_vec_dup_elem", &xlt_vec_dup_elem);
        add_symbol("xlt_fp_round", &xlt_fp_round);
        add_symbol("xlt_fp_take_flags", &xlt_fp_take_flags);
        add_symbol("xlt_fpsr_or", &xlt::xlt_fpsr_or);
        add_symbol("xlt_fp_compare", &xlt_fp_compare);
        add_symbol("xlt_fp_from_int", &xlt_fp_from_int);
        add_symbol("xlt_fp_to_int", &xlt_fp_to_int);
        add_symbol("xlt_fp_from_fixed", &xlt_fp_from_fixed);
        add_symbol("xlt_fp_to_fixed", &xlt_fp_to_fixed);
        add_symbol("xlt_vec_fixed_conv", &xlt_vec_fixed_conv);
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
        add_symbol("xlt_fp_fma", &xlt_fp_fma);
        add_symbol("xlt_fp_to_int_rmode", &xlt_fp_to_int_rmode);
        add_symbol("xlt_fp_fjcvtzs", &xlt_fp_fjcvtzs);
        add_symbol("xlt_hvc", &xlt_hvc);
        add_symbol("xlt_lse_unsupported", &xlt_lse_unsupported);
        add_symbol("xlt_lse_align_fault", &xlt_lse_align_fault);
        add_symbol("xlt_mmu_slow_ld", &xlt_mmu_slow_ld);
        add_symbol("xlt_vecld_shadow_check", &xlt_vecld_shadow_check);
        add_symbol("xlt_lse_atomic_rmw", &xlt_lse_atomic_rmw);
        add_symbol("xlt_lse_atomic_cas", &xlt_lse_atomic_cas);
        add_symbol("xlt_lse_atomic_casp", &xlt_lse_atomic_casp);
        add_symbol("xlt_mmu_slow_st", &xlt_mmu_slow_st);
        add_symbol("xlt_record_sync_fault", &xlt_record_sync_fault);
        add_symbol("xlt_record_align_fault", &xlt_record_align_fault);
        add_symbol("xlt_request_p2_step", &xlt_request_p2_step);
        add_symbol("xlt_tlbi", &xlt_tlbi);
        add_symbol("xlt_tlbi_op", &xlt_tlbi_op);
        add_symbol("xlt_ic_invalidate", &xlt_ic_invalidate);
        add_symbol("xlt_pacga", &xlt_pacga);
        add_symbol("xlt_ic_ivau", &xlt_ic_ivau);
        add_symbol("xlt_mmu_excl_reserve", &xlt_mmu_excl_reserve);
        add_symbol("xlt_mmu_excl_reserve_val", &xlt_mmu_excl_reserve_val);
        add_symbol("xlt_mmu_excl_claim", &xlt_mmu_excl_claim);
        add_symbol("xlt_mmu_excl_claim_pair", &xlt_mmu_excl_claim_pair);
        add_symbol("xlt_mmu_ldxp", &xlt_mmu_ldxp);
        add_symbol("xlt_mmu_stxr", &xlt_mmu_stxr);
        add_symbol("xlt_mmu_stxp", &xlt_mmu_stxp);
        add_symbol("xlt_excl_reserve", &xlt_excl_reserve);
        add_symbol("xlt_excl_claim", &xlt_excl_claim);
        add_symbol("xlt_excl_claim_pair", &xlt_excl_claim_pair);
        add_symbol("xlt_excl_invalidate", &xlt_excl_invalidate);
        add_symbol("xlt_excl_clrex", &xlt_excl_clrex);
        symbols[target.mangleAndIntern("xlt_excl_active")] =
            ExecutorSymbolDef(ExecutorAddr::fromPtr(&xlt_excl_active), JITSymbolFlags::Exported);
        symbols[target.mangleAndIntern("xlt_excl_line_mask")] =
            ExecutorSymbolDef(ExecutorAddr::fromPtr(&xlt_excl_line_mask), JITSymbolFlags::Exported);
        impl_->symbol_addrs["xlt_excl_active"] =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&xlt_excl_active));
        impl_->symbol_addrs["xlt_excl_line_mask"] =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&xlt_excl_line_mask));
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

void Jit::set_ram_region_table(void *const *table, size_t count)
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->ram_region_table = table;
    impl_->ram_region_count = count;
}

BlockFn Jit::get(uint64_t pc, uint8_t *ram, uint64_t ram_base, uint64_t ram_size,
                 uint64_t *instruction_count, std::string *error,
                 const TranslateOptions &opts_in, int ram_region_index)
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    TranslateOptions t_opts = opts_in;
    if (ram_region_index >= 0) {
        t_opts.ram_region_index = ram_region_index;
        t_opts.ram_region_base = ram_base;
    }
    const TranslateOptions &opts = t_opts;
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
    /* Region-table blocks bake their host pointer as an immediate (M1.4a), so they must not
     * bind xlt_sym_ram: the symbol can only ever name one buffer per JIT. */
    if ((ram_region_index < 0 && !define_rt_sym("xlt_sym_ram", ram, impl_->sym_ram)) ||
        !define_rt_sym("xlt_sym_tlb_state", opts.tlb_state, impl_->sym_tlb_state) ||
        !define_rt_sym("xlt_sym_chain_state", opts.chain_state, impl_->sym_chain_state)) {
        return nullptr;
    }

    uint64_t t0 = nowNs();

    const char *opt_env = std::getenv("XLT_OPT");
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
        /* A page of another RAM region (M1.4a): hash its host bytes. */
        {
            const uint8_t *region_bytes = nullptr;
            if (p2_ram_window(pg, 4096u, &region_bytes)) {
                *out = sha256_bytes(region_bytes, 4096u);
                impl_->page_digests.emplace(pg, *out);
                return true;
            }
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
        /* M1.22b: mix in the dispatcher's code-page fingerprint.  page_digests caches one
         * SHA-256 per 4 KiB page, so without this a page rewritten mid-run (self-modifying
         * iBoot/iLLB code) would still key the disk cache with the *old* digest and could
         * load the stale object back. */
        h.update_u64(opts.code_fp);
        h.update_u8(tier);
        const uint32_t cfg = (opts.jit_mmu ? 1u : 0u) | (mmu_on ? 2u : 0u) | (soft_tlb ? 4u : 0u) |
                             (opts.tlb_hits_ptr != nullptr ? 8u : 0u) |
                             (opts.chain_state != nullptr ? 16u : 0u) |
                             (opts.tlb_state != nullptr ? 32u : 0u) |
                             (std::getenv("XLT_BLOCK_TRACE") != nullptr ? 64u : 0u) |
                             (static_cast<uint32_t>(opts.mmu_mode) << 8);
        h.update_u32(cfg);
        if (!mmu_on) {
            h.update_u64(ram_base);
            h.update_u64(ram_size);
        }
        /* Blocks compiled with a baked host RAM pointer (multi-region hosts) hold an
         * absolute address in the object file; the pointer changes between runs, so it
         * must be part of the key or a warm cache would execute stale pointers. */
        if (opts.ram_region_index >= 0) {
            h.update_u64(opts.ram_region_base);
            h.update_u32(static_cast<uint32_t>(opts.ram_region_index));
        }
        if (opts.ram_host_const != nullptr)
            h.update_u64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(opts.ram_host_const)));
        h.update(page_digest.bytes.data(), 32);
        return h.finish();
    };

    auto load_object = [&](std::unique_ptr<MemoryBuffer> obj_buf,
                           const std::string &sym_name) -> BlockFn {
        if (impl_->loaded_syms.count(sym_name) != 0) {
            auto sym = impl_->jit->lookup(sym_name);
            if (sym)
                return sym->toPtr<BlockFn>();
            consumeError(sym.takeError());
        }
        if (opts.jit_mmu) {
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
            impl_->live_module_count.fetch_add(1, std::memory_order_relaxed);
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

    static const bool env_dump_ir = std::getenv("XLT_DUMP_IR") != nullptr;
    static const bool env_verify_ir = std::getenv("XLT_VERIFY_IR") != nullptr;
    static const bool env_call_trace = std::getenv("XLT_CALL_TRACE") != nullptr;
    static const bool env_store_trace = std::getenv("XLT_STORE_TRACE") != nullptr;
    const bool cache_active =
        impl_->disk_cache != nullptr && impl_->disk_cache->is_open() &&
        !env_dump_ir && !env_verify_ir &&
        opts.stop_split_pc == ~static_cast<uint64_t>(0) &&
        opts.regs_split_lo == ~static_cast<uint64_t>(0) &&
        opts.regs_split_hi == ~static_cast<uint64_t>(0) &&
        opts.dump_split_pc == ~static_cast<uint64_t>(0) &&
        !env_call_trace && !env_store_trace;
    Sha256Digest page_digest{};
    Sha256Digest req_key{};
    bool can_cache = false;
    /* Blocks with a baked host RAM pointer are not cacheable across processes: the object
     * holds an absolute address that goes stale when the host re-maps its RAM (ASLR), and
     * a warm hit would execute stale pointers.  (Remove the baking and this restriction
     * can go away; see the multi-region note in translate_region.) */
    /* A region split at a debug PC (XLT_STOP_PC / XLT_WATCH_PC) disables the disk cache above:
     * cached objects were built without that split, so the PC would stay inside a block and
     * the stop/watch hook would never fire. */
    auto disk_lookup = [&]() -> BlockFn {
        if (!(cache_active && hash_guest_page(code_page, &page_digest)))
            return nullptr;
        can_cache = true;
        req_key = make_cache_key(page_digest, req_tier);

        /* On cold miss, prefer an already-cached Hot (tier 2) object from a prior run so
         * repeated boots run hot loops at full speed immediately with zero promotions. */
        DiskCacheLookupResult hit_res{};
        Sha256Digest hit_key{};
        bool disk_hit = false;
        if (req_tier == 0 && opt_env == nullptr) {
            Sha256Digest hot_key = make_cache_key(page_digest, 2u);
            if (impl_->disk_cache->lookup(hot_key, &hit_res)) {
                hit_key = hot_key;
                disk_hit = true;
            }
        }
        if (!disk_hit && impl_->disk_cache->lookup(req_key, &hit_res)) {
            hit_key = req_key;
            disk_hit = true;
        }
        if (disk_hit)
            impl_->local_disk_hits++;
        if (disk_hit && hit_res.extra_page_count > 0) {
            Sha256Digest cur_extra{};
            if (!hash_extra_pages(hit_res.extra_pages, hit_res.extra_page_count, &cur_extra) ||
                cur_extra != hit_res.extra_digest) {
                disk_hit = false;
            }
        }
        const std::string sym_name = "xlt_b_" + hit_key.hex(12);
        if (disk_hit) {
            /* A cache file from an older build (or a partially written record) must never be
             * executed: parse the object and fall back to a fresh compile when it is not a
             * valid relocatable image. */
            if (hit_res.obj_size < 4) {
                disk_hit = false;
            } else {
                /* ELF magic: never execute a cached record that is not an object file. */
                const uint8_t *p = hit_res.obj_data;
                if (!(p[0] == 0x7f && p[1] == 'E' && p[2] == 'L' && p[3] == 'F'))
                    disk_hit = false;
            }
        }
        if (disk_hit) {
            auto buf = MemoryBuffer::getMemBufferCopy(
                StringRef(reinterpret_cast<const char *>(hit_res.obj_data), hit_res.obj_size),
                sym_name);
            BlockFn fn = load_object(std::move(buf), sym_name);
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
                if (opts.out_extra_page_count != nullptr) {
                    const uint8_t n = hit_res.extra_page_count <= 4u ? hit_res.extra_page_count : 0xffu;
                    *opts.out_extra_page_count = n;
                    if (opts.out_extra_pages != nullptr && n <= 4u) {
                        for (uint8_t i = 0; i < n; i++)
                            opts.out_extra_pages[i] = hit_res.extra_pages[i];
                    }
                }
                uint64_t t2 = nowNs();
                impl_->timing.translate_ns = 0;
                impl_->timing.pass_ns = 0;
                impl_->timing.codegen_ns = 0;
                impl_->timing.codegen_obj_ns = 0;
                impl_->timing.load_ns = 0;
                impl_->timing.diskput_ns = 0;
                impl_->timing.opt_jit_ns = t2 - t0;
                return fn;
            }
        }
        return nullptr;
    };

    TranslateOptions local_opts = opts;
    uint64_t region_splits = 0;
    std::vector<uint64_t> extra_pages;
    if (!impl_->minijit_enabled) {
        if (BlockFn hit = disk_lookup())
            return hit;
        if (can_cache) {
            local_opts.sym_name = "xlt_b_" + req_key.hex(12);
            local_opts.page_splits = &region_splits;
        }
        if (!mmu_on && (can_cache || opts.out_extra_page_count != nullptr))
            local_opts.touched_pages = &extra_pages;
    } else {
        /* The mini backend compiles straight from the lifted module, so page hashing,
         * version-tag preads and disk-cache lookups are deferred until a block actually
         * falls back to LLVM. */
        if (cache_active)
            local_opts.page_splits = &region_splits;
        if (!mmu_on && (cache_active || opts.out_extra_page_count != nullptr))
            local_opts.touched_pages = &extra_pages;
    }

    /* Wave3: direct AArch64 -> x86-64 Tier-1 emitter (opt-in while being validated). */
    bool direct_fail_vecld = false;
    {
        const char *direct_env = std::getenv("XLT_DIRECT_JIT");
        const bool direct_off = direct_env != nullptr && std::atoi(direct_env) == 0;
        const bool direct_enabled =
            !direct_off && (direct_env != nullptr || impl_->minijit_enabled);
        const bool direct_mode = (mmu_on && soft_tlb && opts.tlb_state != nullptr && opts.tlb_table != nullptr) ||
                                 (!mmu_on && ram != nullptr && ram_region_index < 0);
        const bool debug_split = opts.stop_split_pc != ~0ULL || opts.dump_split_pc != ~0ULL ||
                                 opts.regs_split_lo != ~0ULL || opts.regs_split_hi != ~0ULL;
        if (std::getenv("XLT_HWMMU_DEBUG") != nullptr && opts.mmu_on) {
            static int dbg_direct_n = 0;
            if (dbg_direct_n++ < 50)
                std::fprintf(stderr,
                             "[dbg-direct] pc=%016llx en=%d off=%d mmu=%d stlb=%d tls=%p tlt=%p mode=%d split=%d hw_mmu=%d hwvm=%p\n",
                             (unsigned long long)pc, (int)direct_enabled, (int)direct_off,
                             (int)opts.mmu_on, (int)opts.soft_tlb, (void *)opts.tlb_state,
                             (void *)opts.tlb_table, (int)opts.mmu_mode, (int)debug_split,
                             (int)opts.hw_mmu, (void *)opts.hwmmu_vm);
        }
        static const bool trace_env = std::getenv("XLT_BLOCK_TRACE") != nullptr ||
                                      std::getenv("XLT_CALL_TRACE") != nullptr ||
                                      std::getenv("XLT_STORE_TRACE") != nullptr ||
                                      std::getenv("XLT_LAST_PCS") != nullptr;
        static const bool direct_log = std::getenv("XLT_DIRECT_JIT_LOG") != nullptr;
        static const bool direct_pic_en = []() -> bool {
            const char *v = std::getenv("XLT_DIRECT_PIC");
            return !(v != nullptr && v[0] != '\0' && std::strcmp(v, "0") == 0);
        }();
        if (direct_enabled && !(opts.opt_tier == 2u && opts.out_tier == nullptr) && direct_mode &&
            !debug_split && !trace_env) {
            const bool use_pic = direct_pic_en && mmu_on && soft_tlb;
            DirectJitParams dp;
            dp.entry_pc = pc;
            dp.ram = ram;
            dp.ram_base = ram_base;
            dp.ram_size = ram_size;
            dp.mmu_on = mmu_on;
            dp.soft_tlb = soft_tlb;
            dp.pic_mode = use_pic;
            dp.has_chain = opts.chain_state != nullptr;
            dp.pa_page = opts.pa_page;
            dp.mmu_mode = opts.mmu_mode;
            dp.tlb_state = use_pic ? nullptr : opts.tlb_state;
            dp.tlb_table = use_pic ? nullptr : opts.tlb_table;
            dp.chain_state = use_pic ? nullptr : opts.chain_state;
            dp.ram_host_const = opts.ram_host_const;
            dp.ram_region_index = ram_region_index;
            dp.ram_region_base = opts.ram_region_base;
            dp.resolve_symbol = [&](const char *nm, uint64_t *out) -> bool {
                if (std::strcmp(nm, "xlt_sym_ram_regions") == 0) {
                    if (impl_->ram_region_table == nullptr) return false;
                    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(impl_->ram_region_table));
                    return true;
                }
                if (std::strcmp(nm, "xlt_sym_ram") == 0) {
                    if (ram == nullptr) return false;
                    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
                        impl_->sym_ram != nullptr ? impl_->sym_ram : ram));
                    return true;
                }
                if (std::strcmp(nm, "xlt_sym_tlb_state") == 0) {
                    if (opts.tlb_state == nullptr) return false;
                    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(opts.tlb_state));
                    return true;
                }
                if (std::strcmp(nm, "xlt_sym_chain_state") == 0) {
                    if (opts.chain_state == nullptr) return false;
                    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(opts.chain_state));
                    return true;
                }
                auto it = impl_->symbol_addrs.find(nm);
                if (it == impl_->symbol_addrs.end()) return false;
                *out = it->second;
                return true;
            };
            DirectJitResult dres;
            std::string derr;
            if (opts.hw_mmu && opts.hwmmu_vm != nullptr && mmu_on) {
                DirectJitParams hdp = dp;
                hdp.hw_mmu = true;
                hdp.hwmmu_vm = static_cast<hwmmu::KvmVm *>(opts.hwmmu_vm);
                DirectJitResult hdres;
                std::string hderr;
                if (direct_jit_compile(hdp, &hdres, &hderr) && hdres.is_hw_mmu &&
                    hdres.hwmmu_fast_kvm_va != 0 && hdres.fast_code != nullptr) {
                    const uint64_t t_d = nowNs();
                    const uint64_t total = t_d - t0;
                    impl_->timing.translate_ns = 0;
                    impl_->timing.pass_ns = 0;
                    impl_->timing.codegen_ns = total;
                    impl_->timing.codegen_obj_ns = total;
                    impl_->timing.load_ns = 0;
                    impl_->timing.diskput_ns = 0;
                    impl_->timing.opt_jit_ns = total;
                    if (opts.out_tier != nullptr) *opts.out_tier = req_tier;
                    if (opts.out_backend != nullptr) *opts.out_backend = 5u; /* HWMMU Ring-3 */
                    if (opts.out_fast_code != nullptr)
                        *opts.out_fast_code =
                            reinterpret_cast<void *>(static_cast<uintptr_t>(hdres.hwmmu_fast_kvm_va));
                    if (opts.out_pic_code != nullptr)
                        *opts.out_pic_code =
                            reinterpret_cast<void *>(static_cast<uintptr_t>(hdres.hwmmu_fast_kvm_va));
                    if (opts.out_hwmmu_fast_kvm_va != nullptr)
                        *opts.out_hwmmu_fast_kvm_va = hdres.hwmmu_fast_kvm_va;
                    if (opts.out_extra_page_count != nullptr) *opts.out_extra_page_count = 0;
                    if (instruction_count != nullptr) *instruction_count = hdres.instruction_count;
                    if (can_cache && opts.page_splits != nullptr)
                        *opts.page_splits += hdres.page_splits;
                    p2_register_compiled_page(pc & ~0xfffULL, opts.pa_page & ~0xfffULL);
                    return reinterpret_cast<BlockFn>(hdres.fast_code);
                } else {
                    if (std::getenv("XLT_HWMMU_DEBUG") != nullptr) {
                        static int rej_n = 0;
                        if (rej_n++ < 4)
                            std::fprintf(stderr, "[hwmmu-rej] pc=%016llx mode=%u err=%s\n",
                                         (unsigned long long)pc, (unsigned)opts.mmu_mode, hderr.c_str());
                    }
                    {
                        std::lock_guard<std::mutex> lk(g_hwmmu_rej_by_pc_mu);
                        g_hwmmu_rej_by_pc[pc] = std::to_string(opts.mmu_mode) + ":" + hderr;
                    }
                    static const bool hw_dbg = []() -> bool {
                        const char *v = std::getenv("XLT_HWMMU_STATS");
                        return v != nullptr && v[0] != '\0' && v[0] != '0';
                    }();
                    if (hw_dbg) {
                        static std::atomic<uint64_t> rej_cnt{0};
                        const uint64_t n = rej_cnt.fetch_add(1, std::memory_order_relaxed);
                        if (n < 60u) {
                            std::fprintf(stderr, "[hwmmu-rej #%llu] pc=0x%llx err=%s\n",
                                         (unsigned long long)n, (unsigned long long)pc,
                                         hderr.c_str());
                        }
                        static std::mutex rej_mu;
                        static std::map<std::string, uint64_t> rej_hist;
                        {
                            std::lock_guard<std::mutex> lk(rej_mu);
                            rej_hist[std::to_string(opts.mmu_mode) + ":" + hderr]++;
                        }
                        if (n == 59u || n == 199u || n == 2000u || n == 20000u) {
                            std::lock_guard<std::mutex> lk(rej_mu);
                            std::vector<std::pair<uint64_t, std::string>> v;
                            for (const auto &kv : rej_hist) v.emplace_back(kv.second, kv.first);
                            std::sort(v.begin(), v.end(),
                                      [](const auto &a, const auto &b) { return a.first > b.first; });
                            std::fprintf(stderr, "=== hwmmu-rej hist at %llu (unique=%zu) ===\n",
                                         (unsigned long long)n, rej_hist.size());
                            for (size_t i = 0; i < v.size() && i < 40u; ++i)
                                std::fprintf(stderr, "  %7llu  %s\n",
                                             (unsigned long long)v[i].first,
                                             v[i].second.c_str());
                        }
                    }
                }
            }
            if (direct_jit_compile(dp, &dres, &derr) && dres.code != nullptr) {
                const uint64_t t_d = nowNs();
                const uint64_t total = t_d - t0;
                impl_->timing.translate_ns = 0;
                impl_->timing.pass_ns = 0;
                impl_->timing.codegen_ns = total;
                impl_->timing.codegen_obj_ns = total;
                impl_->timing.load_ns = 0;
                impl_->timing.diskput_ns = 0;
                impl_->timing.opt_jit_ns = total;
                if (opts.out_tier != nullptr) *opts.out_tier = req_tier;
                if (opts.out_backend != nullptr) *opts.out_backend = 0u;
                if (opts.out_fast_code != nullptr) *opts.out_fast_code = dres.fast_code;
                if (opts.out_pic_code != nullptr) *opts.out_pic_code = dres.pic_code;
                if (opts.out_extra_page_count != nullptr) *opts.out_extra_page_count = 0;
                if (instruction_count != nullptr) *instruction_count = dres.instruction_count;
                if (can_cache && opts.page_splits != nullptr) *opts.page_splits += dres.page_splits;
                p2_register_compiled_page(pc & ~0xfffULL,
                                          mmu_on ? (opts.pa_page & ~0xfffULL) : (pc & ~0xfffULL));
                jmap_record_direct(pc, dres.pic_code != nullptr ? dres.pic_code : dres.code, dres.size);
                if (direct_log)
                    std::fprintf(stderr, "xlt: direct_jit ok pc=%llx size=%zu insns=%llu\n",
                                 (unsigned long long)pc, dres.size,
                                 (unsigned long long)dres.instruction_count);
                return reinterpret_cast<BlockFn>(dres.code);
            }
            direct_fail_vecld = dres.fail_vecld;
            if (direct_log)
                std::fprintf(stderr, "xlt: direct_jit fallback pc=%llx err=%s\n",
                             (unsigned long long)pc, derr.c_str());
        }
    }

    auto module = translate_region(*impl_->ctx, pc, ram, ram_base, ram_size, instruction_count,
                                   error, local_opts);
    if (opts.out_fast_code != nullptr) *opts.out_fast_code = nullptr;
    if (opts.out_pic_code != nullptr) *opts.out_pic_code = nullptr;
    uint64_t t1 = nowNs();
    if (!module)
        return nullptr;
    if (can_cache && opts.page_splits != nullptr)
        *opts.page_splits += region_splits;

    TargetMachine &tm = use_cold ? *impl_->cold_tm : *impl_->hot_tm;
    SimpleCompiler &compiler = use_cold ? *impl_->cold_compiler : *impl_->hot_compiler;
    module->setDataLayout(tm.createDataLayout());
    module->setTargetTriple(tm.getTargetTriple().str());

    if (impl_->minijit_enabled && !(opts.opt_tier == 2u && opts.out_tier == nullptr)) {
        /* Initial compiles go through mini; hot-tier promotions are left to the LLVM hot
         * pipeline (optimized code is worth its compile cost for blocks run thousands of times). */
        Function *entry = nullptr;
        bool multi = false;
        for (Function &f : *module) {
            if (f.isDeclaration()) continue;
            if (entry != nullptr) { multi = true; break; }
            entry = &f;
        }
        if (entry != nullptr && !multi) {
            void *mcode = nullptr;
            size_t mcode_size = 0;
            std::string merr;
            const char *mreason = nullptr;
            auto resolve = [&](const std::string &nm, uint64_t *out) -> bool {
                if (nm == "xlt_sym_ram_regions") {
                    if (impl_->ram_region_table == nullptr) return false;
                    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(impl_->ram_region_table));
                    return true;
                }
                if (nm == "xlt_sym_ram") {
                    if (ram == nullptr) return false;
                    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
                        impl_->sym_ram != nullptr ? impl_->sym_ram : ram));
                    return true;
                }
                if (nm == "xlt_sym_tlb_state") {
                    if (opts.tlb_state == nullptr) return false;
                    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(opts.tlb_state));
                    return true;
                }
                if (nm == "xlt_sym_chain_state") {
                    if (opts.chain_state == nullptr) return false;
                    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(opts.chain_state));
                    return true;
                }
                auto it = impl_->symbol_addrs.find(nm);
                if (it == impl_->symbol_addrs.end()) return false;
                *out = it->second;
                return true;
            };
            if (mini_compile(*module, entry, resolve, &mcode, &merr, &mreason, &mcode_size)) {
                jmap_record(pc, mcode, mcode_size, direct_fail_vecld ? 2u : 0u);
                if (opts.out_backend != nullptr)
                    *opts.out_backend = direct_fail_vecld ? 1u : 3u;
                if (std::getenv("XLT_MINIJIT_LOG") != nullptr)
                    std::fprintf(stderr, "xlt: minijit ok pc=%llx fn=%s\n",
                                 (unsigned long long)pc, entry->getName().str().c_str());
                const uint64_t t_m = nowNs();
                impl_->timing.translate_ns = t1 - t0;
                impl_->timing.pass_ns = 0;
                impl_->timing.codegen_ns = t_m - t1;
                impl_->timing.codegen_obj_ns = t_m - t1;
                impl_->timing.load_ns = 0;
                impl_->timing.diskput_ns = 0;
                impl_->timing.opt_jit_ns = impl_->timing.pass_ns + impl_->timing.codegen_ns;
                if (opts.out_tier != nullptr)
                    *opts.out_tier = req_tier;
                if (opts.out_extra_page_count != nullptr) {
                    if (extra_pages.size() <= 4u) {
                        *opts.out_extra_page_count = static_cast<uint8_t>(extra_pages.size());
                        if (opts.out_extra_pages != nullptr) {
                            for (size_t i = 0; i < extra_pages.size(); i++)
                                opts.out_extra_pages[i] = extra_pages[i];
                        }
                    } else {
                        *opts.out_extra_page_count = 0xffu;
                    }
                }
                return reinterpret_cast<BlockFn>(mcode);
            }
            if (std::getenv("XLT_MINIJIT_LOG") != nullptr)
                std::fprintf(stderr, "xlt: minijit fallback pc=%llx fn=%s reason=%s err=%s\n",
                             (unsigned long long)pc, entry->getName().str().c_str(),
                             mreason != nullptr ? mreason : "?",
                             merr.c_str());
        }
    }

    if (impl_->minijit_enabled) {
        /* Mini-JIT failed for this block: use the normal disk-cache/LLVM path. */
        if (BlockFn hit = disk_lookup()) {
            if (opts.out_backend != nullptr)
                *opts.out_backend = direct_fail_vecld ? 2u : 4u;
            return hit;
        }
        if (can_cache) {
            const std::string cname = "xlt_b_" + req_key.hex(12);
            local_opts.sym_name = cname;
            for (Function &f : *module) {
                if (!f.isDeclaration()) {
                    f.setName(cname);
                    break;
                }
            }
        }
    }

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
    } else if (opt_env == nullptr && opts.jit_mmu) {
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
        } else {
            ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(OptimizationLevel::O2);
            mpm.run(*module, mam);
        }
    }

    const uint64_t t_pass = nowNs();
    impl_->timing.pass_ns = t_pass - t1;
    /* M1.32bs: with XLT_CRASH_DIAG on, keep this thread's block IR so a host SIGSEGV inside
     * LLVM codegen (SimpleCompiler below) reports the IR that was being compiled. */
    if (crash_diag_enabled()) {
        std::string ir;
        raw_string_ostream os(ir);
        module->print(os, nullptr);
        crash_diag_set_current_ir(pc, ir.c_str(), static_cast<unsigned>(ir.size()));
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

    const uint64_t t_obj0 = nowNs();
    auto obj = compiler(*module);
    const uint64_t t_obj1 = nowNs();
    impl_->timing.codegen_obj_ns = t_obj1 - t_obj0;
    if (!obj) {
        if (error)
            *error = "compile " + name + ": " + toString(obj.takeError());
        return nullptr;
    }

    if (can_cache && extra_pages.size() <= 4u) {
        Sha256Digest extra_digest{};
        if (hash_extra_pages(extra_pages.data(), extra_pages.size(), &extra_digest)) {
            const uint64_t icount = instruction_count != nullptr ? *instruction_count : 0ULL;
            impl_->disk_cache->put(
                req_key, icount, static_cast<uint32_t>(region_splits), req_tier, extra_pages,
                extra_digest, reinterpret_cast<const uint8_t *>((*obj)->getBufferStart()),
                (*obj)->getBufferSize());
            impl_->local_disk_writes++;
        }
    }

    const uint64_t t_put0 = nowNs();
    const uint64_t t_put1 = t_put0; /* disk put happens above; kept for symmetry */
    (void)t_put1;
    const uint64_t t_load0 = nowNs();
    BlockFn fn = load_object(std::move(*obj), name);
    impl_->timing.load_ns = nowNs() - t_load0;
    impl_->timing.diskput_ns = t_put0 - t_obj1;
    if (fn == nullptr)
        return nullptr;
    if (opts.out_tier != nullptr)
        *opts.out_tier = req_tier;
    if (opts.out_backend != nullptr)
        *opts.out_backend = direct_fail_vecld ? 2u : 4u;
    if (opts.out_extra_page_count != nullptr) {
        if (extra_pages.size() <= 4u) {
            *opts.out_extra_page_count = static_cast<uint8_t>(extra_pages.size());
            if (opts.out_extra_pages != nullptr) {
                for (size_t i = 0; i < extra_pages.size(); i++)
                    opts.out_extra_pages[i] = extra_pages[i];
            }
        } else {
            *opts.out_extra_page_count = 0xffu;
        }
    }

    uint64_t t2 = nowNs();
    impl_->timing.translate_ns = t1 - t0;
    impl_->timing.codegen_ns = t2 - t_pass;
    impl_->timing.opt_jit_ns = impl_->timing.pass_ns + impl_->timing.codegen_ns;
    return fn;
}

uint64_t Jit::reclaim_before(uint64_t min_live_epoch)
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    uint64_t freed = 0;
    for (auto it = impl_->epoch_trackers.begin(); it != impl_->epoch_trackers.end();) {
        if (it->first < min_live_epoch) {
            if (it->second.rt) {
                if (auto err = it->second.rt->remove()) {
                    consumeError(std::move(err));
                }
            }
            freed += it->second.modules;
            impl_->live_module_count.fetch_sub(it->second.modules, std::memory_order_relaxed);
            impl_->reclaimed_module_count += it->second.modules;
            impl_->reclaimed_epoch_count++;
            it = impl_->epoch_trackers.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = impl_->loaded_syms.begin(); it != impl_->loaded_syms.end();) {
        if (it->second < min_live_epoch)
            it = impl_->loaded_syms.erase(it);
        else
            ++it;
    }
    return freed;
}

void Jit::invalidate_page_digests()
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->page_digests.clear();
}

void Jit::flush_disk_cache()
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->disk_cache != nullptr)
        impl_->disk_cache->flush();
}

uint64_t Jit::disk_cache_hits() const
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->local_disk_hits;
}

uint64_t Jit::disk_cache_writes() const
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->local_disk_writes;
}

uint64_t Jit::live_modules() const
{
    return impl_->live_module_count.load(std::memory_order_relaxed);
}

uint64_t Jit::reclaimed_modules() const
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->reclaimed_module_count;
}

uint64_t Jit::reclaimed_epochs() const
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->reclaimed_epoch_count;
}

uint64_t Jit::slab_count() const
{
    std::lock_guard<std::mutex> lk(impl_->mu);
#if defined(__unix__) || defined(__APPLE__)
    return impl_->slab_mm != nullptr ? impl_->slab_mm->active_slabs() : 0;
#else
    return 0;
#endif
}

uint64_t Jit::slab_bytes() const
{
    std::lock_guard<std::mutex> lk(impl_->mu);
#if defined(__unix__) || defined(__APPLE__)
    return impl_->slab_mm != nullptr ? impl_->slab_mm->active_bytes() : 0;
#else
    return 0;
#endif
}

Jit::Timing Jit::timing() const
{
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->timing;
}

bool hwmmu_reject_reason_for_pc(uint64_t pc, std::string *out)
{
    std::lock_guard<std::mutex> lk(g_hwmmu_rej_by_pc_mu);
    auto it = g_hwmmu_rej_by_pc.find(pc);
    if (it == g_hwmmu_rej_by_pc.end())
        return false;
    if (out != nullptr) *out = it->second;
    return true;
}

} // namespace xlt
