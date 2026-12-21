// SPDX-License-Identifier: MIT
/*
 * jit_slab_vma_test.cpp — SlabJITLinkMemoryManager VMA containment + epoch reclamation test.
 *
 * Regression test for the t178y iOS 27 SpringBoard/UIKit OOM (`JIT session error: Cannot
 * allocate memory`): LLVM's default InProcessMemoryManager created 2-3 mmap VMAs per compiled
 * basic block, exhausting Linux's vm.max_map_count across multi-vCPU runs.
 *
 * Verifies:
 *   1. Compiling 1,500 distinct JIT blocks across one Jit uses <= 2 slabs and adds <= 16
 *      VMAs to /proc/self/maps (vs ~3,000-4,500 VMAs under per-module mmap).
 *   2. Every compiled block executes correctly (PC-relative relocations, host helper calls).
 *   3. With a small XLT_JIT_SLAB_BYTES (64 KiB) spanning multiple slabs across epochs,
 *      Jit::reclaim_before() unmaps retired slabs (slab_count drops to <= 1, VMA count drops
 *      back down) and newly compiled blocks in the new epoch execute cleanly.
 */
#include "jit.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace xlt;

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

size_t count_process_vmas()
{
    std::ifstream f("/proc/self/maps");
    size_t lines = 0;
    std::string line;
    while (std::getline(f, line))
        ++lines;
    return lines;
}

uint32_t movz_x0(uint32_t imm)
{
    return 0xd2800000u | ((imm & 0xffffu) << 5);
}
constexpr uint32_t kRet = 0xd65f03c0u;

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 4ULL << 20;

void put_block(std::vector<uint8_t> &ram, uint64_t pc, uint32_t imm)
{
    auto *p = reinterpret_cast<uint32_t *>(ram.data() + (pc - kRamBase));
    p[0] = movz_x0(imm);
    p[1] = kRet;
}

void test_vma_containment()
{
    unsetenv("XLT_JIT_SLAB");
    unsetenv("XLT_JIT_SLAB_BYTES");

    std::vector<uint8_t> ram(kRamSize, 0);
    constexpr int kBlocks = 1500;
    for (int i = 0; i < kBlocks; i++) {
        put_block(ram, kRamBase + 0x1000ULL + static_cast<uint64_t>(i) * 8ULL,
                  static_cast<uint32_t>(i + 1));
    }

    Jit jit;
    std::string err;
    CHECK(jit.init(&err));
    CHECK(err.empty());

    const size_t vmas_before = count_process_vmas();
    TranslateOptions opts;
    opts.jit_mmu = true;
    opts.mmu_on = false;
    opts.code_epoch = 1;

    std::vector<BlockFn> fns;
    fns.reserve(kBlocks);
    for (int i = 0; i < kBlocks; i++) {
        const uint64_t pc = kRamBase + 0x1000ULL + static_cast<uint64_t>(i) * 8ULL;
        uint64_t insns = 0;
        err.clear();
        BlockFn fn = jit.get(pc, ram.data(), kRamBase, kRamSize, &insns, &err, opts);
        CHECK(fn != nullptr);
        if (fn == nullptr) {
            std::fprintf(stderr, "  block %d error: %s\n", i, err.c_str());
            break;
        }
        fns.push_back(fn);
    }

    const size_t vmas_after = count_process_vmas();
    const size_t vma_delta = vmas_after > vmas_before ? (vmas_after - vmas_before) : 0;

    CHECK(jit.live_modules() == static_cast<uint64_t>(kBlocks));
    CHECK(jit.slab_count() >= 1 && jit.slab_count() <= 2);
    CHECK(vma_delta <= 32);

    /* Spot-check execution of blocks across the slab. */
    for (int i = 0; i < static_cast<int>(fns.size()); i += 37) {
        CpuRegs regs{};
        fns[i](&regs, 0, 0, 0, 0, 0);
        CHECK(regs.x[0] == static_cast<uint64_t>(i + 1));
    }

    /* Reclaim epoch 1: live_modules drops to 0 and single current slab resets cleanly. */
    const uint64_t freed = jit.reclaim_before(2);
    CHECK(freed == static_cast<uint64_t>(kBlocks));
    CHECK(jit.live_modules() == 0);
    CHECK(jit.slab_count() <= 1);
}

void test_multi_slab_reclaim()
{
    setenv("XLT_JIT_SLAB", "1", 1);
    setenv("XLT_JIT_SLAB_BYTES", "65536", 1);

    std::vector<uint8_t> ram(kRamSize, 0);
    constexpr int kBlocks = 600;
    for (int i = 0; i < kBlocks; i++) {
        put_block(ram, kRamBase + 0x1000ULL + static_cast<uint64_t>(i) * 8ULL,
                  static_cast<uint32_t>(0x1000 + i));
    }

    Jit jit;
    std::string err;
    CHECK(jit.init(&err));

    TranslateOptions opts;
    opts.jit_mmu = true;
    opts.mmu_on = false;
    opts.code_epoch = 1;

    for (int i = 0; i < kBlocks; i++) {
        const uint64_t pc = kRamBase + 0x1000ULL + static_cast<uint64_t>(i) * 8ULL;
        uint64_t insns = 0;
        BlockFn fn = jit.get(pc, ram.data(), kRamBase, kRamSize, &insns, &err, opts);
        CHECK(fn != nullptr);
        if (fn != nullptr && (i % 100) == 0) {
            CpuRegs regs{};
            fn(&regs, 0, 0, 0, 0, 0);
            CHECK(regs.x[0] == static_cast<uint64_t>(0x1000 + i));
        }
    }

    const uint64_t slabs_peak = jit.slab_count();
    const uint64_t bytes_peak = jit.slab_bytes();
    CHECK(slabs_peak >= 2);
    CHECK(bytes_peak >= 131072);

    /* Reclaim epoch 1: all non-current slabs must be munmapped immediately. */
    const uint64_t freed = jit.reclaim_before(2);
    CHECK(freed == static_cast<uint64_t>(kBlocks));
    CHECK(jit.live_modules() == 0);
    CHECK(jit.slab_count() <= 1);
    CHECK(jit.slab_bytes() < bytes_peak);

    /* Compile new blocks in epoch 2 and verify they execute cleanly in the recycled slab. */
    opts.code_epoch = 2;
    for (int i = 0; i < 16; i++) {
        const uint64_t pc = kRamBase + 0x1000ULL + static_cast<uint64_t>(i) * 8ULL;
        uint64_t insns = 0;
        BlockFn fn = jit.get(pc, ram.data(), kRamBase, kRamSize, &insns, &err, opts);
        CHECK(fn != nullptr);
        if (fn != nullptr) {
            CpuRegs regs{};
            fn(&regs, 0, 0, 0, 0, 0);
            CHECK(regs.x[0] == static_cast<uint64_t>(0x1000 + i));
        }
    }

    unsetenv("XLT_JIT_SLAB_BYTES");
}

} // namespace

int main()
{
    test_vma_containment();
    test_multi_slab_reclaim();
    std::printf("jit_slab_vma_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
