// SPDX-License-Identifier: MIT
/*
 * code_cache.h — persistent content-addressed on-disk ELF object cache for xlt.
 *
 * Each translated region is compiled into a position-independent ELF object whose host
 * runtime pointers (RAM base, SoftTLB state, ChainState, helpers) are external symbols
 * resolved by LLJIT::addObjectFile() at load time. Cache entries are keyed by SHA-256 of
 * (engine version, guest VA, opt tier, translation config, SHA-256 of guest code bytes),
 * so image changes, SMC, IC IVAU/IALLU, and engine upgrades invalidate automatically.
 */
#ifndef XLT_CODE_CACHE_H
#define XLT_CODE_CACHE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace xlt
{

struct Sha256Digest {
    std::array<uint8_t, 32> bytes{};

    bool operator==(const Sha256Digest &o) const { return bytes == o.bytes; }
    bool operator!=(const Sha256Digest &o) const { return bytes != o.bytes; }
    std::string hex(size_t num_bytes = 32) const;
};

struct Sha256DigestHash {
    size_t operator()(const Sha256Digest &d) const noexcept;
};

class Sha256
{
  public:
    Sha256();
    void update(const void *data, size_t len);
    void update_u8(uint8_t v);
    void update_u32(uint32_t v);
    void update_u64(uint64_t v);
    Sha256Digest finish();

  private:
    void compress(const uint8_t block[64]);
    uint32_t state_[8];
    uint64_t bit_len_ = 0;
    uint8_t buf_[64]{};
    size_t buf_len_ = 0;
};

Sha256Digest sha256_bytes(const void *data, size_t len);

/* Engine + ABI + LLVM version fingerprint baked into every cache key. */
std::string code_cache_version_tag();

/* Resolve the cache directory ($XLT_CACHE_DIR, $XDG_CACHE_HOME/xlt, or $HOME/.cache/xlt). */
std::string code_cache_resolve_dir();

/* Return false when XLT_CACHE=off or XLT_CACHE=0; true otherwise. */
bool code_cache_enabled_by_env();

struct DiskCacheInfo {
    std::string dir;
    std::string version_tag;
    uint64_t entries = 0;
    uint64_t pack_bytes = 0;
    bool exists = false;
};

/* Inspect or clear a persistent code cache directory (used by `xlt cache info|clear`). */
DiskCacheInfo code_cache_inspect(const std::string &dir = "");
bool code_cache_clear(const std::string &dir = "", DiskCacheInfo *before_out = nullptr);

struct DiskCacheLookupResult {
    const uint8_t *obj_data = nullptr;
    size_t obj_size = 0;
    uint64_t insns = 0;
    uint32_t page_splits = 0;
    uint8_t opt_tier = 0;
    uint8_t extra_page_count = 0;
    uint64_t extra_pages[4] = {};
    Sha256Digest extra_digest{};
};

class DiskCodeCache
{
  public:
    DiskCodeCache();
    ~DiskCodeCache();
    DiskCodeCache(const DiskCodeCache &) = delete;
    DiskCodeCache &operator=(const DiskCodeCache &) = delete;

    /* Open (or create) the persistent pack file. Safe to call repeatedly; returns true if active. */
    bool open(const std::string &dir_override = "");
    /* Process-wide shared thread-safe cache per directory so multi-vCPU engines share every
     * compiled ELF object immediately in memory without duplicate compilations. */
    static std::shared_ptr<DiskCodeCache> shared_open(const std::string &dir_override = "");
    void close();
    bool is_open() const;
    const std::string &dir() const;

    /* Zero-syscall lookup into mmap'd pack.bin or buffered pending writes. */
    bool lookup(const Sha256Digest &key, DiskCacheLookupResult *out) const;

    /* Stage a newly compiled ELF object for persistence; flushes automatically in batches. */
    void put(const Sha256Digest &key, uint64_t insns, uint32_t page_splits, uint8_t opt_tier,
             const std::vector<uint64_t> &extra_pages, const Sha256Digest &extra_digest,
             const uint8_t *obj_data, size_t obj_size);

    /* Flush all buffered entries to pack.bin under flock(LOCK_EX). */
    void flush();

    uint64_t hits() const;
    uint64_t writes() const;
    uint64_t indexed_entries() const;

  private:
    struct Impl;
    Impl *impl_ = nullptr;
};

} // namespace xlt

#endif /* XLT_CODE_CACHE_H */
