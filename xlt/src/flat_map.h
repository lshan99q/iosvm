// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace xlt
{

/* Compact open-addressing linear-probing hash map with power-of-two capacity and tombstones.
 * Designed as a drop-in replacement for hot std::unordered_map tables (L2 block cache,
 * tier0 hit counters, per-page verification hashes) to eliminate linked-node allocations
 * and pointer chasing. */
template <typename K, typename V, typename Hash = std::hash<K>>
class FlatMap
{
  public:
    struct Slot {
        std::pair<K, V> kv{};
        uint8_t state = 0; /* 0 = empty, 1 = occupied, 2 = tombstone */
    };

    class Iterator
    {
      public:
        Iterator() = default;
        explicit Iterator(Slot *p) : p_(p) {}
        std::pair<K, V> &operator*() const { return p_->kv; }
        std::pair<K, V> *operator->() const { return &p_->kv; }
        bool operator==(const Iterator &o) const { return p_ == o.p_; }
        bool operator!=(const Iterator &o) const { return p_ != o.p_; }
        Slot *raw() const { return p_; }

      private:
        Slot *p_ = nullptr;
    };

    FlatMap() = default;

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    size_t capacity() const { return slots_.size(); }
    Iterator end() { return Iterator(nullptr); }

    void clear()
    {
        if (size_ == 0 && tombs_ == 0)
            return;
        for (Slot &s : slots_) {
            if (s.state == 1)
                s.kv = std::pair<K, V>{};
            s.state = 0;
        }
        size_ = 0;
        tombs_ = 0;
    }

    Iterator find(const K &key)
    {
        const size_t cap = slots_.size();
        if (cap == 0 || size_ == 0)
            return end();
        const size_t mask = cap - 1;
        size_t idx = mix_hash(key) & mask;
        for (;;) {
            Slot &s = slots_[idx];
            if (s.state == 0)
                return end();
            if (s.state == 1 && s.kv.first == key)
                return Iterator(&s);
            idx = (idx + 1) & mask;
        }
    }

    const V *find_ptr(const K &key) const
    {
        const size_t cap = slots_.size();
        if (cap == 0 || size_ == 0)
            return nullptr;
        const size_t mask = cap - 1;
        size_t idx = mix_hash(key) & mask;
        for (;;) {
            const Slot &s = slots_[idx];
            if (s.state == 0)
                return nullptr;
            if (s.state == 1 && s.kv.first == key)
                return &s.kv.second;
            idx = (idx + 1) & mask;
        }
    }

    std::pair<Iterator, bool> emplace(const K &key, const V &val)
    {
        ensure_capacity();
        const size_t mask = slots_.size() - 1;
        size_t idx = mix_hash(key) & mask;
        size_t first_tomb = static_cast<size_t>(-1);
        for (;;) {
            Slot &s = slots_[idx];
            if (s.state == 0) {
                const size_t dst = first_tomb != static_cast<size_t>(-1) ? first_tomb : idx;
                if (first_tomb != static_cast<size_t>(-1))
                    tombs_--;
                Slot &t = slots_[dst];
                t.kv.first = key;
                t.kv.second = val;
                t.state = 1;
                size_++;
                return {Iterator(&t), true};
            }
            if (s.state == 1) {
                if (s.kv.first == key)
                    return {Iterator(&s), false};
            } else if (first_tomb == static_cast<size_t>(-1)) {
                first_tomb = idx;
            }
            idx = (idx + 1) & mask;
        }
    }

    V &operator[](const K &key)
    {
        auto res = emplace(key, V{});
        return res.first->second;
    }

    void erase(Iterator it)
    {
        Slot *s = it.raw();
        if (s == nullptr || s->state != 1)
            return;
        s->kv = std::pair<K, V>{};
        s->state = 2;
        size_--;
        tombs_++;
    }

    size_t erase(const K &key)
    {
        Iterator it = find(key);
        if (it == end())
            return 0;
        erase(it);
        return 1;
    }

  private:
    size_t mix_hash(const K &key) const
    {
        /* Identity std::hash on page-aligned guest physical addresses (low 12+ bits
         * zero) clusters every key into a handful of low-index buckets in a
         * power-of-two table, turning find() into long linear probe walks.
         * Always finish with one 64-bit avalanche step so page-aligned keys
         * (and any other weak caller hash) distribute uniformly. */
        uint64_t h = static_cast<uint64_t>(hash_(key));
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        return static_cast<size_t>(h);
    }

    void ensure_capacity()
    {
        const size_t cap = slots_.size();
        if (cap == 0) {
            rehash(64);
            return;
        }
        /* Keep load (occupied + tombstones) <= 65% for short probe chains. */
        if ((size_ + tombs_ + 1) * 20 >= cap * 13) {
            const size_t next_cap = (size_ * 2 >= cap) ? (cap * 2) : cap;
            rehash(next_cap);
        }
    }

    void rehash(size_t new_cap)
    {
        std::vector<Slot> next(new_cap);
        const size_t mask = new_cap - 1;
        for (Slot &s : slots_) {
            if (s.state != 1)
                continue;
            size_t idx = mix_hash(s.kv.first) & mask;
            while (next[idx].state != 0)
                idx = (idx + 1) & mask;
            next[idx].kv = std::move(s.kv);
            next[idx].state = 1;
        }
        slots_.swap(next);
        tombs_ = 0;
    }

    std::vector<Slot> slots_;
    size_t size_ = 0;
    size_t tombs_ = 0;
    Hash hash_{};
};

} // namespace xlt
