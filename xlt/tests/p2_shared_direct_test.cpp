// SPDX-License-Identifier: MIT
/*
 * p2_shared_direct_test.cpp — B1 unit & concurrency tests for position-independent (PIC)
 * direct_jit code executed across two completely independent vCPU contexts (JitTlbState,
 * JitChainState, CpuRegs, active_sp_slot, and host backing pages) with zero crosstalk.
 */
#include "direct_jit.h"
#include "libxlt.h"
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
    if (r1.cold_size > 0) {
        /* WP-D1: hot body lives in low 512 MiB, cold stubs/adapters in high 512 MiB (< 1 GiB apart). */
        const uintptr_t hot_p = reinterpret_cast<uintptr_t>(r1.fast_code);
        const uintptr_t cold_p = reinterpret_cast<uintptr_t>(r1.pic_code);
        CHECK(cold_p > hot_p);
        CHECK((cold_p - hot_p) < (1536ULL << 20));
        /* Pure ALU+RET block r2a must be tiny (zero prologue/exit/chain stubs in hot arena). */
        CHECK(r2a.size < 96u);
        /* Compare against legacy single-buffer size: hot body must be < 50% of legacy. */
        setenv("XLT_HOT_COLD_SPLIT", "0", 1);
        DirectJitResult r1_legacy{};
        CHECK(compile_pic_block(blk1, kCodePage1, 0x40000000ULL, mmu_mode, true, &r1_legacy));
        unsetenv("XLT_HOT_COLD_SPLIT");
        if (mmu_mode == 1u) {
            std::printf("  WP-D1 size (mode=1): r1 hot=%zuB cold=%zuB vs legacy=%zuB (%.1f%%); r2a hot=%zuB\n",
                        r1.size, r1.cold_size, r1_legacy.size,
                        100.0 * static_cast<double>(r1.size) / static_cast<double>(r1_legacy.size),
                        r2a.size);
        }
        CHECK(r1.size * 2u < r1_legacy.size);
    }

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

uint32_t enc_movz_t(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_movk_t(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xf2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_msr_t(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5100000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
uint32_t enc_mrs_t(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5300000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
uint32_t enc_bl_t(int32_t byte_off)
{
    return 0x94000000u | (static_cast<uint32_t>(byte_off >> 2) & 0x03ffffffu);
}
uint32_t enc_subs_imm_t(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0xf1000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_cbnz_t(uint32_t rt, int32_t byte_off)
{
    return 0xb5000000u | ((static_cast<uint32_t>(byte_off >> 2) & 0x7ffffu) << 5) | (rt & 31u);
}
void emit_mov64_t(std::vector<uint32_t> &c, uint32_t rd, uint64_t val)
{
    c.push_back(enc_movz_t(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu)
        c.push_back(enc_movk_t(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu)
        c.push_back(enc_movk_t(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu)
        c.push_back(enc_movk_t(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}

uint64_t d0_dummy_read(void *, uint64_t, unsigned) { return 0; }
void d0_dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void d0_semihost(void *, CpuRegs *regs)
{
    regs->halted = 1;
    regs->exit_code = regs->x[2];
}
[[noreturn]] void d0_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "D0 TEST FATAL (%d): %s\n", code, msg);
    std::exit(code != 0 ? code : 70);
}

/* WP-D0: verify that SharedDirectCodeCache::lookup() runs BEFORE tier0_hits (jit_threshold),
 * so secondary vCPUs execute blocks already compiled by vCPU 0 natively on their very first
 * visit (tier0_blocks == 0 && shared_direct_hits >= 1), both sequentially and concurrently. */
void test_shared_before_tier0()
{
    constexpr uint64_t kBase = 0x40000000ULL;
    constexpr uint64_t kSize = 4ULL << 20;
    constexpr uint64_t kEntryAddr = kBase + 0x1000ULL;
    constexpr uint64_t kLoopAddr = kBase + 0x2000ULL;
    constexpr uint64_t kFuncAddr = kBase + 0x3000ULL;
    constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
    constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
    constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
    constexpr uint64_t kStackTop = kBase + 0x30000ULL;

    std::vector<uint8_t> ram(kSize, 0);
    auto write_u64 = [&](uint64_t addr, uint64_t v) {
        std::memcpy(ram.data() + (addr - kBase), &v, 8);
    };
    auto write_code = [&](uint64_t addr, const std::vector<uint32_t> &insns) {
        for (size_t i = 0; i < insns.size(); ++i) {
            uint32_t w = insns[i];
            std::memcpy(ram.data() + (addr - kBase) + i * 4, &w, 4);
        }
    };

    /* 39-bit identity page tables covering 0x40000000..0x401fffff. */
    write_u64(kL1Addr + 1 * 8, kL2Addr | 3ULL);
    write_u64(kL2Addr + 0 * 8, kL3Addr | 3ULL);
    for (uint64_t i = 0; i < 512; ++i) {
        uint64_t pa = kBase + i * 0x1000ULL;
        write_u64(kL3Addr + i * 8, pa | (1ULL << 10) | (3ULL << 8) | 3ULL);
    }

    /* Phase A (kEntryAddr): enable MMU, ISB, then halt so Phase B starts cleanly at kLoopAddr
     * with MMU already active and zero one-shot ISB/HLT instructions in the measured window. */
    std::vector<uint32_t> entry;
    emit_mov64_t(entry, 20, 0x00000000000000ffULL);
    entry.push_back(enc_msr_t(1, 0, 10, 2, 0, 20)); /* MAIR_EL1 */
    emit_mov64_t(entry, 20, 25ULL);                 /* T0SZ=25, TG0=4K */
    entry.push_back(enc_msr_t(1, 0, 2, 0, 2, 20));  /* TCR_EL1 */
    emit_mov64_t(entry, 20, kL1Addr);
    entry.push_back(enc_msr_t(1, 0, 2, 0, 0, 20));  /* TTBR0_EL1 */
    entry.push_back(0xd5033f9fu);                   /* DSB SY */
    entry.push_back(0xd5033fdfu);                   /* ISB */
    entry.push_back(enc_mrs_t(1, 0, 1, 0, 0, 20));  /* MRS x20, SCTLR_EL1 */
    emit_mov64_t(entry, 21, 1ULL);
    entry.push_back(0xaa150294u);                   /* ORR x20, x20, x21 */
    entry.push_back(enc_msr_t(1, 0, 1, 0, 0, 20));  /* SCTLR_EL1.M = 1 */
    entry.push_back(0xd5033fdfu);                   /* ISB */
    entry.push_back(0xd45e0000u);                   /* hlt #0xf000 */
    write_code(kEntryAddr, entry);

    /* Phase B (kLoopAddr): call kFuncAddr, decrement x1, loop forever (all pure direct_jit). */
    std::vector<uint32_t> loop = {
        enc_bl_t(static_cast<int32_t>(kFuncAddr - kLoopAddr)),
        enc_subs_imm_t(1, 1, 1),
        enc_cbnz_t(1, -8),
        enc_b(-12),
    };
    write_code(kLoopAddr, loop);

    /* Func at kFuncAddr: add x2, x2, #7; ret */
    std::vector<uint32_t> func = {
        enc_add_imm(2, 2, 7),
        enc_ret(),
    };
    write_code(kFuncAddr, func);

    HostOps ops{};
    ops.ram = ram.data();
    ops.ram_base = kBase;
    ops.ram_size = kSize;
    ops.read_mem = d0_dummy_read;
    ops.write_mem = d0_dummy_write;
    ops.semihost = d0_semihost;
    ops.fatal = d0_fatal;

    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_DIRECT_JIT", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "4", 1);
    setenv("XLT_CACHE", "off", 1);
    SharedDirectCodeCache::global().clear();

    auto enable_mmu_phase = [&](LibXlt &lib, CpuRegs &r, std::string &err) -> bool {
        r.pc = kEntryAddr;
        r.sp = kStackTop;
        if (lib.add_vcpu(&r) != 0)
            return false;
        int reason = -1;
        if (lib.run_vcpu(0, 1000, &reason, &err) != 0 || reason != kSliceHalted)
            return false;
        r.halted = 0;
        r.pc = kLoopAddr;
        return true;
    };

    /* Step 1: vCPU 0 runs enough instructions (>= threshold 4 iterations) to compile kLoopAddr,
     * kFuncAddr, and the post-call tail into SharedDirectCodeCache::global(). */
    {
        setenv("XLT_SHARED_BEFORE_TIER0", "1", 1);
        LibXlt lib0(ops);
        std::string err;
        CHECK(lib0.init(&err));
        CpuRegs r0{};
        CHECK(enable_mmu_phase(lib0, r0, err));
        const uint64_t t0_before = lib0.cache_stats().tier0_blocks;
        r0.x[1] = 1000;
        r0.x[2] = 0;
        int reason = -1;
        CHECK(lib0.run_vcpu(0, 400, &reason, &err) == 0);
        CHECK(reason == kSliceBudget);
        CHECK(r0.x[2] > 42);
        CHECK(lib0.cache_stats().tier0_blocks - t0_before >= 6);
        CHECK(SharedDirectCodeCache::global().size() >= 2);
    }

    /* Step 2: vCPU 1 runs with XLT_SHARED_BEFORE_TIER0=1.
     * Every Phase B block is already in SharedDirectCodeCache, so Phase B tier0_blocks MUST be 0! */
    {
        setenv("XLT_SHARED_BEFORE_TIER0", "1", 1);
        LibXlt lib1(ops);
        std::string err;
        CHECK(lib1.init(&err));
        CpuRegs r1{};
        CHECK(enable_mmu_phase(lib1, r1, err));
        const uint64_t t0_before = lib1.cache_stats().tier0_blocks;
        const uint64_t sh_before = lib1.cache_stats().shared_direct_hits;
        r1.x[1] = 1000;
        r1.x[2] = 0;
        int reason = -1;
        CHECK(lib1.run_vcpu(0, 40, &reason, &err) == 0);
        CHECK(reason == kSliceBudget);
        CHECK(r1.x[2] >= 7);
        CHECK(lib1.cache_stats().tier0_blocks - t0_before == 0);
        CHECK(lib1.cache_stats().shared_direct_hits - sh_before >= 2);
    }

    /* Step 3: vCPU 2 with XLT_SHARED_BEFORE_TIER0=0 (old behaviour) must fall into tier0
     * instead of hitting SharedDirectCodeCache on first visit. */
    {
        setenv("XLT_SHARED_BEFORE_TIER0", "0", 1);
        LibXlt lib2(ops);
        std::string err;
        CHECK(lib2.init(&err));
        CpuRegs r2{};
        CHECK(enable_mmu_phase(lib2, r2, err));
        const uint64_t t0_before = lib2.cache_stats().tier0_blocks;
        const uint64_t sh_before = lib2.cache_stats().shared_direct_hits;
        r2.x[1] = 1000;
        r2.x[2] = 0;
        int reason = -1;
        CHECK(lib2.run_vcpu(0, 12, &reason, &err) == 0);
        CHECK(reason == kSliceBudget);
        CHECK(r2.x[2] >= 7);
        CHECK(lib2.cache_stats().tier0_blocks - t0_before >= 3);
        CHECK(lib2.cache_stats().shared_direct_hits - sh_before == 0);
    }

    /* Step 4: 4 concurrent secondary vCPUs all hit SharedDirectCodeCache with 0 Phase B tier0. */
    setenv("XLT_SHARED_BEFORE_TIER0", "1", 1);
    std::atomic<int> conc_errs{0};
    std::vector<std::thread> ths;
    for (int t = 0; t < 4; ++t) {
        ths.emplace_back([&, t]() {
            LibXlt lib(ops);
            std::string err;
            if (!lib.init(&err)) {
                conc_errs.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            CpuRegs r{};
            r.sp = kStackTop - static_cast<uint64_t>(t) * 0x100ULL;
            if (!enable_mmu_phase(lib, r, err)) {
                conc_errs.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            const uint64_t t0_before = lib.cache_stats().tier0_blocks;
            const uint64_t sh_before = lib.cache_stats().shared_direct_hits;
            r.x[1] = 1000;
            r.x[2] = static_cast<uint64_t>(t * 100);
            int reason = -1;
            if (lib.run_vcpu(0, 50, &reason, &err) != 0 || reason != kSliceBudget ||
                r.x[2] < static_cast<uint64_t>(t * 100 + 7) ||
                lib.cache_stats().tier0_blocks - t0_before != 0 ||
                lib.cache_stats().shared_direct_hits - sh_before < 2) {
                conc_errs.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto &th : ths) th.join();
    CHECK(conc_errs.load() == 0);

    SharedDirectCodeCache::global().clear();
    unsetenv("XLT_SHARED_BEFORE_TIER0");
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_JIT_MMU");
}

/* WP-D2: test CompactL1Slot (32B) with XLT_L1_SETS_BITS (10/12/13), code_fp32 SMC detection,
 * and XLT_L2_SKIP_SHARED=1 with IC IVAU invalidation. */
void test_compact_l1_smc_and_sets()
{
    constexpr uint64_t kBase = 0x40000000ULL;
    constexpr uint64_t kSize = 4ULL << 20;
    constexpr uint64_t kEntryAddr = kBase + 0x1000ULL;
    constexpr uint64_t kFuncAddr = kBase + 0x2000ULL;
    constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
    constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
    constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
    constexpr uint64_t kStackTop = kBase + 0x30000ULL;

    std::vector<uint8_t> ram(kSize, 0);
    auto write_u64 = [&](uint64_t addr, uint64_t v) {
        std::memcpy(ram.data() + (addr - kBase), &v, 8);
    };
    auto write_code = [&](uint64_t addr, const std::vector<uint32_t> &insns) {
        for (size_t i = 0; i < insns.size(); ++i) {
            uint32_t w = insns[i];
            std::memcpy(ram.data() + (addr - kBase) + i * 4, &w, 4);
        }
    };
    write_u64(kL1Addr + 1 * 8, kL2Addr | 3ULL);
    write_u64(kL2Addr + 0 * 8, kL3Addr | 3ULL);
    for (uint64_t i = 0; i < 512; ++i) {
        uint64_t pa = kBase + i * 0x1000ULL;
        write_u64(kL3Addr + i * 8, pa | (1ULL << 10) | (3ULL << 8) | 3ULL);
    }
    std::vector<uint32_t> entry;
    emit_mov64_t(entry, 20, 0x00000000000000ffULL);
    entry.push_back(enc_msr_t(1, 0, 10, 2, 0, 20));
    emit_mov64_t(entry, 20, 25ULL);
    entry.push_back(enc_msr_t(1, 0, 2, 0, 2, 20));
    emit_mov64_t(entry, 20, kL1Addr);
    entry.push_back(enc_msr_t(1, 0, 2, 0, 0, 20));
    entry.push_back(0xd5033f9fu);
    entry.push_back(0xd5033fdfu);
    entry.push_back(enc_mrs_t(1, 0, 1, 0, 0, 20));
    emit_mov64_t(entry, 21, 1ULL);
    entry.push_back(0xaa150294u);
    entry.push_back(enc_msr_t(1, 0, 1, 0, 0, 20));
    entry.push_back(0xd5033fdfu);
    entry.push_back(0xd45e0000u);
    write_code(kEntryAddr, entry);

    HostOps ops{};
    ops.ram = ram.data();
    ops.ram_base = kBase;
    ops.ram_size = kSize;
    ops.read_mem = d0_dummy_read;
    ops.write_mem = d0_dummy_write;
    ops.semihost = d0_semihost;
    ops.fatal = d0_fatal;

    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_DIRECT_JIT", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    setenv("XLT_CACHE", "off", 1);
    for (const char *bits : {"10", "12", "13"}) {
        setenv("XLT_L1_SETS_BITS", bits, 1);
        setenv("XLT_L2_SKIP_SHARED", std::strcmp(bits, "12") == 0 ? "1" : "0", 1);
        SharedDirectCodeCache::global().clear();
        write_code(kFuncAddr, {enc_add_imm(2, 2, 3), 0xd45e0000u});

        LibXlt lib(ops);
        std::string err;
        CHECK(lib.init(&err));
        CpuRegs r{};
        r.pc = kEntryAddr;
        r.sp = kStackTop;
        CHECK(lib.add_vcpu(&r) == 0);
        int reason = -1;
        CHECK(lib.run_vcpu(0, 1000, &reason, &err) == 0 && reason == kSliceHalted);

        /* Run kFuncAddr twice: first compiles into CompactL1Slot, second hits L1! */
        r.x[2] = 0;
        for (int i = 0; i < 2; ++i) {
            r.halted = 0;
            r.pc = kFuncAddr;
            CHECK(lib.run_vcpu(0, 1000, &reason, &err) == 0 && reason == kSliceHalted);
        }
        CHECK(r.x[2] == 6);
        CHECK(lib.cache_stats().l1_hits >= 1);

        /* Overwrite kFuncAddr in guest RAM (SMC): code_fp32 must detect change immediately! */
        write_code(kFuncAddr, {enc_add_imm(2, 2, 100), 0xd45e0000u});
        r.halted = 0;
        r.pc = kFuncAddr;
        CHECK(lib.run_vcpu(0, 1000, &reason, &err) == 0 && reason == kSliceHalted);
        CHECK(r.x[2] == 106);
    }
    SharedDirectCodeCache::global().clear();
    unsetenv("XLT_L1_SETS_BITS");
    unsetenv("XLT_L2_SKIP_SHARED");
    unsetenv("XLT_JIT_THRESHOLD");
    unsetenv("XLT_JIT_MMU");
}

} // namespace

int main()
{
    for (unsigned mode = 1; mode <= 3; ++mode) {
        test_mode_isolation_and_chaining(mode);
    }
    test_shared_cache_concurrency();
    test_shared_before_tier0();
    test_compact_l1_smc_and_sets();
    std::printf("p2_shared_direct_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
