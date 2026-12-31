// SPDX-License-Identifier: MIT
/*
 * p2_shared_direct_test.cpp — B1 unit & concurrency tests for position-independent (PIC)
 * direct_jit code executed across two completely independent vCPU contexts (JitTlbState,
 * JitChainState, CpuRegs, active_sp_slot, and host backing pages) with zero crosstalk.
 */
#include "direct_jit.h"
#include "lift.h"
#include "p2.h"
#include "shared_direct_cache.h"
#include "xlt.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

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

uint32_t enc_add_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0x91000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_sub_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0xd1000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_ldr_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_str_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_add_reg(uint32_t rd, uint32_t rn, uint32_t rm)
{
    return 0x8b000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_b(int32_t byte_off)
{
    return 0x14000000u | (static_cast<uint32_t>(byte_off >> 2) & 0x03ffffffu);
}
uint32_t enc_ret()
{
    return 0xd65f03c0u;
}

uint64_t dummy_slow_ld(uint64_t, uint64_t, uint64_t, uint64_t *)
{
    return 1;
}
uint64_t dummy_slow_st(uint64_t, uint64_t, uint64_t, uint64_t)
{
    return 1;
}
void dummy_sp_write(uint64_t) {}
uint32_t g_test_excl_mask = 0;

bool resolve_test_sym(const char *nm, uint64_t *out)
{
    if (std::strcmp(nm, "xlt_mmu_slow_ld") == 0) {
        *out = reinterpret_cast<uint64_t>(&dummy_slow_ld);
        return true;
    }
    if (std::strcmp(nm, "xlt_mmu_slow_st") == 0) {
        *out = reinterpret_cast<uint64_t>(&dummy_slow_st);
        return true;
    }
    if (std::strcmp(nm, "xlt_sp_write") == 0) {
        *out = reinterpret_cast<uint64_t>(&dummy_sp_write);
        return true;
    }
    if (std::strcmp(nm, "xlt_excl_line_mask") == 0) {
        *out = reinterpret_cast<uint64_t>(&g_test_excl_mask);
        return true;
    }
    if (std::strcmp(nm, "xlt_current_tlb_table") == 0) {
        *out = reinterpret_cast<uint64_t>(&xlt_current_tlb_table);
        return true;
    }
    return false;
}

void map_soft_tlb_page(JitTlbState &st, unsigned mmu_mode, uint64_t va_page, uint8_t *host_page)
{
    const uint32_t idx = static_cast<uint32_t>((va_page >> 12) & kSoftTlbMask);
    const unsigned t = mmu_mode - 1u;
    const bool hi = (va_page >> 55) & 1u;
    const uint64_t ep = (mmu_mode == 3u)
                            ? (hi ? st.tlb_epoch_el0_hi : st.tlb_epoch_el0)
                            : (hi ? st.tlb_epoch_hi : st.tlb_epoch);
    const uint64_t asid = hi ? st.asid_shift_hi : st.asid_shift;
    JitTlbEntry &e = st.tables[t][idx];
    e.tag_r = va_page;
    e.tag_w = va_page;
    e.addend = reinterpret_cast<int64_t>(host_page) - static_cast<int64_t>(va_page);
    e.gen = ep | asid;
}

void install_chain_slot(JitChainState &cs, uint64_t target_va, uint64_t ep, BlockFn fn,
                        void *fast_fn, uint64_t insns)
{
    const uint32_t bucket =
        static_cast<uint32_t>(((target_va >> 2) ^ (target_va >> 16)) & kChainBucketMask);
    const uint32_t flat = bucket * 2u;
    cs.slots[flat].key_va = target_va;
    cs.slots[flat].key_epoch = ep;
    CHECK(fast_fn == nullptr || (reinterpret_cast<uintptr_t>(fast_fn) & 1ULL) == 0ULL);
    cs.slots[flat].fn = fast_fn != nullptr ? encode_chain_fast_fn(fast_fn) : fn;
    cs.slots[flat].insns = insns;
}

/* Compile a PIC block with ZERO per-vCPU pointers (tlb_state/tlb_table/chain_state all nullptr). */
bool compile_pic_block(const std::vector<uint32_t> &insns, uint64_t entry_va, uint64_t pa_page,
                       unsigned mmu_mode, bool has_chain, DirectJitResult *out)
{
    std::vector<uint8_t> code_page(4096, 0);
    const size_t off = static_cast<size_t>(entry_va & 0xfffu);
    std::memcpy(code_page.data() + off, insns.data(), insns.size() * 4u);

    DirectJitParams dp;
    dp.entry_pc = entry_va;
    dp.ram = code_page.data();
    dp.ram_base = pa_page;
    dp.ram_size = code_page.size();
    dp.mmu_on = true;
    dp.soft_tlb = true;
    dp.pic_mode = true;
    dp.has_chain = has_chain;
    dp.pa_page = pa_page;
    dp.mmu_mode = mmu_mode;
    dp.tlb_state = nullptr;
    dp.tlb_table = nullptr;
    dp.chain_state = nullptr;
    dp.resolve_symbol = resolve_test_sym;

    std::string err;
    const bool ok = direct_jit_compile(dp, out, &err);
    if (!ok) {
        std::fprintf(stderr, "direct_jit_compile failed (mode=%u): %s\n", mmu_mode, err.c_str());
    }
    return ok;
}

void test_mode_isolation_and_chaining(unsigned mmu_mode)
{
    constexpr uint64_t kCodePage1 = 0x10000000ULL;
    constexpr uint64_t kCodePage2 = 0x10001000ULL;
    constexpr uint64_t kDataVaLo = 0x20000000ULL;
    constexpr uint64_t kDataVaHi = 0xfffffe0020001000ULL;
    constexpr uint64_t kRetPc = 0x30000000ULL;

    /* Block 1 (at kCodePage1):
     *   sub sp, sp, #16
     *   ldr x1, [x2, #0]       ; low VA load (uses R12 epoch_lo)
     *   ldr x3, [x4, #0]       ; high VA load (uses R13 epoch_hi)
     *   add x0, x1, x3
     *   str x0, [x2, #8]       ; store back to per-vCPU host page
     *   b   kCodePage2         ; cross-page branch -> chains through per-vCPU JitChainState!
     */
    std::vector<uint32_t> blk1 = {
        enc_sub_imm(31, 31, 16),
        enc_ldr_uoff64(1, 2, 0),
        enc_ldr_uoff64(3, 4, 0),
        enc_add_reg(0, 1, 3),
        enc_str_uoff64(0, 2, 8),
        enc_b(static_cast<int32_t>(kCodePage2 - (kCodePage1 + 20))),
    };
    /* Block 2A (vCPU A target at kCodePage2): add x0, x0, #0x100; add sp, sp, #8; ret */
    std::vector<uint32_t> blk2a = {
        enc_add_imm(0, 0, 0x100),
        enc_add_imm(31, 31, 8),
        enc_ret(),
    };
    /* Block 2B (vCPU B target at kCodePage2): add x0, x0, #0x200; add sp, sp, #4; ret */
    std::vector<uint32_t> blk2b = {
        enc_add_imm(0, 0, 0x200),
        enc_add_imm(31, 31, 4),
        enc_ret(),
    };

    DirectJitResult r1{}, r2a{}, r2b{};
    CHECK(compile_pic_block(blk1, kCodePage1, 0x40000000ULL, mmu_mode, true, &r1));
    CHECK(compile_pic_block(blk2a, kCodePage2, 0x40001000ULL, mmu_mode, true, &r2a));
    CHECK(compile_pic_block(blk2b, kCodePage2, 0x40002000ULL, mmu_mode, true, &r2b));
    CHECK(r1.pic_code != nullptr && r1.fast_code != nullptr && r1.code != nullptr);
    CHECK(r2a.pic_code != nullptr && r2a.fast_code != nullptr);
    CHECK(r2b.pic_code != nullptr && r2b.fast_code != nullptr);

    auto tlb_a = std::make_unique<JitTlbState>();
    auto tlb_b = std::make_unique<JitTlbState>();
    auto cs_a = std::make_unique<JitChainState>();
    auto cs_b = std::make_unique<JitChainState>();

    /* Deliberately distinct epochs, ASIDs, active_sp_slot, and chain_state per vCPU. */
    tlb_a->tlb_epoch = 0x11;
    tlb_a->tlb_epoch_hi = 0x21;
    tlb_a->tlb_epoch_el0 = 0x31;
    tlb_a->tlb_epoch_el0_hi = 0x41;
    tlb_a->asid_shift = 1ULL << 52;
    tlb_a->asid_shift_hi = 2ULL << 52;

    tlb_b->tlb_epoch = 0x51;
    tlb_b->tlb_epoch_hi = 0x61;
    tlb_b->tlb_epoch_el0 = 0x71;
    tlb_b->tlb_epoch_el0_hi = 0x81;
    tlb_b->asid_shift = 3ULL << 52;
    tlb_b->asid_shift_hi = 4ULL << 52;

    uint64_t sp_mirror_a = 0, sp_mirror_b = 0;
    tlb_a->active_sp_slot = &sp_mirror_a;
    tlb_b->active_sp_slot = &sp_mirror_b;
    tlb_a->chain_state = cs_a.get();
    tlb_b->chain_state = cs_b.get();

    std::vector<uint8_t> lo_a(4096, 0), hi_a(4096, 0);
    std::vector<uint8_t> lo_b(4096, 0), hi_b(4096, 0);
    const uint64_t val_lo_a = 1000, val_hi_a = 234;
    const uint64_t val_lo_b = 50000, val_hi_b = 6789;
    std::memcpy(lo_a.data(), &val_lo_a, 8);
    std::memcpy(hi_a.data(), &val_hi_a, 8);
    std::memcpy(lo_b.data(), &val_lo_b, 8);
    std::memcpy(hi_b.data(), &val_hi_b, 8);

    map_soft_tlb_page(*tlb_a, mmu_mode, kDataVaLo, lo_a.data());
    map_soft_tlb_page(*tlb_a, mmu_mode, kDataVaHi, hi_a.data());
    map_soft_tlb_page(*tlb_b, mmu_mode, kDataVaLo, lo_b.data());
    map_soft_tlb_page(*tlb_b, mmu_mode, kDataVaHi, hi_b.data());

    cs_a->active_epoch_mode = 0xaaa1;
    cs_a->budget = 10;
    install_chain_slot(*cs_a, kCodePage2, 0xaaa1, reinterpret_cast<BlockFn>(r2a.code),
                       r2a.fast_code, r2a.instruction_count);

    cs_b->active_epoch_mode = 0xbbb2;
    cs_b->budget = 10;
    install_chain_slot(*cs_b, kCodePage2, 0xbbb2, reinterpret_cast<BlockFn>(r2b.code),
                       r2b.fast_code, r2b.instruction_count);

    CpuRegs regs_a{}, regs_b{};
    regs_a.sp = 0x1000;
    regs_a.x[2] = kDataVaLo;
    regs_a.x[4] = kDataVaHi;
    regs_a.x[30] = kRetPc;

    regs_b.sp = 0x2000;
    regs_b.x[2] = kDataVaLo;
    regs_b.x[4] = kDataVaHi;
    regs_b.x[30] = kRetPc + 4;

    auto fn = reinterpret_cast<DirectPicFn>(r1.pic_code);
    const uint64_t next_a = fn(&regs_a, &tlb_a->tables[mmu_mode - 1u][0]);
    const uint64_t next_b = fn(&regs_b, &tlb_b->tables[mmu_mode - 1u][0]);

    CHECK(next_a == kRetPc);
    CHECK(next_b == kRetPc + 4);
    CHECK(regs_a.x[0] == (val_lo_a + val_hi_a + 0x100));
    CHECK(regs_b.x[0] == (val_lo_b + val_hi_b + 0x200));
    CHECK(regs_a.sp == 0x1000 - 16 + 8);
    CHECK(regs_b.sp == 0x2000 - 16 + 4);
    CHECK(sp_mirror_a == regs_a.sp);
    CHECK(sp_mirror_b == regs_b.sp);
    CHECK(cs_a->budget == 9);
    CHECK(cs_b->budget == 9);
    CHECK(cs_a->chained_insns == r2a.instruction_count);
    CHECK(cs_b->chained_insns == r2b.instruction_count);

    uint64_t stored_a = 0, stored_b = 0;
    std::memcpy(&stored_a, lo_a.data() + 8, 8);
    std::memcpy(&stored_b, lo_b.data() + 8, 8);
    CHECK(stored_a == val_lo_a + val_hi_a);
    CHECK(stored_b == val_lo_b + val_hi_b);

    /* Concurrent 2-thread stress using the exact same shared PIC code r1/r2a/r2b. */
    std::atomic<int> thread_errs{0};
    auto worker = [&](JitTlbState *tlb, JitChainState *cs, uint64_t *sp_mirror,
                      uint8_t *lo_pg, uint64_t base_lo, uint64_t base_hi, uint64_t add_k,
                      uint64_t sp_delta, uint64_t ret_pc) {
        for (uint64_t i = 0; i < 50000; ++i) {
            const uint64_t vlo = base_lo + i;
            std::memcpy(lo_pg, &vlo, 8);
            cs->budget = 4;
            cs->chained_insns = 0;
            CpuRegs r{};
            r.sp = 0x8000 + i * 16;
            r.x[2] = kDataVaLo;
            r.x[4] = kDataVaHi;
            r.x[30] = ret_pc;
            const uint64_t nxt = fn(&r, &tlb->tables[mmu_mode - 1u][0]);
            uint64_t stv = 0;
            std::memcpy(&stv, lo_pg + 8, 8);
            if (nxt != ret_pc || r.x[0] != vlo + base_hi + add_k ||
                stv != vlo + base_hi || r.sp != 0x8000 + i * 16 - 16 + sp_delta ||
                *sp_mirror != r.sp || cs->budget != 3) {
                thread_errs.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
    };
    std::thread ta(worker, tlb_a.get(), cs_a.get(), &sp_mirror_a, lo_a.data(),
                   10000ULL, val_hi_a, 0x100ULL, 8ULL, kRetPc);
    std::thread tb(worker, tlb_b.get(), cs_b.get(), &sp_mirror_b, lo_b.data(),
                   900000ULL, val_hi_b, 0x200ULL, 4ULL, kRetPc + 8);
    ta.join();
    tb.join();
    CHECK(thread_errs.load() == 0);
}

void test_shared_cache_concurrency()
{
    SharedDirectCodeCache cache;
    constexpr int kThreads = 4;
    constexpr int kKeys = 2000;
    std::atomic<int> errs{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < kKeys; ++i) {
                SharedDirectKey k{};
                k.va = 0x10000000ULL + static_cast<uint64_t>(i) * 4ULL;
                k.pa = 0x40000000ULL + static_cast<uint64_t>(i) * 4ULL;
                k.code_fp = 0xdeadbeef0000ULL ^ static_cast<uint64_t>(i);
                k.page_hash = 0xcafebabe0000ULL ^ static_cast<uint64_t>(i >> 4);
                k.mmu_mode = static_cast<uint8_t>((i % 3) + 1);
                k.flags = 1;

                SharedDirectEntry cand{};
                cand.fn = reinterpret_cast<BlockFn>(static_cast<uintptr_t>(0x1000 + t * 0x10000 + i));
                cand.pic_fn = reinterpret_cast<void *>(static_cast<uintptr_t>(0x2000 + t * 0x10000 + i));
                cand.fast_fn = reinterpret_cast<void *>(static_cast<uintptr_t>(0x3000 + t * 0x10000 + i));
                cand.insns = static_cast<uint64_t>(i + 1);
                cand.page_splits = 0;

                const SharedDirectEntry win = cache.insert_or_get(k, cand);
                SharedDirectEntry got{};
                if (!cache.lookup(k, &got) || got.fn != win.fn || got.pic_fn != win.pic_fn ||
                    got.fast_fn != win.fast_fn || got.insns != static_cast<uint64_t>(i + 1)) {
                    errs.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
        });
    }
    for (auto &th : threads) th.join();
    CHECK(errs.load() == 0);
    CHECK(cache.size() == kKeys);
    cache.clear();
    CHECK(cache.size() == 0);
}

} // namespace

int main()
{
    for (unsigned mode = 1; mode <= 3; ++mode) {
        test_mode_isolation_and_chaining(mode);
    }
    test_shared_cache_concurrency();
    std::printf("p2_shared_direct_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
