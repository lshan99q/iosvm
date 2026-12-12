// SPDX-License-Identifier: MIT
/*
 * wstore.h — guest-RAM write tracer (XLT_WSTORE / XLT_WSTORE_PA / XLT_DMA_LOG).
 *
 * The tracer answers one question for a page that executes zeroes: was a 4 KiB
 * block ever written through a path the engine can see, and if so by whom? It
 * therefore records every store that lands in guest RAM with
 *
 *   - the physical address, size and value,
 *   - the writer class (interpreter store, JIT fast path, JIT slow path, device DMA),
 *   - the store site (guest PC, 0 for DMA) and a host monotonic stamp,
 *   - for DMA writes the source file offset.
 *
 * Device DMA never passes through the engine's write_phys(): the machine's
 * virtio-blk read path calls xlt_wstore_dma_seg() (gated by XLT_DMA_LOG) so
 * those writes appear in the ring with their file offset.
 *
 * The ring keeps the most recent stores; the page/block maps keep the last
 * writer of each 16 KiB / 4 KiB region. dump_page() prints the 16 KiB fill
 * bitmap (non-zero words per 4 KiB block) plus the last writer of each block:
 *
 *   last_writer=none        the block was never written through any observed path
 *                           (DMA never covered it, or the length/offset was wrong),
 *   last_writer=device-dma  the block came from the device; a zero fill means the
 *                           DMA target or the file offset is wrong,
 *   last_writer=jit-*       the store path itself must be checked when the RAM
 *                           content disagrees with the recorded value.
 */
#pragma once

#include <cstdint>
#include <cstddef>
#include <mutex>
#include <unordered_map>

namespace xlt {

enum class WStoreWriter : uint32_t {
    kGuestStore = 0,
    kJitFast = 1,
    kJitSlow = 2,
    kDeviceDma = 3,
};

struct WStoreRec {
    uint64_t pa = 0;
    uint64_t val = 0;
    uint64_t pc = 0;
    uint64_t vt = 0;  /* host monotonic nanoseconds at record time */
    uint64_t aux = 0; /* DMA source file offset, 0 otherwise */
    uint32_t size = 0;
    uint32_t writer = 0;
};

/* Last-writer state of one 4 KiB block (or one 16 KiB page, for PageSlot). */
struct WStoreSlot {
    uint64_t base = 0;
    uint64_t val = 0;
    uint64_t pc = 0;
    uint64_t vt = 0;
    uint64_t aux = 0;
    uint32_t count = 0;
    uint32_t size = 0;
    uint32_t writer = 0;
};

class WStoreLog {
public:
    static constexpr unsigned kRing = 256;
    static constexpr uint64_t kBlockBytes = 0x1000;
    static constexpr uint64_t kPageBytes = 0x4000;

    static WStoreLog &instance();

    bool enabled() const;
    bool dma_log_enabled() const;
    bool filter_active() const;
    uint64_t filter_page() const;

    /* Record one store.  pa is a guest physical address; value holds the low
     * size bytes (DMA paths pass 0, the payload is not available there). */
    void note(uint64_t pa, unsigned size, uint64_t value, WStoreWriter writer, uint64_t pc,
              uint64_t aux = 0);
    /* Record a device DMA write: gpa/len describe the transfer, file_off its
     * source offset in the backing file. */
    void note_dma(uint64_t file_off, uint64_t gpa, uint64_t len);

    /* Print the 16 KiB fill map of page_pa plus the recent writes in that page.
     * ram/ram_base/ram_size describe the host view of guest RAM (may be null). */
    void dump_page(const char *why, uint64_t page_pa, const uint8_t *ram, uint64_t ram_base,
                   uint64_t ram_size) const;

    /* Number of non-zero 64-bit words in a RAM block. */
    static unsigned nonzero_words(const uint8_t *block, uint64_t bytes);

    const char *writer_name(uint32_t writer) const;

    /* Test hooks: reset() re-reads the environment and clears the state. */
    void reset();
    unsigned ring_count() const;
    const WStoreRec *ring_back(unsigned back) const; /* 0 = newest, null when absent */
    const WStoreSlot *block(uint64_t pa) const;       /* last writer of pa's 4 KiB block */
    const WStoreSlot *page(uint64_t pa) const;        /* last writer of pa's 16 KiB page */
    uint64_t now_ns() const;

private:
    WStoreLog();

    void note_page(uint64_t page_base, uint64_t pa, unsigned size, uint64_t value,
                   WStoreWriter writer, uint64_t pc, uint64_t vt, uint64_t aux);

    mutable std::mutex lock_;
    WStoreRec ring_[kRing];
    unsigned pos_ = 0;
    std::unordered_map<uint64_t, WStoreSlot> page_;
    std::unordered_map<uint64_t, WStoreSlot> block_;

    bool enabled_ = false;
    bool filter_ = false;
    uint64_t filter_page_ = 0;
    bool dma_log_ = false;
    uint64_t start_ns_ = 0;
};

/* Writer class of stores executed by the current host thread. The JIT slow
 * store path runs on the same host thread as the fast path, so the scope is
 * what distinguishes jit-slow from guest-store/interpreter stores. */
void wstore_set_writer(WStoreWriter writer);
WStoreWriter wstore_current_writer();

class WStoreWriterScope {
public:
    explicit WStoreWriterScope(WStoreWriter writer)
        : prev_(wstore_current_writer())
    {
        wstore_set_writer(writer);
    }
    ~WStoreWriterScope()
    {
        wstore_set_writer(prev_);
    }

    WStoreWriterScope(const WStoreWriterScope &) = delete;
    WStoreWriterScope &operator=(const WStoreWriterScope &) = delete;

private:
    WStoreWriter prev_;
};

} // namespace xlt

/* C entry points used by generated code and by the machine's DMA path. */
extern "C" void xlt_wstore_fast(const void *host_addr, uint32_t size, uint64_t value);
extern "C" void xlt_wstore_dma_seg(uint64_t file_off, uint64_t gpa, uint64_t len);
