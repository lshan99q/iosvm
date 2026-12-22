// SPDX-License-Identifier: MIT
/*
 * code_cache.cpp — persistent append-only ELF object pack cache for xlt.
 */
#include "code_cache.h"

#include "llvm/Config/llvm-config.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <elf.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace xlt
{
namespace
{

constexpr uint32_t kRecordMagic = 0x584c5443u; /* "XLTC" */
constexpr uint32_t kRecordVersion = 1u;
constexpr size_t kFlushBatchSize = 256u;

struct alignas(8) DiskRecordHeader {
    uint32_t magic;
    uint32_t version;
    uint8_t key[32];
    uint64_t insns;
    uint32_t page_splits;
    uint32_t obj_size;
    uint32_t obj_crc32;
    uint8_t opt_tier;
    uint8_t extra_page_count;
    uint16_t reserved;
    uint64_t extra_pages[4];
    uint8_t extra_digest[32];
};
static_assert(sizeof(DiskRecordHeader) == 128, "DiskRecordHeader must be 128 bytes");

constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u,
};

inline uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

uint32_t crc32_bytes(const uint8_t *data, size_t len)
{
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int j = 0; j < 8; j++)
                c = (c & 1u) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++)
        crc = table[(crc ^ data[i]) & 0xffu] ^ (crc >> 8);
    return crc ^ 0xffffffffu;
}

size_t align8(size_t n)
{
    return (n + 7u) & ~size_t(7u);
}

bool mkdir_p(const std::string &path)
{
    if (path.empty())
        return false;
    std::string cur;
    size_t i = 0;
    if (path[0] == '/') {
        cur = "/";
        i = 1;
    }
    while (i < path.size()) {
        size_t slash = path.find('/', i);
        std::string part =
            (slash == std::string::npos) ? path.substr(i) : path.substr(i, slash - i);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/')
                cur.push_back('/');
            cur += part;
            if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST)
                return false;
        }
        if (slash == std::string::npos)
            break;
        i = slash + 1;
    }
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool write_all(int fd, const void *buf, size_t len)
{
    const auto *p = static_cast<const uint8_t *>(buf);
    while (len > 0) {
        ssize_t n = ::write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        p += static_cast<size_t>(n);
        len -= static_cast<size_t>(n);
    }
    return true;
}

/* Global registry of live DiskCodeCache instances so QEMU's direct exit() still flushes.
 *
 * M1.32bu: a QEMU process runs one xlt engine per vCPU, each with its own Jit and therefore
 * its own DiskCodeCache.  The engines are created and destroyed on different host threads
 * concurrently (PSCI CPU_ON, machine teardown), so the registry itself is shared mutable
 * state: push_back/erase without a lock corrupted the vector (and g_atexit_hooked raced).
 * Guard the registry with its own small mutex; it is leaf-most and never nests with the
 * Jit mutex (a Jit's DiskCodeCache is constructed before the Jit takes any lock and
 * destroyed after). */
std::mutex &live_caches_mu()
{
    static std::mutex m;
    return m;
}

std::vector<DiskCodeCache *> &live_caches()
{
    static std::vector<DiskCodeCache *> v;
    return v;
}

std::mutex &shared_caches_mu()
{
    static std::mutex m;
    return m;
}

std::unordered_map<std::string, std::shared_ptr<DiskCodeCache>> &shared_caches()
{
    static std::unordered_map<std::string, std::shared_ptr<DiskCodeCache>> m;
    return m;
}

bool g_atexit_hooked = false;

void flush_all_live_caches()
{
    std::vector<DiskCodeCache *> snapshot;
    {
        std::lock_guard<std::mutex> lk(live_caches_mu());
        snapshot = live_caches();
    }
    for (DiskCodeCache *c : snapshot) {
        if (c != nullptr)
            c->flush();
    }
}

uint64_t max_pack_bytes()
{
    const char *env = std::getenv("XLT_CACHE_MAX_MB");
    if (env != nullptr && env[0] != '\0') {
        uint64_t mb = std::strtoull(env, nullptr, 10);
        if (mb > 0)
            return mb * 1024ULL * 1024ULL;
    }
    return 512ULL * 1024ULL * 1024ULL; /* 512 MiB soft cap */
}

} // namespace

std::string Sha256Digest::hex(size_t num_bytes) const
{
    static constexpr char kHex[] = "0123456789abcdef";
    const size_t n = std::min<size_t>(num_bytes, 32u);
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
        out.push_back(kHex[(bytes[i] >> 4) & 0xfu]);
        out.push_back(kHex[bytes[i] & 0xfu]);
    }
    return out;
}

size_t Sha256DigestHash::operator()(const Sha256Digest &d) const noexcept
{
    uint64_t h0 = 0, h1 = 0;
    std::memcpy(&h0, d.bytes.data(), 8);
    std::memcpy(&h1, d.bytes.data() + 8, 8);
    return static_cast<size_t>(h0 ^ (h1 * 0x9e3779b97f4a7c15ULL));
}

Sha256::Sha256()
{
    state_[0] = 0x6a09e667u;
    state_[1] = 0xbb67ae85u;
    state_[2] = 0x3c6ef372u;
    state_[3] = 0xa54ff53au;
    state_[4] = 0x510e527fu;
    state_[5] = 0x9b05688cu;
    state_[6] = 0x1f83d9abu;
    state_[7] = 0x5be0cd19u;
}

void Sha256::compress(const uint8_t block[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
               static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256::update(const void *data, size_t len)
{
    const auto *p = static_cast<const uint8_t *>(data);
    bit_len_ += static_cast<uint64_t>(len) * 8ULL;
    while (len > 0) {
        size_t take = std::min(len, 64u - buf_len_);
        std::memcpy(buf_ + buf_len_, p, take);
        buf_len_ += take;
        p += take;
        len -= take;
        if (buf_len_ == 64u) {
            compress(buf_);
            buf_len_ = 0;
        }
    }
}

void Sha256::update_u8(uint8_t v)
{
    update(&v, 1);
}
void Sha256::update_u32(uint32_t v)
{
    update(&v, sizeof(v));
}
void Sha256::update_u64(uint64_t v)
{
    update(&v, sizeof(v));
}

Sha256Digest Sha256::finish()
{
    buf_[buf_len_++] = 0x80u;
    if (buf_len_ > 56u) {
        std::memset(buf_ + buf_len_, 0, 64u - buf_len_);
        compress(buf_);
        buf_len_ = 0;
    }
    std::memset(buf_ + buf_len_, 0, 56u - buf_len_);
    for (int i = 0; i < 8; i++)
        buf_[56 + i] = static_cast<uint8_t>((bit_len_ >> (56 - i * 8)) & 0xffu);
    compress(buf_);

    Sha256Digest out;
    for (int i = 0; i < 8; i++) {
        out.bytes[i * 4 + 0] = static_cast<uint8_t>((state_[i] >> 24) & 0xffu);
        out.bytes[i * 4 + 1] = static_cast<uint8_t>((state_[i] >> 16) & 0xffu);
        out.bytes[i * 4 + 2] = static_cast<uint8_t>((state_[i] >> 8) & 0xffu);
        out.bytes[i * 4 + 3] = static_cast<uint8_t>(state_[i] & 0xffu);
    }
    return out;
}

Sha256Digest sha256_bytes(const void *data, size_t len)
{
    Sha256 h;
    h.update(data, len);
    return h.finish();
}

/* Reads the GNU build-id note (NT_GNU_BUILD_ID) of an ELF64 executable. */
bool elf_build_id(const char *path, std::string *out)
{
    int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    auto read_at = [fd](uint64_t off, void *buf, size_t len) {
        return ::pread(fd, buf, len, static_cast<off_t>(off)) == static_cast<ssize_t>(len);
    };
    bool ok = false;
    Elf64_Ehdr eh{};
    if (read_at(0, &eh, sizeof(eh)) && std::memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0 &&
        eh.e_ident[EI_CLASS] == ELFCLASS64 && eh.e_phoff != 0 && eh.e_phnum > 0 &&
        eh.e_phnum <= 512u && eh.e_phentsize >= sizeof(Elf64_Phdr)) {
        for (unsigned i = 0; i < eh.e_phnum && !ok; i++) {
            Elf64_Phdr ph{};
            if (!read_at(eh.e_phoff + static_cast<uint64_t>(i) * eh.e_phentsize, &ph, sizeof(ph)))
                break;
            if (ph.p_type != PT_NOTE || ph.p_filesz == 0 || ph.p_filesz > (64u << 10))
                continue;
            std::vector<uint8_t> note(ph.p_filesz);
            if (!read_at(ph.p_offset, note.data(), note.size()))
                continue;
            size_t pos = 0;
            while (pos + sizeof(Elf64_Nhdr) <= note.size()) {
                Elf64_Nhdr nh{};
                std::memcpy(&nh, note.data() + pos, sizeof(nh));
                const size_t name_off = pos + sizeof(nh);
                const size_t desc_off = name_off + ((static_cast<size_t>(nh.n_namesz) + 3u) & ~3u);
                const size_t next = desc_off + ((static_cast<size_t>(nh.n_descsz) + 3u) & ~3u);
                if (name_off + nh.n_namesz > note.size() ||
                    desc_off + static_cast<size_t>(nh.n_descsz) > note.size() || next > note.size())
                    break;
                const char *name = reinterpret_cast<const char *>(note.data() + name_off);
                if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 &&
                    std::memcmp(name, "GNU", 3) == 0) {
                    static const char hex[] = "0123456789abcdef";
                    out->clear();
                    for (size_t b = 0; b < nh.n_descsz; b++) {
                        const uint8_t v = note[desc_off + b];
                        out->push_back(hex[v >> 4]);
                        out->push_back(hex[v & 0xfu]);
                    }
                    ok = true;
                    break;
                }
                pos = next;
            }
        }
    }
    ::close(fd);
    return ok;
}

/* Identity of the running engine binary. The GNU build-id changes whenever the executable
 * (xlt CLI or the QEMU binary libxlt is linked into) is relinked, so cached objects produced
 * by different codegen can never be mixed. Falls back to the /proc/self/exe stat triplet for
 * toolchains that emit no build-id. */
std::string engine_identity()
{
    std::string id;
    if (elf_build_id("/proc/self/exe", &id) && !id.empty())
        return id;
    struct stat st{};
    if (::stat("/proc/self/exe", &st) == 0) {
        return "st:" + std::to_string(static_cast<unsigned long long>(st.st_dev)) + ":" +
               std::to_string(static_cast<unsigned long long>(st.st_ino)) + ":" +
               std::to_string(static_cast<unsigned long long>(st.st_size)) + ":" +
               std::to_string(static_cast<unsigned long long>(st.st_mtim.tv_sec)) + "." +
               std::to_string(static_cast<unsigned long long>(st.st_mtim.tv_nsec));
    }
    return "unknown";
}

std::string code_cache_version_tag()
{
    std::string tag = "xlt-ocache-v1|llvm" LLVM_VERSION_STRING "|pic-small-6reg";
    tag += "|eng=";
    tag += engine_identity();
    if (const char *force = std::getenv("XLT_CACHE_TAG")) {
        if (force[0] != '\0') {
            tag += "|tag=";
            tag += force;
        }
    }
    if (const char *opt = std::getenv("XLT_OPT")) {
        tag += "|opt=";
        tag += opt;
    }
    return tag;
}

std::string code_cache_resolve_dir()
{
    if (const char *d = std::getenv("XLT_CACHE_DIR")) {
        if (d[0] != '\0')
            return d;
    }
    if (const char *xdg = std::getenv("XDG_CACHE_HOME")) {
        if (xdg[0] != '\0')
            return std::string(xdg) + "/xlt";
    }
    if (const char *home = std::getenv("HOME")) {
        if (home[0] != '\0')
            return std::string(home) + "/.cache/xlt";
    }
    return {};
}

bool code_cache_enabled_by_env()
{
    const char *env = std::getenv("XLT_CACHE");
    if (env == nullptr || env[0] == '\0')
        return true;
    return std::strcmp(env, "0") != 0 && std::strcmp(env, "off") != 0 &&
           std::strcmp(env, "OFF") != 0 && std::strcmp(env, "false") != 0;
}

DiskCacheInfo code_cache_inspect(const std::string &dir_override)
{
    DiskCacheInfo info;
    info.dir = dir_override.empty() ? code_cache_resolve_dir() : dir_override;
    info.version_tag = code_cache_version_tag();
    if (info.dir.empty())
        return info;
    const std::string pack_path = info.dir + "/pack.bin";
    struct stat st{};
    if (::stat(pack_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        return info;
    info.exists = true;
    info.pack_bytes = static_cast<uint64_t>(st.st_size);
    if (st.st_size < static_cast<off_t>(sizeof(DiskRecordHeader)))
        return info;
    int fd = ::open(pack_path.c_str(), O_RDONLY);
    if (fd < 0)
        return info;
    const size_t fsize = static_cast<size_t>(st.st_size);
    void *map = ::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (map == MAP_FAILED)
        return info;
    const auto *base = static_cast<const uint8_t *>(map);
    size_t pos = 0;
    while (pos + sizeof(DiskRecordHeader) <= fsize) {
        DiskRecordHeader hdr{};
        std::memcpy(&hdr, base + pos, sizeof(hdr));
        if (hdr.magic != kRecordMagic || hdr.version != kRecordVersion)
            break;
        const size_t payload_off = pos + sizeof(DiskRecordHeader);
        const size_t aligned = align8(hdr.obj_size);
        if (payload_off + aligned > fsize)
            break;
        info.entries++;
        pos = payload_off + aligned;
    }
    ::munmap(map, fsize);
    return info;
}

bool code_cache_clear(const std::string &dir_override, DiskCacheInfo *before_out)
{
    DiskCacheInfo before = code_cache_inspect(dir_override);
    if (before_out != nullptr)
        *before_out = before;
    if (before.dir.empty())
        return false;
    const std::string pack_path = before.dir + "/pack.bin";
    const std::string lock_path = before.dir + "/cache.lock";
    bool ok = true;
    if (::unlink(pack_path.c_str()) != 0 && errno != ENOENT)
        ok = false;
    if (::unlink(lock_path.c_str()) != 0 && errno != ENOENT)
        ok = false;
    {
        std::lock_guard<std::mutex> lk(shared_caches_mu());
        shared_caches().erase(before.dir);
    }
    return ok;
}

struct DiskCodeCache::Impl {
    struct EntryRef {
        bool in_pending = false;
        size_t offset = 0; /* offset in mmap or index in pending */
        uint32_t obj_size = 0;
        uint64_t insns = 0;
        uint32_t page_splits = 0;
        uint8_t opt_tier = 0;
        uint8_t extra_page_count = 0;
        uint64_t extra_pages[4] = {};
        Sha256Digest extra_digest{};
    };
    struct PendingRecord {
        DiskRecordHeader hdr{};
        std::vector<uint8_t> obj;
    };

    mutable std::shared_mutex mu;
    std::string dir;
    std::string pack_path;
    std::string lock_path;
    bool open_ok = false;
    void *mmap_base = nullptr;
    size_t mmap_size = 0;
    std::unordered_map<Sha256Digest, EntryRef, Sha256DigestHash> index;
    /* deque guarantees push_back never invalidates pointers to previously staged obj buffers
     * while another vCPU thread concurrently loads a hit from lookup(). */
    std::deque<PendingRecord> pending;
    size_t pending_flushed = 0;
    mutable std::atomic<uint64_t> hit_count{0};
    std::atomic<uint64_t> write_count{0};
};

DiskCodeCache::DiskCodeCache() : impl_(new Impl())
{
    bool hook = false;
    {
        std::lock_guard<std::mutex> lk(live_caches_mu());
        live_caches().push_back(this);
        hook = !g_atexit_hooked;
        if (hook)
            g_atexit_hooked = true;
    }
    if (hook)
        std::atexit(flush_all_live_caches);
}

DiskCodeCache::~DiskCodeCache()
{
    close();
    {
        std::lock_guard<std::mutex> lk(live_caches_mu());
        auto &v = live_caches();
        v.erase(std::remove(v.begin(), v.end(), this), v.end());
    }
    delete impl_;
}

std::shared_ptr<DiskCodeCache> DiskCodeCache::shared_open(const std::string &dir_override)
{
    const std::string resolved = dir_override.empty() ? code_cache_resolve_dir() : dir_override;
    if (resolved.empty())
        return nullptr;
    std::lock_guard<std::mutex> lk(shared_caches_mu());
    auto &map = shared_caches();
    auto it = map.find(resolved);
    if (it != map.end())
        return it->second;
    auto cache = std::make_shared<DiskCodeCache>();
    if (!cache->open(resolved))
        return nullptr;
    map.emplace(resolved, cache);
    return cache;
}

bool DiskCodeCache::open(const std::string &dir_override)
{
    std::unique_lock<std::shared_mutex> lk(impl_->mu);
    if (impl_->open_ok)
        return true;
    impl_->dir = dir_override.empty() ? code_cache_resolve_dir() : dir_override;
    if (impl_->dir.empty())
        return false;
    if (!mkdir_p(impl_->dir))
        return false;
    impl_->pack_path = impl_->dir + "/pack.bin";
    impl_->lock_path = impl_->dir + "/cache.lock";
    impl_->open_ok = true;

    int fd = ::open(impl_->pack_path.c_str(), O_RDONLY);
    if (fd < 0)
        return true; /* fresh empty cache */

    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(DiskRecordHeader))) {
        ::close(fd);
        return true;
    }
    const size_t fsize = static_cast<size_t>(st.st_size);
    void *map = ::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (map == MAP_FAILED)
        return true;

    impl_->mmap_base = map;
    impl_->mmap_size = fsize;
    const auto *base = static_cast<const uint8_t *>(map);
    size_t pos = 0;
    while (pos + sizeof(DiskRecordHeader) <= fsize) {
        DiskRecordHeader hdr{};
        std::memcpy(&hdr, base + pos, sizeof(hdr));
        if (hdr.magic != kRecordMagic || hdr.version != kRecordVersion || hdr.extra_page_count > 4)
            break;
        const size_t payload_off = pos + sizeof(DiskRecordHeader);
        const size_t aligned = align8(hdr.obj_size);
        if (payload_off + aligned > fsize)
            break;
        if (hdr.obj_size > 0 && crc32_bytes(base + payload_off, hdr.obj_size) == hdr.obj_crc32) {
            Sha256Digest k;
            std::memcpy(k.bytes.data(), hdr.key, 32);
            Impl::EntryRef ref;
            ref.in_pending = false;
            ref.offset = payload_off;
            ref.obj_size = hdr.obj_size;
            ref.insns = hdr.insns;
            ref.page_splits = hdr.page_splits;
            ref.opt_tier = hdr.opt_tier;
            ref.extra_page_count = hdr.extra_page_count;
            for (int i = 0; i < 4; i++)
                ref.extra_pages[i] = hdr.extra_pages[i];
            std::memcpy(ref.extra_digest.bytes.data(), hdr.extra_digest, 32);
            impl_->index[k] = ref;
        }
        pos = payload_off + aligned;
    }
    return true;
}

void DiskCodeCache::close()
{
    flush();
    std::unique_lock<std::shared_mutex> lk(impl_->mu);
    if (!impl_->open_ok)
        return;
    if (impl_->mmap_base != nullptr) {
        ::munmap(impl_->mmap_base, impl_->mmap_size);
        impl_->mmap_base = nullptr;
        impl_->mmap_size = 0;
    }
    impl_->index.clear();
    impl_->pending.clear();
    impl_->pending_flushed = 0;
    impl_->open_ok = false;
}

bool DiskCodeCache::is_open() const
{
    std::shared_lock<std::shared_mutex> lk(impl_->mu);
    return impl_->open_ok;
}

const std::string &DiskCodeCache::dir() const
{
    return impl_->dir;
}

bool DiskCodeCache::lookup(const Sha256Digest &key, DiskCacheLookupResult *out) const
{
    std::shared_lock<std::shared_mutex> lk(impl_->mu);
    if (!impl_->open_ok)
        return false;
    auto it = impl_->index.find(key);
    if (it == impl_->index.end())
        return false;
    const Impl::EntryRef &ref = it->second;
    const uint8_t *ptr = nullptr;
    if (ref.in_pending) {
        if (ref.offset >= impl_->pending.size())
            return false;
        ptr = impl_->pending[ref.offset].obj.data();
    } else {
        if (impl_->mmap_base == nullptr || ref.offset + ref.obj_size > impl_->mmap_size)
            return false;
        ptr = static_cast<const uint8_t *>(impl_->mmap_base) + ref.offset;
    }
    if (out != nullptr) {
        out->obj_data = ptr;
        out->obj_size = ref.obj_size;
        out->insns = ref.insns;
        out->page_splits = ref.page_splits;
        out->opt_tier = ref.opt_tier;
        out->extra_page_count = ref.extra_page_count;
        for (int i = 0; i < 4; i++)
            out->extra_pages[i] = ref.extra_pages[i];
        out->extra_digest = ref.extra_digest;
    }
    impl_->hit_count.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void DiskCodeCache::put(const Sha256Digest &key, uint64_t insns, uint32_t page_splits,
                        uint8_t opt_tier, const std::vector<uint64_t> &extra_pages,
                        const Sha256Digest &extra_digest, const uint8_t *obj_data, size_t obj_size)
{
    bool need_flush = false;
    {
        std::unique_lock<std::shared_mutex> lk(impl_->mu);
        if (!impl_->open_ok || obj_data == nullptr || obj_size == 0 || extra_pages.size() > 4)
            return;
        if (impl_->index.count(key) != 0)
            return;

        Impl::PendingRecord rec;
        rec.hdr.magic = kRecordMagic;
        rec.hdr.version = kRecordVersion;
        std::memcpy(rec.hdr.key, key.bytes.data(), 32);
        rec.hdr.insns = insns;
        rec.hdr.page_splits = page_splits;
        rec.hdr.obj_size = static_cast<uint32_t>(obj_size);
        rec.hdr.obj_crc32 = crc32_bytes(obj_data, obj_size);
        rec.hdr.opt_tier = opt_tier;
        rec.hdr.extra_page_count = static_cast<uint8_t>(extra_pages.size());
        rec.hdr.reserved = 0;
        for (size_t i = 0; i < 4; i++)
            rec.hdr.extra_pages[i] = i < extra_pages.size() ? extra_pages[i] : 0ULL;
        std::memcpy(rec.hdr.extra_digest, extra_digest.bytes.data(), 32);
        rec.obj.assign(obj_data, obj_data + obj_size);

        const size_t idx = impl_->pending.size();
        impl_->pending.push_back(std::move(rec));

        Impl::EntryRef ref;
        ref.in_pending = true;
        ref.offset = idx;
        ref.obj_size = static_cast<uint32_t>(obj_size);
        ref.insns = insns;
        ref.page_splits = page_splits;
        ref.opt_tier = opt_tier;
        ref.extra_page_count = static_cast<uint8_t>(extra_pages.size());
        for (size_t i = 0; i < 4; i++)
            ref.extra_pages[i] = i < extra_pages.size() ? extra_pages[i] : 0ULL;
        ref.extra_digest = extra_digest;
        impl_->index.emplace(key, ref);
        impl_->write_count.fetch_add(1, std::memory_order_relaxed);

        need_flush = (impl_->pending.size() - impl_->pending_flushed >= kFlushBatchSize);
    }
    if (need_flush)
        flush();
}

void DiskCodeCache::flush()
{
    std::unique_lock<std::shared_mutex> lk(impl_->mu);
    if (!impl_->open_ok || impl_->pending_flushed >= impl_->pending.size())
        return;

    int lfd = ::open(impl_->lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd < 0)
        return;
    if (::flock(lfd, LOCK_EX) != 0) {
        ::close(lfd);
        return;
    }

    int fd = ::open(impl_->pack_path.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (fd >= 0) {
        struct stat st{};
        uint64_t cur_size = (::fstat(fd, &st) == 0 && st.st_size > 0)
                                ? static_cast<uint64_t>(st.st_size)
                                : 0ULL;
        const uint64_t cap = max_pack_bytes();
        static constexpr uint8_t kZeroPad[8] = {};
        for (size_t i = impl_->pending_flushed; i < impl_->pending.size(); i++) {
            const auto &rec = impl_->pending[i];
            const size_t pad = align8(rec.obj.size()) - rec.obj.size();
            const uint64_t rec_bytes = sizeof(DiskRecordHeader) + rec.obj.size() + pad;
            if (cur_size + rec_bytes > cap)
                break;
            if (!write_all(fd, &rec.hdr, sizeof(rec.hdr)))
                break;
            if (!write_all(fd, rec.obj.data(), rec.obj.size()))
                break;
            if (pad > 0 && !write_all(fd, kZeroPad, pad))
                break;
            cur_size += rec_bytes;
        }
        ::close(fd);
    }
    impl_->pending_flushed = impl_->pending.size();
    ::flock(lfd, LOCK_UN);
    ::close(lfd);
}

uint64_t DiskCodeCache::hits() const
{
    return impl_->hit_count.load(std::memory_order_relaxed);
}

uint64_t DiskCodeCache::writes() const
{
    return impl_->write_count.load(std::memory_order_relaxed);
}

uint64_t DiskCodeCache::indexed_entries() const
{
    std::shared_lock<std::shared_mutex> lk(impl_->mu);
    return static_cast<uint64_t>(impl_->index.size());
}

} // namespace xlt
