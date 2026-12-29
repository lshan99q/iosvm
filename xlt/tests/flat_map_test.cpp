// SPDX-License-Identifier: MIT
/*
 * flat_map_test.cpp — WP2 unit tests for FlatMap (open-addressing linear-probing hash map).
 */
#include "flat_map.h"

#include <cstdint>
#include <cstdio>
#include <unordered_map>

using namespace xlt;

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

struct BadHash {
    size_t operator()(uint64_t k) const { return static_cast<size_t>(k & 7u); }
};

void test_basic_and_rehash()
{
    FlatMap<uint64_t, uint64_t> fm;
    std::unordered_map<uint64_t, uint64_t> ref;

    CHECK(fm.empty());
    CHECK(fm.find(42) == fm.end());
    CHECK(fm.erase(42) == 0);

    for (uint64_t i = 1; i <= 5000; ++i) {
        const uint64_t k = i * 0x9e3779b97f4a7c15ULL;
        const uint64_t v = i * 3 + 7;
        auto res = fm.emplace(k, v);
        CHECK(res.second);
        CHECK(res.first->second == v);
        ref[k] = v;
    }
    CHECK(fm.size() == ref.size());
    for (const auto &kv : ref) {
        auto it = fm.find(kv.first);
        CHECK(it != fm.end() && it->second == kv.second);
    }

    /* Duplicate emplace must not overwrite */
    const uint64_t k1 = 1ULL * 0x9e3779b97f4a7c15ULL;
    auto dup = fm.emplace(k1, 999999ULL);
    CHECK(!dup.second && dup.first->second == ref[k1]);

    /* Erase half and check tombstones + re-insertion */
    for (uint64_t i = 1; i <= 5000; i += 2) {
        const uint64_t k = i * 0x9e3779b97f4a7c15ULL;
        CHECK(fm.erase(k) == 1);
        CHECK(fm.erase(k) == 0);
        ref.erase(k);
    }
    CHECK(fm.size() == ref.size());
    for (const auto &kv : ref) {
        auto it = fm.find(kv.first);
        CHECK(it != fm.end() && it->second == kv.second);
    }

    /* Heavy churn to trigger in-place tombstone compaction */
    for (uint64_t round = 0; round < 20; ++round) {
        for (uint64_t i = 0; i < 200; ++i) {
            const uint64_t k = 0x1000000ULL + round * 1000 + i;
            fm[k] = round + i;
            CHECK(fm.find(k) != fm.end() && fm.find(k)->second == round + i);
        }
        for (uint64_t i = 0; i < 200; ++i) {
            const uint64_t k = 0x1000000ULL + round * 1000 + i;
            CHECK(fm.erase(k) == 1);
        }
    }
    CHECK(fm.size() == ref.size());
    fm.clear();
    CHECK(fm.empty() && fm.size() == 0);
    CHECK(fm.find(2ULL * 0x9e3779b97f4a7c15ULL) == fm.end());
}

void test_heavy_collisions()
{
    FlatMap<uint64_t, uint32_t, BadHash> fm;
    for (uint64_t i = 0; i < 300; ++i)
        fm[i] = static_cast<uint32_t>(i * 11);
    for (uint64_t i = 0; i < 300; i += 3)
        CHECK(fm.erase(i) == 1);
    for (uint64_t i = 0; i < 300; ++i) {
        auto it = fm.find(i);
        if (i % 3 == 0)
            CHECK(it == fm.end());
        else
            CHECK(it != fm.end() && it->second == static_cast<uint32_t>(i * 11));
    }
    for (uint64_t i = 0; i < 300; i += 3)
        fm[i] = static_cast<uint32_t>(i * 13);
    for (uint64_t i = 0; i < 300; ++i) {
        auto it = fm.find(i);
        CHECK(it != fm.end());
        const uint32_t want = static_cast<uint32_t>(i % 3 == 0 ? i * 13 : i * 11);
        CHECK(it->second == want);
    }
}

} // namespace

int main()
{
    test_basic_and_rehash();
    test_heavy_collisions();
    std::printf("flat_map_test: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
