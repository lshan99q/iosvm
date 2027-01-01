// SPDX-License-Identifier: MIT
#pragma once

#include "flat_map.h"
#include "lift.h"

#include <cstdint>
#include <mutex>
#include <shared_mutex>

namespace xlt
{

/* B2: process-wide 64-shard shared code pool for position-independent direct_jit blocks.
 *
 * Every vCPU shares the exact same immortal x86-64 machine code emitted by direct_jit
 * (allocated from g_direct_arena, never freed), cutting 8x AP code duplication (~6.8 GiB
 * anonymous RWX) down to ~1x and slashing L3/iTLB thrashing and redundant compilation.
 *
 * Key completeness: direct_jit_compile() in MMU-on PIC mode depends ONLY on:
 *   (va, pa, full 4 KiB guest code page content hash, mmu_mode, has_chain)
 * plus process-global env knobs.  Because pa_page_hash covers the entire 4 KiB guest page,
 * any self-modifying code change (even beyond the first 128B) yields a distinct key and
 * can never reuse stale machine code across vCPUs or IC IALLU epochs.
 */
struct SharedDirectKey {
    uint64_t va = 0;
    uint64_t pa = 0;
    uint64_t code_fp = 0;
    uint64_t page_hash = 0;
    uint8_t mmu_mode = 0;
    uint8_t flags = 0; /* bit 0 = has_chain */

    bool operator==(const SharedDirectKey &o) const noexcept
    {
        return va == o.va && pa == o.pa && code_fp == o.code_fp && page_hash == o.page_hash &&
               mmu_mode == o.mmu_mode && flags == o.flags;
    }
};

struct SharedDirectKeyHash {
    size_t operator()(const SharedDirectKey &k) const noexcept
    {
        uint64_t h = k.va ^ (k.pa * 0x9e3779b97f4a7c15ULL);
        h ^= (k.code_fp * 0x94d049bb133111ebULL) ^ (k.page_hash * 0xbf58476d1ce4e5b9ULL) ^
             (static_cast<uint64_t>(k.mmu_mode) << 56) ^
             (static_cast<uint64_t>(k.flags) << 48);
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27;
        return static_cast<size_t>(h);
    }
};

struct SharedDirectEntry {
    BlockFn fn = nullptr;
    void *pic_fn = nullptr;
    void *fast_fn = nullptr;
    uint64_t hwmmu_fast_kvm_va = 0;
    uint64_t insns = 0;
    uint64_t page_splits = 0;
};

class SharedDirectCodeCache
{
  public:
    static constexpr size_t kShards = 64;

    static SharedDirectCodeCache &global()
    {
        /* Immortal singleton: executable slabs live for process lifetime, so no teardown race. */
        static auto *instance = new SharedDirectCodeCache();
        return *instance;
    }

    bool lookup(const SharedDirectKey &key, SharedDirectEntry *out) const
    {
        const Shard &sh = shards_[shard_index(key)];
        std::shared_lock<std::shared_mutex> lk(sh.mu);
        const SharedDirectEntry *v = sh.map.find_ptr(key);
        if (v == nullptr)
            return false;
        if (out != nullptr)
            *out = *v;
        return true;
    }

    /* Inserts `val` if absent; if another vCPU raced and inserted first, returns the existing
     * winner so all vCPUs converge onto the exact same physical code lines in L3. */
    SharedDirectEntry insert_or_get(const SharedDirectKey &key, const SharedDirectEntry &val,
                                    bool *inserted = nullptr)
    {
        Shard &sh = shards_[shard_index(key)];
        std::unique_lock<std::shared_mutex> lk(sh.mu);
        auto res = sh.map.emplace(key, val);
        if (inserted != nullptr)
            *inserted = res.second;
        return res.first->second;
    }

    size_t size() const
    {
        size_t total = 0;
        for (size_t i = 0; i < kShards; ++i) {
            std::shared_lock<std::shared_mutex> lk(shards_[i].mu);
            total += shards_[i].map.size();
        }
        return total;
    }

    void clear()
    {
        for (size_t i = 0; i < kShards; ++i) {
            std::unique_lock<std::shared_mutex> lk(shards_[i].mu);
            shards_[i].map.clear();
        }
    }

  private:
    struct alignas(64) Shard {
        mutable std::shared_mutex mu;
        FlatMap<SharedDirectKey, SharedDirectEntry, SharedDirectKeyHash> map;
    };

    static size_t shard_index(const SharedDirectKey &k) noexcept
    {
        return static_cast<size_t>(((k.va >> 2) ^ (k.pa >> 12)) & (kShards - 1));
    }

    Shard shards_[kShards];
};

} // namespace xlt
