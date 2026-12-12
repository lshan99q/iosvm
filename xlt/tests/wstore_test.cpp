// SPDX-License-Identifier: MIT
/*
 * wstore_test — XLT_WSTORE ring, PA filter, writer attribution and fill bitmap.
 *
 * The tracer is configured from the environment, so every case sets the variables it needs and
 * calls reset() to re-read them; the last case restores an untraced process so later tests in the
 * suite do not observe records they did not make.
 */
#include "wstore.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

using namespace xlt;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

void clear_env()
{
    unsetenv("XLT_WSTORE");
    unsetenv("XLT_WSTORE_PA");
    unsetenv("XLT_DMA_LOG");
}

void test_ring_and_writer_class()
{
    clear_env();
    setenv("XLT_WSTORE", "1", 1);
    WStoreLog &log = WStoreLog::instance();
    log.reset();

    CHECK(log.enabled());
    CHECK(!log.filter_active());
    CHECK(log.ring_count() == 0);

    log.note(0x40001000, 8, 0x1122334455667788ULL, WStoreWriter::kGuestStore, 0x1000cafe);
    log.note(0x40001008, 4, 0xaabbccddULL, WStoreWriter::kJitFast, 0x1000cafe);
    log.note(0x40002000, 8, 0xdeadbeef, WStoreWriter::kJitSlow, 0x1000babe);

    CHECK(log.ring_count() == 3);
    const WStoreRec *newest = log.ring_back(0);
    CHECK(newest != nullptr);
    CHECK(newest->pa == 0x40002000);
    CHECK(newest->writer == static_cast<uint32_t>(WStoreWriter::kJitSlow));
    const WStoreRec *first = log.ring_back(2);
    CHECK(first != nullptr);
    CHECK(first->pa == 0x40001000);
    CHECK(first->val == 0x1122334455667788ULL);
    CHECK(first->size == 8);
    CHECK(first->pc == 0x1000cafe);
    CHECK(log.ring_back(3) == nullptr);

    const WStoreSlot *blk = log.block(0x40001000);
    CHECK(blk != nullptr);
    CHECK(blk->count == 2); /* both stores land in the same 4 KiB block */
    CHECK(blk->writer == static_cast<uint32_t>(WStoreWriter::kJitFast));
    CHECK(blk->size == 4);
    const WStoreSlot *page = log.page(0x40001008);
    CHECK(page != nullptr);
    CHECK(page->base == 0x40000000); /* 0x40001000 is 4 KiB into the 16 KiB page */
    CHECK(page->count == 3); /* 0x40002000 also lives in the 16 KiB page at 0x40000000 */
    CHECK(std::strcmp(log.writer_name(page->writer), "jit-slow") == 0);

    log.note(0x40004000, 8, 0, WStoreWriter::kDeviceDma, 0);
    CHECK(log.ring_count() == 4);
    const WStoreSlot *dma_blk = log.block(0x40004000);
    CHECK(dma_blk != nullptr);
    CHECK(dma_blk->writer == static_cast<uint32_t>(WStoreWriter::kDeviceDma));
}

void test_pa_filter()
{
    clear_env();
    setenv("XLT_WSTORE", "1", 1);
    setenv("XLT_WSTORE_PA", "40004000", 1); /* no 0x prefix: the parser should accept it */
    WStoreLog &log = WStoreLog::instance();
    log.reset();

    CHECK(log.enabled());
    CHECK(log.filter_active());
    CHECK(log.filter_page() == 0x40004000);

    log.note(0x40004000, 8, 1, WStoreWriter::kGuestStore, 0x1);
    log.note(0x40004ff8, 8, 2, WStoreWriter::kJitFast, 0x2);
    log.note(0x40008000, 8, 3, WStoreWriter::kGuestStore, 0x3); /* outside the 16 KiB page */
    log.note(0x30000000, 8, 4, WStoreWriter::kGuestStore, 0x4);

    CHECK(log.ring_count() == 2);
    CHECK(log.ring_back(0)->pa == 0x40004ff8);
    CHECK(log.ring_back(1)->pa == 0x40004000);
    CHECK(log.block(0x40004000) != nullptr);
    CHECK(log.block(0x40008000) == nullptr);
    CHECK(log.page(0x40008000) == nullptr);

    /* A page base with the 0x prefix and lower bits set must be masked down. */
    setenv("XLT_WSTORE_PA", "0x40004fff", 1);
    log.reset();
    CHECK(log.filter_page() == 0x40004000);
}

void test_dma_logging()
{
    clear_env();
    setenv("XLT_DMA_LOG", "1", 1);
    WStoreLog &log = WStoreLog::instance();
    log.reset();

    CHECK(log.enabled());
    CHECK(log.dma_log_enabled());

    const uint64_t gpa = 0x4000c000;
    const uint64_t file_off = 0x12345600ULL;
    log.note_dma(file_off, gpa, 0x4000);
    CHECK(log.ring_count() == 1);
    const WStoreRec *rec = log.ring_back(0);
    CHECK(rec != nullptr);
    CHECK(rec->pa == gpa);
    CHECK(rec->size == 0x4000);
    CHECK(rec->writer == static_cast<uint32_t>(WStoreWriter::kDeviceDma));
    CHECK(rec->aux == file_off);
    CHECK(rec->pc == 0);
    const WStoreSlot *blk = log.block(gpa);
    CHECK(blk != nullptr);
    CHECK(std::strcmp(log.writer_name(blk->writer), "device-dma") == 0);

    /* A zero-length DMA segment records nothing. */
    log.note_dma(file_off, gpa + 0x1000, 0);
    CHECK(log.ring_count() == 1);

    /* Without XLT_WSTORE the DMA path is dead even though XLT_DMA_LOG is set?  No: the DMA
     * trace is what fills the ring for device writes, so it must stay live on its own. */
    clear_env();
    setenv("XLT_WSTORE", "1", 1);
    log.reset();
    CHECK(log.dma_log_enabled() == false);
    log.note_dma(0, gpa, 0x1000);
    CHECK(log.ring_count() == 0);
}

void test_bitmap_counts()
{
    unsigned char ram[WStoreLog::kPageBytes];
    std::memset(ram, 0, sizeof(ram));
    CHECK(WStoreLog::nonzero_words(ram, WStoreLog::kBlockBytes) == 0);

    /* Second 4 KiB block: a single non-zero word. */
    ram[WStoreLog::kBlockBytes] = 0x7f;
    CHECK(WStoreLog::nonzero_words(ram, WStoreLog::kBlockBytes) == 0);
    CHECK(WStoreLog::nonzero_words(ram + WStoreLog::kBlockBytes, WStoreLog::kBlockBytes) == 1);

    /* Third block: every word non-zero. */
    std::memset(ram + 2 * WStoreLog::kBlockBytes, 0xffffffffu, WStoreLog::kBlockBytes);
    CHECK(WStoreLog::nonzero_words(ram + 2 * WStoreLog::kBlockBytes, WStoreLog::kBlockBytes) ==
          WStoreLog::kBlockBytes / 8);
    CHECK(WStoreLog::nonzero_words(ram, WStoreLog::kBlockBytes) == 0);
}

void test_writer_scope()
{
    clear_env();
    WStoreLog &log = WStoreLog::instance();
    log.reset();

    CHECK(wstore_current_writer() == WStoreWriter::kGuestStore);
    {
        WStoreWriterScope slow(WStoreWriter::kJitSlow);
        CHECK(wstore_current_writer() == WStoreWriter::kJitSlow);
        {
            WStoreWriterScope dma(WStoreWriter::kDeviceDma);
            CHECK(wstore_current_writer() == WStoreWriter::kDeviceDma);
        }
        CHECK(wstore_current_writer() == WStoreWriter::kJitSlow);
    }
    CHECK(wstore_current_writer() == WStoreWriter::kGuestStore);

    /* A disabled tracer must not record anything even with a scope active. */
    log.reset();
    {
        WStoreWriterScope fast(WStoreWriter::kJitFast);
        log.note(0x40000000, 8, 1, wstore_current_writer(), 0x1);
    }
    CHECK(log.ring_count() == 0);
}

} // namespace

int main()
{
    test_ring_and_writer_class();
    test_pa_filter();
    test_dma_logging();
    test_bitmap_counts();
    test_writer_scope();
    clear_env();
    if (g_failures != 0) {
        std::fprintf(stderr, "wstore_test: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("wstore_test: %d checks passed\n", g_checks);
    return 0;
}
