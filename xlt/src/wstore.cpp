// SPDX-License-Identifier: MIT
/*
 * wstore.cpp — guest-RAM write tracer.
 *
 * The implementation is deliberately allocation-free on the hot "disabled"
 * path (every entry point returns before touching the locks), and uses maps for
 * the page/block last-writer tables so a block's attribution is exact and not
 * aliased by a direct-mapped hash collision.
 */
#include "wstore.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace xlt {

namespace {

thread_local WStoreWriter g_writer = WStoreWriter::kGuestStore;

uint64_t parse_hex(const char *text)
{
    if (text == nullptr || *text == '\0')
        return 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text += 2;
    char *end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 16);
    if (end == text)
        return 0;
    return static_cast<uint64_t>(value);
}

} // namespace

void wstore_set_writer(WStoreWriter writer)
{
    g_writer = writer;
}

WStoreWriter wstore_current_writer()
{
    return g_writer;
}

WStoreLog &WStoreLog::instance()
{
    static WStoreLog log;
    return log;
}

WStoreLog::WStoreLog()
{
    start_ns_ = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    reset();
}

void WStoreLog::reset()
{
    std::lock_guard<std::mutex> guard(lock_);
    std::memset(ring_, 0, sizeof(ring_));
    pos_ = 0;
    page_.clear();
    block_.clear();
    enabled_ = std::getenv("XLT_WSTORE") != nullptr;
    dma_log_ = std::getenv("XLT_DMA_LOG") != nullptr;
    const char *pa = std::getenv("XLT_WSTORE_PA");
    const uint64_t page = parse_hex(pa) & ~(kPageBytes - 1);
    filter_ = pa != nullptr && *pa != '\0' && page != 0;
    filter_page_ = page;
    enabled_ = enabled_ || dma_log_ || filter_;
}

bool WStoreLog::enabled() const
{
    return enabled_;
}

bool WStoreLog::dma_log_enabled() const
{
    return enabled_ && dma_log_;
}

bool WStoreLog::filter_active() const
{
    return filter_;
}

uint64_t WStoreLog::filter_page() const
{
    return filter_page_;
}

uint64_t WStoreLog::now_ns() const
{
    const uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    return now > start_ns_ ? now - start_ns_ : 0;
}

const char *WStoreLog::writer_name(uint32_t writer) const
{
    switch (static_cast<WStoreWriter>(writer)) {
    case WStoreWriter::kGuestStore:
        return "guest-store";
    case WStoreWriter::kJitFast:
        return "jit-fast";
    case WStoreWriter::kJitSlow:
        return "jit-slow";
    case WStoreWriter::kDeviceDma:
        return "device-dma";
    }
    return "unknown";
}

void WStoreLog::note_page(uint64_t page_base, uint64_t pa, unsigned size, uint64_t value,
                          WStoreWriter writer, uint64_t pc, uint64_t vt, uint64_t aux)
{
    WStoreSlot &p = page_[page_base];
    p.base = page_base;
    p.val = value;
    p.pc = pc;
    p.vt = vt;
    p.aux = aux;
    p.size = size;
    p.writer = static_cast<uint32_t>(writer);
    p.count++;

    const uint64_t block_base = pa & ~(kBlockBytes - 1);
    WStoreSlot &b = block_[block_base];
    b.base = block_base;
    b.val = value;
    b.pc = pc;
    b.vt = vt;
    b.aux = aux;
    b.size = size;
    b.writer = static_cast<uint32_t>(writer);
    b.count++;
}

void WStoreLog::note(uint64_t pa, unsigned size, uint64_t value, WStoreWriter writer, uint64_t pc,
                     uint64_t aux)
{
    if (!enabled_)
        return;
    if (filter_ && (pa & ~(kPageBytes - 1)) != filter_page_)
        return;
    const uint64_t vt = now_ns();
    std::lock_guard<std::mutex> guard(lock_);
    WStoreRec &rec = ring_[pos_ % kRing];
    rec.pa = pa;
    rec.val = value;
    rec.pc = pc;
    rec.vt = vt;
    rec.aux = aux;
    rec.size = size;
    rec.writer = static_cast<uint32_t>(writer);
    pos_++;
    note_page(pa & ~(kPageBytes - 1), pa, size, value, writer, pc, vt, aux);
}

void WStoreLog::note_dma(uint64_t file_off, uint64_t gpa, uint64_t len)
{
    if (!dma_log_enabled() || len == 0)
        return;
    const unsigned size = len > 0xffffffffu ? 0xffffffffu : static_cast<unsigned>(len);
    note(gpa, size, 0, WStoreWriter::kDeviceDma, 0, file_off);
}

unsigned WStoreLog::nonzero_words(const uint8_t *block, uint64_t bytes)
{
    unsigned words = 0;
    for (uint64_t off = 0; off + 8 <= bytes; off += 8) {
        uint64_t word = 0;
        std::memcpy(&word, block + off, sizeof(word));
        if (word != 0)
            words++;
    }
    return words;
}

void WStoreLog::dump_page(const char *why, uint64_t page_pa, const uint8_t *ram,
                          uint64_t ram_base, uint64_t ram_size) const
{
    if (!enabled_ || page_pa == 0)
        return;
    const uint64_t base = page_pa & ~(kPageBytes - 1);
    std::lock_guard<std::mutex> guard(lock_);

    auto pit = page_.find(base);
    if (pit != page_.end()) {
        const WStoreSlot &p = pit->second;
        std::fprintf(stderr,
                     "xlt: WTRACE %s page=%016llx slot_base=%016llx slot_cnt=%u slot_val=%016llx "
                     "slot_pc=%016llx slot_writer=%s slot_vt=%llu ring_pos=%u filter=%d\n",
                     why, static_cast<unsigned long long>(base),
                     static_cast<unsigned long long>(p.base), p.count,
                     static_cast<unsigned long long>(p.val), static_cast<unsigned long long>(p.pc),
                     writer_name(p.writer), static_cast<unsigned long long>(p.vt), pos_,
                     filter_ ? 1 : 0);
    } else {
        std::fprintf(stderr,
                     "xlt: WTRACE %s page=%016llx slot_base=0000000000000000 slot_cnt=0 "
                     "slot_val=0000000000000000 slot_pc=0000000000000000 slot_writer=none "
                     "slot_vt=0 ring_pos=%u filter=%d\n",
                     why, static_cast<unsigned long long>(base), pos_, filter_ ? 1 : 0);
    }

    for (unsigned i = 0; i < kPageBytes / kBlockBytes; i++) {
        const uint64_t bbase = base + i * kBlockBytes;
        unsigned nz = 0;
        if (ram != nullptr && bbase >= ram_base && bbase + kBlockBytes <= ram_base + ram_size)
            nz = nonzero_words(ram + (bbase - ram_base), kBlockBytes);
        const auto bit = block_.find(bbase);
        if (bit == block_.end()) {
            std::fprintf(stderr,
                         "xlt:   block[%u] pa=%016llx nz_words=%u/%llu last_writer=none\n", i,
                         static_cast<unsigned long long>(bbase), nz,
                         static_cast<unsigned long long>(kBlockBytes / 8));
        } else {
            const WStoreSlot &b = bit->second;
            std::fprintf(stderr,
                         "xlt:   block[%u] pa=%016llx nz_words=%u/%llu last_writer=%s "
                         "last_val=%016llx last_pc=%016llx last_size=%u last_vt=%llu last_aux=%016llx "
                         "cnt=%u\n",
                         i, static_cast<unsigned long long>(bbase), nz,
                         static_cast<unsigned long long>(kBlockBytes / 8), writer_name(b.writer),
                         static_cast<unsigned long long>(b.val), static_cast<unsigned long long>(b.pc),
                         b.size, static_cast<unsigned long long>(b.vt),
                         static_cast<unsigned long long>(b.aux), b.count);
        }
    }

    unsigned hits = 0;
    const unsigned cap = filter_ ? 64 : 8;
    const unsigned count = pos_ < kRing ? pos_ : kRing;
    for (unsigned i = 0; i < count && hits < cap; i++) {
        const WStoreRec &r = ring_[(pos_ + kRing - 1 - i) % kRing];
        if (r.pa < base || r.pa >= base + kPageBytes)
            continue;
        hits++;
        std::fprintf(stderr,
                     "xlt:   wring[-%u] pa=%016llx size=%u val=%016llx pc=%016llx writer=%s "
                     "vt=%llu aux=%016llx\n",
                     i, static_cast<unsigned long long>(r.pa), r.size,
                     static_cast<unsigned long long>(r.val), static_cast<unsigned long long>(r.pc),
                     writer_name(r.writer), static_cast<unsigned long long>(r.vt),
                     static_cast<unsigned long long>(r.aux));
    }
    std::fprintf(stderr, "xlt:   wring_hits=%u\n", hits);
    std::fflush(stderr);
}

unsigned WStoreLog::ring_count() const
{
    std::lock_guard<std::mutex> guard(lock_);
    return pos_ < kRing ? pos_ : kRing;
}

const WStoreRec *WStoreLog::ring_back(unsigned back) const
{
    std::lock_guard<std::mutex> guard(lock_);
    if (back >= pos_)
        return nullptr;
    return &ring_[(pos_ + kRing - 1 - back) % kRing];
}

const WStoreSlot *WStoreLog::block(uint64_t pa) const
{
    std::lock_guard<std::mutex> guard(lock_);
    const auto it = block_.find(pa & ~(kBlockBytes - 1));
    return it == block_.end() ? nullptr : &it->second;
}

const WStoreSlot *WStoreLog::page(uint64_t pa) const
{
    std::lock_guard<std::mutex> guard(lock_);
    const auto it = page_.find(pa & ~(kPageBytes - 1));
    return it == page_.end() ? nullptr : &it->second;
}

} // namespace xlt

extern "C" void xlt_wstore_dma_seg(uint64_t file_off, uint64_t gpa, uint64_t len)
{
    xlt::WStoreLog &log = xlt::WStoreLog::instance();
    if (!log.dma_log_enabled())
        return;
    log.note_dma(file_off, gpa, len);
}
