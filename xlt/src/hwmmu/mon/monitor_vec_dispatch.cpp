// SPDX-License-Identifier: MIT
// Ring-0 (KVM guest) vector helper dispatch for hw_mmu direct_jit INT80 SYS_VEC.
#include "hwmmu_abi.h"
#include "vec.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace {
struct MonVecReg { uint64_t lo, hi; };
struct MonCpuRegs {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint32_t nzcv;
    uint32_t halted;
    uint64_t exit_code;
    MonVecReg v[32];
};
static_assert(sizeof(MonCpuRegs) == 792, "CpuRegs layout");
static_assert(offsetof(MonCpuRegs, v) == 280, "VecReg offset");
}

static inline uint64_t mon_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

extern "C" void hwmmu_vec_dispatch(uint64_t *s, uint64_t *cpuregs_raw, uint8_t *membuf)
{
    const uint64_t vec_t0 = mon_rdtsc();
    const uint32_t fam = (uint32_t)s[HWMMU_VF_FAMILY];
    KvmVcpuCtrl *c = reinterpret_cast<KvmVcpuCtrl *>(
        reinterpret_cast<uint8_t *>(cpuregs_raw) + HWMMU_OFF_CTRL);
    c->stat_vec_calls++;
    c->stat_vec_family[fam & 31u]++;
    const int op = (int)s[HWMMU_VF_OP];
    const unsigned eb = (unsigned)s[HWMMU_VF_EB];
    const unsigned lanes = (unsigned)s[HWMMU_VF_LANES];
    const unsigned elem = (unsigned)s[HWMMU_VF_ELEM];
    const unsigned flags = (unsigned)s[HWMMU_VF_FLAGS];
    uint64_t alo = s[HWMMU_VF_ALO], ahi = s[HWMMU_VF_AHI];
    uint64_t blo = s[HWMMU_VF_BLO], bhi = s[HWMMU_VF_BHI];
    uint64_t dlo = s[HWMMU_VF_OLDLO], dhi = s[HWMMU_VF_OLDHI];
    const uint64_t x0 = s[HWMMU_VF_X0], x1 = s[HWMMU_VF_X1];
    MonCpuRegs *cr = reinterpret_cast<MonCpuRegs *>(cpuregs_raw);

    switch (fam) {
    case HWMMU_VEC_REDUCE:
        xlt_vec_reduce(op, eb, lanes, alo, ahi, &dlo, &dhi);
        break;
    case HWMMU_VEC_CMP: {
        const int zero = (flags & 1u) ? 1 : 0;
        const uint64_t b_lo = zero ? 0 : blo, b_hi = zero ? 0 : bhi;
        xlt_vec_cmp(op, &dlo, &dhi, alo, ahi, b_lo, b_hi, eb, zero);
        break;
    }
    case HWMMU_VEC_ARITH: {
        if (flags & 1u) {
            if (eb == 4u) { alo &= 0xffffffffULL; blo &= 0xffffffffULL; }
            ahi = 0; bhi = 0;
        }
        xlt_vec_arith(op, &dlo, &dhi, alo, ahi, blo, bhi, eb);
        if ((flags & 1u) && eb == 4u) dlo &= 0xffffffffULL;
        break;
    }
    case HWMMU_VEC_UNARY:
        xlt_vec_unary(op, &dlo, &dhi, alo, ahi, eb);
        break;
    case HWMMU_VEC_MINMAX:
        if (flags & 1u) xlt_vec_minmaxp(op, eb, lanes, alo, ahi, blo, bhi, &dlo, &dhi);
        else xlt_vec_minmax(op, eb, lanes, alo, ahi, blo, bhi, &dlo, &dhi);
        break;
    case HWMMU_VEC_SHIFT_IMM:
        xlt_vec_shift_imm(op, &dlo, &dhi, alo, ahi, dlo, dhi, eb, lanes, elem, flags, (unsigned)x0);
        break;
    case HWMMU_VEC_SHIFT_REG:
        xlt_vec_shift_reg(op, &dlo, &dhi, alo, ahi, blo, bhi, eb, lanes);
        break;
    case HWMMU_VEC_SAT:
        xlt_vec_sat(op, &dlo, &dhi, alo, ahi, blo, bhi, eb, lanes);
        break;
    case HWMMU_VEC_MUL:
        xlt_vec_mul(op, &dlo, &dhi, alo, ahi, blo, bhi, dlo, dhi, eb, lanes, (int)(int32_t)elem);
        break;
    case HWMMU_VEC_MUL_WIDE:
        xlt_vec_mul_wide(op, &dlo, &dhi, alo, ahi, blo, bhi, dlo, dhi, eb, lanes, elem, flags,
                         (unsigned)x0, (int)(int32_t)x1);
        break;
    case HWMMU_VEC_WIDE_ADDSUB:
        xlt_vec_wide_addsub(op, &dlo, &dhi, alo, ahi, blo, bhi, eb, lanes, elem, flags, (unsigned)x0);
        break;
    case HWMMU_VEC_WIDEN_SHIFT:
        xlt_vec_widen_shift(op, &dlo, &dhi, alo, ahi, eb, lanes, elem, flags, (unsigned)x0, (unsigned)x1);
        break;
    case HWMMU_VEC_NARROW:
        xlt_vec_narrow(op, &dlo, &dhi, alo, ahi, dlo, dhi, eb, lanes, elem, flags);
        break;
    case HWMMU_VEC_ADDHN:
        xlt_vec_addhn(op, &dlo, &dhi, alo, ahi, blo, bhi, dlo, dhi, eb, lanes, elem, flags);
        break;
    case HWMMU_VEC_TBL:
        xlt_vec_tbl(op, eb, lanes, alo, ahi, dlo, dhi,
                    s[HWMMU_VF_X0], s[HWMMU_VF_X1], s[HWMMU_VF_X2], s[HWMMU_VF_X3],
                    s[HWMMU_VF_X4], s[HWMMU_VF_X5], s[HWMMU_VF_X6], s[HWMMU_VF_X7], &dlo, &dhi);
        break;
    case HWMMU_VEC_ZIP:
        xlt_vec_zip(op, eb, lanes, alo, ahi, blo, bhi, &dlo, &dhi);
        break;
    case HWMMU_VEC_REV:
        xlt_vec_rev(op, eb, lanes, alo, ahi, &dlo, &dhi);
        break;
    case HWMMU_VEC_CNT_RBIT:
        if (op == 0) xlt_vec_cnt(eb, alo, ahi, &dlo, &dhi);
        else xlt_vec_rbit(eb, alo, ahi, &dlo, &dhi);
        break;
    case HWMMU_VEC_ADALP:
        xlt_vec_adalp(op, eb, lanes, alo, ahi, dlo, dhi, &dlo, &dhi);
        break;
    case HWMMU_VEC_ABD:
        xlt_vec_abd(op, eb, lanes, alo, ahi, blo, bhi, dlo, dhi, &dlo, &dhi);
        break;
    case HWMMU_VEC_ADDP:
        if (flags & 1u) xlt_vec_addp_scalar(eb, alo, ahi, &dlo, &dhi);
        else xlt_vec_addp(eb, lanes, alo, ahi, blo, bhi, &dlo, &dhi);
        break;
    case HWMMU_VEC_CRYPTO:
        xlt_vec_crypto(op, &dlo, &dhi, alo, ahi, blo, bhi);
        break;
    case HWMMU_VEC_CRYPTO4:
        xlt_vec_crypto4(op, &dlo, &dhi, alo, ahi, blo, bhi, s[HWMMU_VF_CLO], s[HWMMU_VF_CHI]);
        break;
    case HWMMU_VEC_PMULL:
        xlt_vec_pmull(op, eb, alo, ahi, blo, bhi, &dlo, &dhi);
        break;
    case HWMMU_VEC_ORR_IMM:
        xlt_vec_orr_imm(&dlo, &dhi, alo, ahi, x0, eb, lanes, elem);
        break;
    case HWMMU_VEC_BIC_IMM:
        xlt_vec_bic_imm(&dlo, &dhi, alo, ahi, x0, eb, lanes, elem);
        break;
    case HWMMU_VEC_DUP_ELEM:
        xlt_vec_dup_elem(eb, lanes, elem, alo, ahi, &dlo, &dhi);
        break;
    case HWMMU_VEC_SQ_UNARY:
        xlt_vec_sq_unary(op, eb, lanes, alo, ahi, &dlo, &dhi);
        break;
    case HWMMU_VEC_LDSTRUCT: {
        uint8_t regs[64];
        memset(regs, 0, sizeof(regs));
        const int lane = ((uint32_t)x1 == 0xffffffffu) ? -1 : (int)(uint32_t)x1;
        const unsigned count = elem;
        if (lane >= 0) {
            for (unsigned i = 0; i < count && i < 4; i++) {
                const unsigned idx = ((uint32_t)x0 >> (8u * i)) & 0xffu;
                if (idx < 32) memcpy(regs + 16u * i, &cr->v[idx], 16);
            }
        }
        xlt_vec_ld_struct(membuf, regs, count, (unsigned)op, eb, lanes, flags & 1u, lane);
        for (unsigned i = 0; i < count && i < 4; i++) {
            const unsigned idx = ((uint32_t)x0 >> (8u * i)) & 0xffu;
            if (idx < 32) memcpy(&cr->v[idx], regs + 16u * i, 16);
        }
        c->stat_vec_tsc += mon_rdtsc() - vec_t0;
        return;
    }
    case HWMMU_VEC_STSTRUCT: {
        uint8_t regs[64];
        memset(regs, 0, sizeof(regs));
        const int lane = ((uint32_t)x1 == 0xffffffffu) ? -1 : (int)(uint32_t)x1;
        const unsigned count = elem;
        for (unsigned i = 0; i < count && i < 4; i++) {
            const unsigned idx = ((uint32_t)x0 >> (8u * i)) & 0xffu;
            if (idx < 32) memcpy(regs + 16u * i, &cr->v[idx], 16);
        }
        xlt_vec_st_struct(membuf, regs, count, (unsigned)op, eb, lanes, lane);
        c->stat_vec_tsc += mon_rdtsc() - vec_t0;
        return;
    }
    default:
        break;
    }
    s[HWMMU_VF_OUTLO] = dlo;
    s[HWMMU_VF_OUTHI] = dhi;
    c->stat_vec_tsc += mon_rdtsc() - vec_t0;
}

static inline uint64_t hwmmu_clock_ticks(KvmVcpuCtrl *c)
{
    uint32_t lo = 0, hi = 0;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    const uint64_t now = (static_cast<uint64_t>(hi) << 32) | lo;
    const uint64_t delta = now >= c->tsc_base ? now - c->tsc_base : 0u;
    uint64_t ticks = c->cntvct_base_ticks;
    if (c->tsc_per_sec != 0 && c->tsc_base != 0) {
        const uint64_t q = delta / c->tsc_per_sec;
        const uint64_t r = delta - q * c->tsc_per_sec;
        ticks += q * c->cntvct_hz + (r * c->cntvct_hz) / c->tsc_per_sec;
    }
    if (ticks < c->cntvct_last_ticks) ticks = c->cntvct_last_ticks;
    c->cntvct_last_ticks = ticks;
    return ticks;
}

extern "C" uint64_t hwmmu_cntvct_dispatch(uint64_t *ctrl_raw)
{
    KvmVcpuCtrl *c = reinterpret_cast<KvmVcpuCtrl *>(ctrl_raw);
    return hwmmu_clock_ticks(c);
}

extern "C" uint64_t hwmmu_cntv_ctl_dispatch(uint64_t *ctrl_raw)
{
    KvmVcpuCtrl *c = reinterpret_cast<KvmVcpuCtrl *>(ctrl_raw);
    const uint64_t ticks = hwmmu_clock_ticks(c);
    uint32_t ctl = static_cast<uint32_t>(c->cntv_ctl_el0);
    if ((ctl & 1u) != 0 && (ctl & 2u) == 0 && ticks >= c->cntv_cval_el0)
        ctl |= 4u;
    else
        ctl &= ~4u;
    return ctl;
}

extern "C" void hwmmu_msr_cntv_tval_dispatch(uint64_t *ctrl_raw, uint64_t val)
{
    KvmVcpuCtrl *c = reinterpret_cast<KvmVcpuCtrl *>(ctrl_raw);
    const uint64_t ticks = hwmmu_clock_ticks(c);
    const int64_t delta_ticks = static_cast<int64_t>(static_cast<int32_t>(val));
    c->cntv_cval_el0 = ticks + static_cast<uint64_t>(delta_ticks);
    c->dirty_sysreg_mask |= 64u;
}

extern "C" void hwmmu_msr_spsel_dispatch(uint64_t *cpuregs_raw, uint64_t val)
{
    MonCpuRegs *r = reinterpret_cast<MonCpuRegs *>(cpuregs_raw);
    KvmVcpuCtrl *c = reinterpret_cast<KvmVcpuCtrl *>(
        reinterpret_cast<uint8_t *>(cpuregs_raw) + HWMMU_OFF_CTRL);
    const uint32_t old_sp = c->pstate & 1u;
    const uint32_t new_sp = static_cast<uint32_t>(val) & 1u;
    {
        const bool guarded = c->cur_guarded != 0;
        /* Mirror P2 pstate_write(SPSel): always save the active SP into its bank first. */
        if (old_sp) {
            if (guarded) c->gxf_regs[10] = r->sp;
            else c->sp_el1 = r->sp;
        } else {
            c->sp_el0 = r->sp;
        }
        c->pstate = (c->pstate & ~1u) | new_sp;
        if (new_sp) {
            r->sp = guarded ? c->gxf_regs[10] : c->sp_el1;
        } else {
            r->sp = c->sp_el0;
        }
    }
    c->dirty_sysreg_mask |= 16u;
}

/* PACGA: pure xxh64_4(data, modifier, 0, 0) with the low 32 bits cleared. */
extern "C" uint64_t hwmmu_pacga_dispatch(uint64_t data, uint64_t modifier)
{
    const uint64_t P1 = 0x9E3779B185EBCA87ull;
    const uint64_t P2 = 0xC2B2AE3D27D4EB4Full;
    const uint64_t P3 = 0x165667B19E3779F9ull;
    const uint64_t P4 = 0x85EBCA77C2B2AE63ull;
    const uint64_t seed = 1ull;
    auto rol = [](uint64_t v, unsigned n) -> uint64_t { return (v << n) | (v >> (64u - n)); };
    auto rnd = [&](uint64_t acc, uint64_t input) -> uint64_t {
        return rol(acc + input * P2, 31u) * P1;
    };
    auto merge = [&](uint64_t acc, uint64_t value) -> uint64_t {
        return (acc ^ rnd(0ull, value)) * P1 + P4;
    };
    const uint64_t v1 = rnd(seed + P1 + P2, data);
    const uint64_t v2 = rnd(seed + P2, modifier);
    const uint64_t v3 = rnd(seed, 0ull);
    const uint64_t v4 = rnd(seed - P1, 0ull);
    uint64_t h = rol(v1, 1u) + rol(v2, 7u) + rol(v3, 12u) + rol(v4, 18u);
    h = merge(h, v1);
    h = merge(h, v2);
    h = merge(h, v3);
    h = merge(h, v4);
    h ^= h >> 33;
    h *= P2;
    h ^= h >> 29;
    h *= P3;
    h ^= h >> 32;
    return h & 0xffffffff00000000ull;
}

/* KVM-native IC IVAU / IALLU helpers.  IVAU queues the VA for host-side compiled-page
 * invalidation and clears matching local KVM chain/CompactL1 entries so the next dispatch
 * of that code page exits to the host and recompiles/validates from memory.  IALLU queues a
 * full invalidation and forces the chain epoch to the global-flush sentinel. */
struct HwChainEntryLayout {
    uint64_t key_va;
    uint64_t key_epoch;
    uint64_t fn;
    uint64_t insns;
};

static inline unsigned hwmmu_mon_granule_shift(const KvmVcpuCtrl *c, uint64_t va)
{
    const bool high = ((va >> 55) & 1ULL) != 0ULL;
    const unsigned tg = static_cast<unsigned>((c->tcr_el1 >> (high ? 30 : 14)) & 3u);
    if (high) {
        if (tg == 1u) return 14u;
        if (tg == 3u) return 16u;
        return 12u;
    }
    if (tg == 2u) return 14u;
    if (tg == 1u) return 16u;
    return 12u;
}

static inline bool hwmmu_mon_bloom_hit(const KvmVcpuCtrl *c, uint64_t start, uint64_t end)
{
    if (end <= start) return false;
    if (end - start > (64ULL << 12)) return true;
    const uint64_t a = start >> 12;
    const uint64_t b = (end - 1ULL) >> 12;
    for (uint64_t p = a; p <= b; ++p) {
        const uint64_t idx = p & 8191ULL;
        if ((c->code_page_bloom[idx >> 6] & (1ULL << (idx & 63ULL))) != 0ULL)
            return true;
    }
    return false;
}

static inline void hwmmu_mon_clear_code_range(const KvmVcpuCtrl *c, uint8_t *base,
                                              uint64_t start, uint64_t end)
{
    if (end <= start) return;
    if (!hwmmu_mon_bloom_hit(c, start, end)) return;
    HwChainEntryLayout *cs =
        reinterpret_cast<HwChainEntryLayout *>(base + HWMMU_OFF_CHAIN_STATE + 64u);
    HwMmuL1Slot *l1 = reinterpret_cast<HwMmuL1Slot *>(base + HWMMU_OFF_COMPACT_L1);
    const uint64_t bytes = end - start;
    if (bytes <= 16384ULL) {
        for (uint64_t va = start; va < end; va += 4ULL) {
            const uint64_t bidx = ((va >> 2) ^ (va >> 16)) & 8191ULL;
            for (unsigned w = 0; w < 2u; ++w) {
                HwChainEntryLayout &e = cs[bidx * 2u + w];
                if (e.key_va > 1u && e.key_va >= start && e.key_va < end) {
                    e.key_va = 1u;
                    e.key_epoch = 0u;
                }
            }
            for (unsigned w = 0; w < HWMMU_L1_WAYS; ++w) {
                HwMmuL1Slot &e = l1[bidx * HWMMU_L1_WAYS + w];
                if (e.key_va != 0u && e.key_va >= start && e.key_va < end) {
                    e.key_va = 0u;
                    e.key_epoch = 0u;
                    e.kvm_fast_va = 0u;
                    e.insns = 0u;
                }
            }
        }
        return;
    }
    for (unsigned i = 0; i < 16384u; ++i) {
        if (cs[i].key_va > 1u && cs[i].key_va >= start && cs[i].key_va < end) {
            cs[i].key_va = 1u;
            cs[i].key_epoch = 0u;
        }
    }
    for (unsigned i = 0; i < 8192u * HWMMU_L1_WAYS; ++i) {
        if (l1[i].key_va != 0u && l1[i].key_va >= start && l1[i].key_va < end) {
            l1[i].key_va = 0u;
            l1[i].key_epoch = 0u;
            l1[i].kvm_fast_va = 0u;
            l1[i].insns = 0u;
        }
    }
}

static inline void hwmmu_mon_poison_epoch(KvmVcpuCtrl *c, uint8_t *base)
{
    *reinterpret_cast<volatile uint64_t *>(base + HWMMU_OFF_CHAIN_STATE) =
        0x9E3779B97F4A7C15ULL;
    *reinterpret_cast<volatile uint64_t *>(base + HWMMU_OFF_CHAIN_STATE + 56u) =
        0x9E3779B97F4A7C15ULL;
    for (unsigned i = 0; i < 4u; ++i)
        c->chain_epochs[i] = 0x9E3779B97F4A7C15ULL;
}

static inline void hwmmu_mon_invpcid(uint64_t kind, uint64_t va, uint64_t asid, uint64_t ps)
{
    register uint64_t rax __asm__("rax") = static_cast<uint64_t>(HWMMU_SYS_INVPCID);
    register uint64_t rdi __asm__("rdi") = kind;
    register uint64_t rsi __asm__("rsi") = va;
    register uint64_t rdx __asm__("rdx") = asid;
    register uint64_t r8 __asm__("r8") = ps;
    __asm__ volatile("int $0x80"
                     : "+r"(rax)
                     : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r8)
                     : "rcx", "r11", "memory", "cc");
}

static inline void hwmmu_mon_invpcid_range(uint64_t base, uint64_t end, uint64_t asid)
{
    register uint64_t rax __asm__("rax") = static_cast<uint64_t>(HWMMU_SYS_INVPCID);
    register uint64_t rdi __asm__("rdi") = static_cast<uint64_t>(HWMMU_TLBI_RANGE_SPAN);
    register uint64_t rsi __asm__("rsi") = base;
    register uint64_t rdx __asm__("rdx") = end;
    register uint64_t r8 __asm__("r8") = asid;
    __asm__ volatile("int $0x80"
                     : "+r"(rax)
                     : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r8)
                     : "rcx", "r11", "memory", "cc");
}

static inline uint64_t hwmmu_mon_mask_width(unsigned bits)
{
    return bits >= 64u ? ~0ULL : ((1ULL << bits) - 1ULL);
}

static inline int hwmmu_mon_read_phys_u64(uint64_t pa, uint64_t *out)
{
    if (pa + 8ULL > HWMMU_PHYS_IDENT_LIMIT) return 0;
    const KvmVmGlobal *g =
        reinterpret_cast<const KvmVmGlobal *>(static_cast<uintptr_t>(HWMMU_GLOBAL_VA_BASE));
    uint32_t n = g->num_ram_regions;
    if (n > HWMMU_MAX_RAM_REGIONS) n = HWMMU_MAX_RAM_REGIONS;
    int found = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const HwMmuRamRegion &r = g->ram_regions[i];
        if (pa >= r.base && (pa - r.base) + 8ULL <= r.size) {
            found = 1;
            break;
        }
    }
    if (!found) return 0;
    *out = *reinterpret_cast<const volatile uint64_t *>(
        static_cast<uintptr_t>(HWMMU_PHYS_IDENT_VA_BASE + pa));
    return 1;
}

struct MonSprrProt { int read_ok, write_ok, exec_ok; };

static inline MonSprrProt hwmmu_mon_sprr_decode(uint64_t sprr_perm, unsigned sprr_idx, int is_guarded)
{
    const unsigned attr = static_cast<unsigned>((sprr_perm >> ((sprr_idx & 0xfu) * 4u)) & 0xfu);
    MonSprrProt prot = { 0, 0, 0 };
    if (is_guarded) {
        switch (attr >> 2) {
        case 0: break;
        case 1: prot.read_ok = 1; prot.exec_ok = 1; break;
        case 2: prot.read_ok = 1; break;
        case 3: prot.read_ok = 1; prot.write_ok = 1; break;
        }
    } else {
        switch (attr & 3u) {
        case 0: break;
        case 1: prot.read_ok = ((attr >> 2) != 2u); prot.exec_ok = 1; break;
        case 2: prot.read_ok = 1; break;
        case 3:
            if ((attr >> 2) != 1u) {
                prot.read_ok = 1;
                prot.write_ok = 1;
            }
            break;
        }
    }
    return prot;
}

static inline void hwmmu_mon_eval_perms(const KvmVcpuCtrl *ctrl, int af, int ap_readonly, int ap_user,
                                        int uxn, int pxn, int el0, int *read_ok, int *write_ok,
                                        int *exec_ok)
{
    const int guarded = el0 ? (ctrl->guarded_el0 != 0) : (ctrl->guarded_el1 != 0);
    if (el0 && guarded && ctrl->gl0_permissive) {
        *read_ok = af;
        *write_ok = af;
        *exec_ok = af;
        return;
    }
    if ((ctrl->sprr_config_el1 & 1ULL) != 0) {
        const unsigned ap = (static_cast<unsigned>(ap_readonly) << 1) |
                            static_cast<unsigned>(ap_user);
        const unsigned sprr_idx =
            ((ap << 2) | (static_cast<unsigned>(uxn) << 1) | static_cast<unsigned>(pxn)) & 0xfu;
        const uint64_t sprr_perm = el0 ? ctrl->sprr_uperm_el0 : ctrl->sprr_uperm_el1;
        MonSprrProt sp = hwmmu_mon_sprr_decode(sprr_perm, sprr_idx, guarded);
        *read_ok = af && sp.read_ok;
        *write_ok = af && sp.write_ok;
        *exec_ok = af && sp.exec_ok;
        return;
    }
    const int user_rw = ap_user && !ap_readonly;
    const int pan_denied = !el0 && ((ctrl->pstate & (1u << 22)) != 0) && ap_user;
    *read_ok = af && (!el0 || ap_user) && !pan_denied;
    *write_ok = af && !ap_readonly && (!el0 || ap_user) && !pan_denied;
    const int xn = el0 ? uxn : (pxn || user_rw);
    *exec_ok = af && !xn;
}

/* KVM-native AT (Address Translation) instruction helper.  Mirrors P2Engine::Impl::translate
 * with allow_tlb=false and returns the PAR_EL1 result to the host via the dirty bit 32768. */
extern "C" void hwmmu_at_dispatch(KvmVcpuCtrl *c, uint64_t va, uint64_t sel)
{
    const bool write = (sel & 1ULL) != 0ULL;
    const bool el0 = sel == 2ULL || sel == 3ULL;
    uint64_t par = 0;
    const uint64_t sctlr = c->sctlr_el1;
    if ((sctlr & 1ULL) == 0ULL) {
        const uint64_t pa = va;
        const uint32_t attrs = 0;
        const uint32_t sh = 2; /* forced shareable for Device/NC per PAR rules */
        par = (1ULL << 11) | (pa & ~0xfffULL) | (1ULL << 9) |
              (static_cast<uint64_t>(attrs) << 56) | (static_cast<uint64_t>(sh) << 7);
        c->par_el1 = par;
        c->dirty_sysreg_mask |= 32768u;
        return;
    }
    const bool high = ((va >> 55) & 1ULL) != 0ULL;
    const uint64_t tcr = c->tcr_el1;
    const uint64_t mair = c->mair_el1;
    const unsigned tg = static_cast<unsigned>((tcr >> (high ? 30 : 14)) & 3u);
    unsigned page_shift;
    if (high)
        page_shift = tg == 1u ? 14u : (tg == 3u ? 16u : 12u);
    else
        page_shift = tg == 2u ? 14u : (tg == 1u ? 16u : 12u);
    const uint64_t tbi_bit = (tcr >> (high ? 38 : 37)) & 1u;
    uint64_t tva = va;
    if (tbi_bit != 0u)
        tva = high ? (va | 0xff00000000000000ULL) : (va & 0x00ffffffffffffffULL);
    const unsigned raw_tsz = static_cast<unsigned>((tcr >> (high ? 16 : 0)) & 0x3fu);
    const unsigned min_tsz = page_shift == 16u ? 12u : 16u;
    const unsigned max_tsz = page_shift == 16u ? 47u : 48u;
    const bool tsz_oob = raw_tsz < min_tsz || raw_tsz > max_tsz;
    const unsigned tsz = raw_tsz < min_tsz ? min_tsz
                                        : (raw_tsz > max_tsz ? max_tsz : raw_tsz);
    const bool epd = ((tcr >> (high ? 23 : 7)) & 1u) != 0u;
    const bool e0pd = ((tcr >> (high ? 56 : 55)) & 1u) != 0u;
    uint32_t fsc = 0;
    bool ok = false;
    uint64_t pa = 0;
    uint32_t attrs = 0;
    uint32_t sh = 0;
    if (e0pd && el0) {
        fsc = 0x04u;
    } else if (tsz_oob || epd) {
        fsc = 0x04u;
    } else {
        const unsigned va_bits = 64u - tsz;
        if (va_bits < 64u &&
            (tva >> va_bits) != (high ? hwmmu_mon_mask_width(64u - va_bits) : 0ULL)) {
            fsc = 0x04u;
        } else {
            static const unsigned kPamax[7] = { 32, 36, 40, 42, 44, 48, 52 };
            const unsigned ips = static_cast<unsigned>((tcr >> 32) & 7u);
            unsigned outputsize = kPamax[ips > 6u ? 6u : ips];
            if (page_shift != 16u && outputsize > 48u) outputsize = 48u;
            uint64_t table = (high ? c->ttbr1_el1 : c->ttbr0_el1) & 0x0000ffffffffffffULL;
            if (outputsize < 48u && (table >> outputsize) != 0ULL) {
                fsc = 0x00u;
            } else {
                const unsigned index_bits = page_shift - 3u;
                const uint64_t page_mask = hwmmu_mon_mask_width(page_shift);
                int first;
                if (va_bits <= 4u)
                    first = 3;
                else {
                    const unsigned levels = (va_bits - 4u) / index_bits;
                    first = levels >= 4u ? 0 : static_cast<int>(4u - levels);
                }
                const unsigned first_bits = index_bits * static_cast<unsigned>(4 - first);
                const unsigned root_bits = va_bits > first_bits ? va_bits - first_bits : 0u;
                if (root_bits < 48u) {
                    const uint64_t root_mask =
                        0x0000ffffffffffffULL & ~((1ULL << root_bits) - 1ULL);
                    table &= root_mask;
                }
                uint32_t fault = 0;
                bool valid = false;
                for (int level = first; level <= 3; ++level) {
                    const unsigned shift =
                        page_shift + index_bits * static_cast<unsigned>(3 - level);
                    unsigned walk_bits = index_bits;
                    if (level == first && va_bits < shift + index_bits)
                        walk_bits = va_bits > shift ? va_bits - shift : 0u;
                    const uint64_t index =
                        (tva >> shift) & hwmmu_mon_mask_width(walk_bits);
                    uint64_t desc = 0;
                    if (!hwmmu_mon_read_phys_u64(table + index * 8ULL, &desc)) {
                        fault = 0x04u + static_cast<uint32_t>(level);
                        break;
                    }
                    if ((desc & 1ULL) == 0ULL) {
                        fault = 0x04u + static_cast<uint32_t>(level);
                        break;
                    }
                    const bool is_block = (desc & 3ULL) == 1ULL;
                    const bool is_table = (desc & 3ULL) == 3ULL;
                    const bool block_allowed =
                        page_shift == 12u
                            ? (level == 1 || level == 2)
                            : (level == 2 ||
                               (level == 1 && (tcr & (1ULL << 59)) != 0ULL));
                    uint64_t result = 0;
                    bool leaf = false;
                    if (level == 3) {
                        if (!is_table) {
                            fault = 0x04u + 3u;
                            break;
                        }
                        result = (desc & 0x0000ffffffffffffULL & ~page_mask) |
                                 (tva & page_mask);
                        leaf = true;
                    } else if (is_block && block_allowed) {
                        const uint64_t block_mask = hwmmu_mon_mask_width(shift);
                        result = (desc & 0x0000ffffffffffffULL & ~block_mask) |
                                 (tva & block_mask);
                        leaf = true;
                    } else if (!is_table) {
                        fault = 0x04u + static_cast<uint32_t>(level);
                        break;
                    }
                    if (leaf) {
                        const bool af = (desc & (1ULL << 10)) != 0ULL;
                        const bool ap_readonly = (desc & (1ULL << 7)) != 0ULL;
                        const bool ap_user = (desc & (1ULL << 6)) != 0ULL;
                        const bool uxn = (desc & (1ULL << 54)) != 0ULL;
                        const bool pxn = (desc & (1ULL << 53)) != 0ULL;
                        int rok = 1, wok = 1, xok = 1;
                        hwmmu_mon_eval_perms(c, af ? 1 : 0, ap_readonly ? 1 : 0,
                                             ap_user ? 1 : 0, uxn ? 1 : 0, pxn ? 1 : 0,
                                             el0 ? 1 : 0, &rok, &wok, &xok);
                        if (!af) {
                            fault = 0x08u + static_cast<uint32_t>(level);
                        } else if (write && !wok) {
                            fault = 0x0cu + static_cast<uint32_t>(level);
                        } else if (!write && !rok) {
                            fault = 0x0cu + static_cast<uint32_t>(level);
                        } else {
                            valid = true;
                            pa = result;
                            const unsigned attrindx = static_cast<unsigned>((desc >> 2) & 7u);
                            attrs = static_cast<uint32_t>((mair >> (8u * attrindx)) & 0xffu);
                            sh = static_cast<uint32_t>((desc >> 8) & 3u);
                        }
                        break;
                    }
                    table = desc & 0x0000ffffffffffffULL & ~page_mask;
                }
                if (valid) {
                    ok = true;
                } else {
                    fsc = fault != 0u ? fault : 0x04u;
                }
            }
        }
    }
    if (ok) {
        uint32_t sh_eff = sh & 3u;
        if ((attrs & 0xf0u) == 0u || attrs == 0x44u || attrs == 0x40u) sh_eff = 2u;
        par = (1ULL << 11) | (pa & ~0xfffULL) | (1ULL << 9) |
              (static_cast<uint64_t>(attrs) << 56) | (static_cast<uint64_t>(sh_eff) << 7);
    } else {
        par = (1ULL << 11) | 1ULL | (static_cast<uint64_t>(fsc & 0x3fu) << 1);
    }
    c->par_el1 = par;
    c->dirty_sysreg_mask |= 32768u;
}


static inline uint64_t hwmmu_mon_translate_pa(uint64_t va)
{
    register uint64_t rax __asm__("rax") = static_cast<uint64_t>(HWMMU_SYS_TRANSLATE);
    register uint64_t rdi __asm__("rdi") = va;
    __asm__ volatile("int $0x80"
                     : "+r"(rax)
                     : "r"(rdi)
                     : "rcx", "r11", "memory", "cc");
    return rax;
}

extern "C" void hwmmu_ic_ivau_dispatch(KvmVcpuCtrl *c, uint64_t va)
{
    /* Fast path: if no block has ever been chained at this VA page there is no
     * translated code to retire, so skip the host round-trip entirely.  The
     * code_page_bloom is a conservative superset set whenever the host inserts
     * a block into this vCPU's KVM chain/L1 tables. */
    const uint64_t va_page = va & ~0xfffULL;
    const uint32_t bidx = static_cast<uint32_t>((va_page >> 12) & 8191ULL);
    if ((c->code_page_bloom[bidx >> 6] & (1ULL << (bidx & 63ULL))) == 0ULL) {
        c->dbg_tlbi_ops[4]++;
        return;
    }
    c->dbg_tlbi_ops[4]++;
    const uint32_t count = c->pending_ic_count;
    if (!c->ic_sync_immediate) {
        /* Deduplicate consecutive 64B cache-line IC IVAU ops hitting the same 4 KiB page. */
        for (uint32_t i = count; i > 0u; --i) {
            if (c->pending_ic_vas[i - 1u] == va_page)
                return;
        }
    }
    if (count < HWMMU_MAX_PENDING_IC) {
        const uint64_t pa_page = hwmmu_mon_translate_pa(va_page);
        c->pending_ic_vas[count] = va_page;
        c->pending_ic_pas[count] = pa_page;
        c->pending_ic_count = count + 1u;
        c->dirty_sysreg_mask |= 4096u;
        if (c->ic_sync_immediate != 0u || count + 1u >= HWMMU_MAX_PENDING_IC)
            c->sync_tlbi_pending = 1u;
        return;
    }
    c->pending_ic_overflow = 1u;
    for (uint32_t i = 0; i < 128u; ++i) c->ic_poison_bloom[i] = ~0ULL;
    c->dirty_sysreg_mask |= 4096u;
    /* Queue overflow: synchronously exit so the host retires all compiled
     * pages before the guest resumes. */
    c->sync_tlbi_pending = 1u;
}

extern "C" void hwmmu_ic_iallu_dispatch(KvmVcpuCtrl *c)
{
    c->pending_ic_overflow = 1u;
    c->dirty_sysreg_mask |= 4096u;
    c->dbg_tlbi_ops[5]++;
    c->sync_tlbi_pending = 1u;
}

/* KVM-native TLBI dispatch.  The helper applies the architectural TLB invalidation to the
 * active Ring-0 shadow roots immediately (INT80 INVPCID), drops matching local KVM chain/L1
 * entries, and queues the raw operation for host-side P2 replay on the next exit (dirty bit
 * 16384).  Ops that can invalidate code mappings (ASID/full/range with unknown pages) poison
 * the KVM chain epoch so the next chained dispatch exits to the host for selective code-page
 * invalidation before stale translations can be used. */
extern "C" void hwmmu_tlbi_dispatch(KvmVcpuCtrl *c, uint64_t raw, uint64_t operand)
{
    const uint32_t count = c->pending_tlbi_count;
    bool overflow = false;
    uint8_t *base = reinterpret_cast<uint8_t *>(c) - HWMMU_OFF_CTRL;
    uint64_t *raw_q = reinterpret_cast<uint64_t *>(base + HWMMU_OFF_PENDING_TLBI);
    uint64_t *op_q = raw_q + HWMMU_MAX_PENDING_TLBI;
    if (count < HWMMU_MAX_PENDING_TLBI) {
        raw_q[count] = raw;
        op_q[count] = operand;
        c->pending_tlbi_count = count + 1u;
    } else {
        if (c->pending_tlbi_overflow != 0xffffffffu)
            c->pending_tlbi_overflow++;
        overflow = true;
    }
    c->dirty_sysreg_mask |= 16384u;
    /* Broadcast/full TLBI variants synchronously exit to the host so peer
     * shadow invalidation completes before any compiled block resumes.  Local
     * variants only need to retire the current epoch: mix a fresh generation
     * into chain_epochs so stale chain/L1 slots stop matching, while the
     * cross-ASID shared cache still validates live mappings via Ring-0. */
    if (overflow) {
        hwmmu_mon_invpcid(HWMMU_TLBI_FULL, 0u, 0u, 0u);
        return;
    }
    const uint32_t op = static_cast<uint32_t>(raw) & 0xffffffe0u;
    const uint64_t shifted = (operand & 0x00000fffffffffffULL) << 12;
    const uint64_t va = (shifted & (1ULL << 55)) ? (shifted | 0xff00000000000000ULL) : shifted;
    const uint64_t asid = (operand >> 48) & 0xffffULL;
    bool is_va = false, all_asids = false, is_asid = false, is_range = false, is_full = false;
    bool bcast = false;
    switch (op) {
    case 0xd5088720u: /* VAE1 */
    case 0xd50887a0u: /* VALE1 */
        is_va = true;
        break;
    case 0xd5088320u: /* VAE1IS */
    case 0xd50883a0u: /* VALE1IS */
        is_va = true;
        bcast = true;
        break;
    case 0xd5088760u: /* VAAE1 */
    case 0xd50887e0u: /* VAALE1 */
        is_va = true;
        all_asids = true;
        break;
    case 0xd5088360u: /* VAAE1IS */
    case 0xd50883e0u: /* VAALE1IS */
        is_va = true;
        all_asids = true;
        bcast = true;
        break;
    case 0xd5088740u: /* ASIDE1 */
        is_asid = true;
        break;
    case 0xd5088340u: /* ASIDE1IS */
        is_asid = true;
        bcast = true;
        break;
    case 0xd5088620u: /* RVAE1 */
    case 0xd5088660u: /* RVAAE1 */
    case 0xd50886a0u: /* RVALE1 */
    case 0xd50886e0u: /* RVAALE1 */
        is_range = true;
        break;
    case 0xd5088220u: /* RVAE1IS */
    case 0xd5088260u: /* RVAAE1IS */
    case 0xd50882a0u: /* RVALE1IS */
    case 0xd50882e0u: /* RVAALE1IS */
        is_range = true;
        bcast = true;
        break;
    default:
        is_full = true;
        bcast = (op != 0xd5088700u);
        break;
    }
    if (overflow || bcast || is_full) {
        c->sync_tlbi_pending = 1u;
    } else {
        const uint64_t seq = ++c->deferred_tlbi_seq;
        const uint64_t killer = (seq * 0xD6E8FEB86659FD93ULL) ^ 0xA5A55A5AF00DF00DULL;
        for (unsigned i = 0; i < 4u; ++i) {
            uint64_t e = c->chain_epochs[i];
            if (e == 0 || e == 0x9E3779B97F4A7C15ULL) continue;
            e = (e * 0x9E3779B97F4A7C15ULL) ^ killer;
            if (e == 0 || e == 0x9E3779B97F4A7C15ULL) e ^= 0x5A5A5A5A5A5A5A5AULL;
            c->chain_epochs[i] = e;
        }
        volatile uint64_t *cs =
            reinterpret_cast<volatile uint64_t *>(base + HWMMU_OFF_CHAIN_STATE);
        const unsigned grp = (c->mmu_mode == 3u) ? 2u : 0u;
        cs[0] = c->chain_epochs[grp];
        cs[7] = c->chain_epochs[grp + 1u];
    }
    if (is_va) {
        c->dbg_tlbi_ops[6]++;
        const unsigned ps = hwmmu_mon_granule_shift(c, va);
        const uint64_t mask = (1ULL << ps) - 1ULL;
        const uint64_t vbase = va & ~mask;
        hwmmu_mon_invpcid(HWMMU_TLBI_VA, vbase, all_asids ? 0xffffULL : asid, ps);
        return;
    }
    if (is_asid) {
        c->dbg_tlbi_ops[7]++;
        hwmmu_mon_invpcid(HWMMU_TLBI_ASID, 0u, asid, 0u);
        return;
    }
    if (is_range) {
        const unsigned tg = static_cast<unsigned>((operand >> 46) & 3u);
        const unsigned shift = tg == 1u ? 12u : tg == 2u ? 14u : tg == 3u ? 16u : 0u;
        if (shift != 0u) {
            const bool high = ((operand >> 36) & 1u) != 0u;
            const unsigned num = static_cast<unsigned>((operand >> 39) & 0x1fu);
            const unsigned scale = static_cast<unsigned>((operand >> 44) & 3u);
            uint64_t rbase = operand & 0x1fffffffffULL;
            if (high) rbase = static_cast<uint64_t>(static_cast<int64_t>(rbase << 27) >> 27);
            rbase <<= shift;
            const uint64_t length =
                static_cast<uint64_t>(num + 1u) << (5u * scale + 1u + shift);
            const uint64_t rend = rbase + length;
            const uint64_t cnt = static_cast<uint64_t>(num + 1u) << (5u * scale + 1u);
            if (length <= (64ULL << 12) && rend > rbase && cnt <= 512ULL) {
                const uint64_t gran = 1ULL << shift;
                for (uint64_t i = 0; i < cnt; ++i) {
                    const uint64_t v = rbase + i * gran;
                    if (v < rbase || v >= rend) break;
                    /* Range invalidation is ASID-agnostic (matches P2 invalidate_tlb_range). */
                    hwmmu_mon_invpcid(HWMMU_TLBI_VA, v, 0xffffULL, shift);
                }
                return;
            }
            if (rend > rbase && length < (1ULL << 47)) {
                hwmmu_mon_invpcid_range(rbase, rend, 0xffffULL);
                return;
            }
        }
        is_full = true;
    }
    /* Full/unknown invalidation also covers any unrecognised architectural variant. */
    (void)is_full;
    if (op == 0xd5088700u) c->dbg_tlbi_ops[0]++;
    else if (op == 0xd5088300u) c->dbg_tlbi_ops[1]++;
    else c->dbg_tlbi_ops[2]++;
    c->dbg_tlbi_ops[3] = op;
    hwmmu_mon_invpcid(HWMMU_TLBI_FULL, 0u, 0u, 0u);
}

/* KVM-native SVC / ERET exception entry and return.  These mirror P2Engine's
 * take_exception()/eret() using the KvmVcpuCtrl mirrors, update the Ring-3
 * CPU registers and publish the target mode's precomputed chain epoch.  The
 * JIT reloads NZCV/sp/pc from CpuRegs and enters the chain trampoline, so an
 * SVC/ERET whose target is in CompactL1 stays entirely inside KVM. */
namespace {
static inline uint32_t hwmmu_el(const KvmVcpuCtrl *c)
{
    return (c->pstate >> 2) & 3u;
}
static inline bool hwmmu_spx(const KvmVcpuCtrl *c)
{
    return (c->pstate & 1u) != 0u;
}
static inline bool hwmmu_cur_guarded(const KvmVcpuCtrl *c)
{
    return hwmmu_el(c) == 0u ? (c->guarded_el0 != 0u) : (c->guarded_el1 != 0u);
}
static inline uint32_t hwmmu_pack_spsr(const KvmVcpuCtrl *c, const MonCpuRegs *r)
{
    return (r->nzcv & 0xf0000000u) | (c->pstate & 0x005013cfu);
}
static inline void hwmmu_save_sp(KvmVcpuCtrl *c, MonCpuRegs *r)
{
    if (hwmmu_spx(c)) {
        if (c->guarded_el1 != 0u) c->gxf_regs[10] = r->sp;
        else c->sp_el1 = r->sp;
    } else {
        c->sp_el0 = r->sp;
    }
}
static inline void hwmmu_load_sp(KvmVcpuCtrl *c, MonCpuRegs *r)
{
    if (hwmmu_spx(c) && c->guarded_el1 != 0u) r->sp = c->gxf_regs[10];
    else r->sp = hwmmu_spx(c) ? c->sp_el1 : c->sp_el0;
}
static inline void hwmmu_sync_mode(KvmVcpuCtrl *c)
{
    const uint32_t el = hwmmu_el(c);
    if (!(c->sctlr_el1 & 1ULL)) c->mmu_mode = 0u;
    else if (el == 0u) c->mmu_mode = 3u;
    else c->mmu_mode = (c->pstate & (1u << 22)) ? 2u : 1u;
    c->cur_guarded = hwmmu_cur_guarded(c) ? 1u : 0u;
}
static inline uint64_t hwmmu_publish_epoch(KvmVcpuCtrl *c, uint64_t target)
{
    uint8_t *base = reinterpret_cast<uint8_t *>(c) - HWMMU_OFF_CTRL;
    const uint32_t el = hwmmu_el(c);
    const unsigned group = (el == 0u) ? 2u : 0u;
    const uint64_t ep_low = c->chain_epochs[group];
    const uint64_t ep_high = c->chain_epochs[group + 1u];
    *reinterpret_cast<volatile uint64_t *>(base + HWMMU_OFF_CHAIN_STATE) = ep_low;
    *reinterpret_cast<volatile uint64_t *>(base + HWMMU_OFF_CHAIN_STATE + 56u) = ep_high;
    c->active_shared_epoch = c->shared_epochs[c->mmu_mode & 3u];
    return ((target >> 55) & 1u) ? ep_high : ep_low;
}
}

extern "C" uint64_t hwmmu_svc_dispatch(KvmVcpuCtrl *c, uint64_t pc, uint64_t imm)
{
    MonCpuRegs *r = reinterpret_cast<MonCpuRegs *>(
        reinterpret_cast<uint8_t *>(c) - HWMMU_OFF_CTRL);
    c->excl_valid = 0;
    c->hw_exc_state = 1u;
    c->in_exception = 1u;
    const uint32_t from_el = hwmmu_el(c);
    const bool from_spx = hwmmu_spx(c);
    const bool to_guarded = hwmmu_cur_guarded(c);
    const uint32_t packed_spsr = hwmmu_pack_spsr(c, r);
    const uint32_t packed_esr = (0x15u << 26) | (1u << 25) | static_cast<uint32_t>(imm & 0x1ffffffu);
    hwmmu_save_sp(c, r);
    if (to_guarded) {
        c->gxf_regs[15] = pc + 4u;
        c->gxf_regs[13] = packed_spsr;
        c->gxf_regs[14] = packed_esr;
        c->guarded_el1 = 1u;
        c->gxf_regs[2] |= 1ULL;
    } else {
        c->elr_el1 = pc + 4u;
        c->spsr_el1 = packed_spsr;
        c->esr_el1 = packed_esr;
        c->guarded_el1 = 0u;
        c->gxf_regs[2] &= ~1ULL;
    }
    c->gxf_status_el1 = c->gxf_regs[2];
    const uint32_t offset = (from_el == 0u) ? 0x400u : (from_spx ? 0x200u : 0u);
    const uint32_t old = c->pstate;
    uint32_t np = 0x3c5u;
    np |= old & (1u << 22);
    if (!(c->sctlr_el1 & (1ULL << 23))) np |= (1u << 22);
    np &= ~(1u << 12);
    if (c->sctlr_el1 & (1ULL << 44)) np |= (1u << 12);
    c->pstate = np;
    r->nzcv = 0u;
    hwmmu_load_sp(c, r);
    const uint64_t vec = to_guarded ? c->gxf_regs[12] : c->vbar_el1;
    const uint64_t target = (vec & ~0x7ffULL) + offset;
    r->pc = target;
    hwmmu_sync_mode(c);
    c->dirty_sysreg_mask |= 16u;
    if (c->pending_ic_count != 0u || c->pending_ic_overflow != 0u)
        c->sync_tlbi_pending = 1u;
    hwmmu_publish_epoch(c, target);
    return target;
}

extern "C" uint64_t hwmmu_eret_dispatch(KvmVcpuCtrl *c, uint64_t pc)
{
    (void)pc;
    MonCpuRegs *r = reinterpret_cast<MonCpuRegs *>(
        reinterpret_cast<uint8_t *>(c) - HWMMU_OFF_CTRL);
    c->excl_valid = 0;
    c->hw_exc_state = 2u;
    c->hw_eret_seen = 1u;
    c->in_exception = 0u;
    const bool from_guarded = c->guarded_el1 != 0u;
    const uint64_t ret_elr = from_guarded ? c->gxf_regs[15] : c->elr_el1;
    const uint32_t saved = static_cast<uint32_t>(from_guarded ? c->gxf_regs[13] : c->spsr_el1);
    const uint32_t cur_el = hwmmu_el(c);
    const uint32_t target_el = (saved >> 2) & 3u;
    const bool illegal = target_el > cur_el || (saved & 0x10u) != 0u || (saved & 2u) != 0u ||
                         (saved & 0xfu) == 1u;
    uint64_t target = ret_elr;
    if (illegal) {
        c->pstate = (c->pstate & ~(0x3c0u | (1u << 20))) | (saved & 0x3c0u) | (1u << 20);
        r->nzcv = saved & 0xf0000000u;
    } else {
        hwmmu_save_sp(c, r);
        c->pstate = saved & 0x005013cfu;
        r->nzcv = saved & 0xf0000000u;
        if (target_el == 0u) c->guarded_el0 = from_guarded ? 1u : 0u;
        hwmmu_load_sp(c, r);
    }
    r->pc = target;
    hwmmu_sync_mode(c);
    c->dirty_sysreg_mask |= 16u;
    if (c->pending_ic_count != 0u || c->pending_ic_overflow != 0u)
        c->sync_tlbi_pending = 1u;
    hwmmu_publish_epoch(c, target);
    return target;
}

extern "C" uint64_t hwmmu_genter_dispatch(KvmVcpuCtrl *c, uint64_t pc, uint64_t tag)
{
    MonCpuRegs *r = reinterpret_cast<MonCpuRegs *>(
        reinterpret_cast<uint8_t *>(c) - HWMMU_OFF_CTRL);
    c->excl_valid = 0;
    c->hw_exc_state = 3u;
    c->hw_eret_seen = 1u;
    hwmmu_save_sp(c, r);
    c->gxf_saved_in_exception = c->in_exception;
    c->in_exception = 0u;
    c->gxf_regs[9] &= ~1ULL;
    c->gxf_regs[15] = pc + 4u;
    c->gxf_regs[13] = hwmmu_pack_spsr(c, r);
    c->gxf_regs[14] = 0xfe010000ULL | (tag & 0x1fULL);
    c->gxf_regs[2] |= 1ULL;
    c->gxf_status_el1 = c->gxf_regs[2];
    const uint32_t old = c->pstate;
    uint32_t np = 0x3c5u;
    np |= old & (1u << 22);
    if (!(c->sctlr_el1 & (1ULL << 23))) np |= (1u << 22);
    np &= ~(1u << 12);
    if (c->sctlr_el1 & (1ULL << 44)) np |= (1u << 12);
    c->pstate = np;
    r->nzcv = 0u;
    c->guarded_el1 = 1u;
    hwmmu_load_sp(c, r);
    const uint64_t target = c->gxf_regs[3];
    r->pc = target;
    hwmmu_sync_mode(c);
    c->dirty_sysreg_mask |= 16u;
    if (c->pending_ic_count != 0u || c->pending_ic_overflow != 0u)
        c->sync_tlbi_pending = 1u;
    hwmmu_publish_epoch(c, target);
    return target;
}

extern "C" uint64_t hwmmu_gexit_dispatch(KvmVcpuCtrl *c, uint64_t pc)
{
    (void)pc;
    MonCpuRegs *r = reinterpret_cast<MonCpuRegs *>(
        reinterpret_cast<uint8_t *>(c) - HWMMU_OFF_CTRL);
    c->excl_valid = 0;
    c->hw_exc_state = 4u;
    c->hw_eret_seen = 1u;
    hwmmu_save_sp(c, r);
    c->gxf_regs[2] = (c->gxf_regs[2] & ~1ULL) | (c->gxf_regs[9] & 1ULL);
    const uint32_t saved = static_cast<uint32_t>(c->gxf_regs[13]);
    c->pstate = saved & 0x005013cfu;
    r->nzcv = saved & 0xf0000000u;
    const uint64_t target = c->gxf_regs[15];
    c->guarded_el1 = (c->gxf_regs[2] & 1ULL) ? 1u : 0u;
    c->gxf_status_el1 = c->gxf_regs[2];
    c->in_exception = c->gxf_saved_in_exception;
    hwmmu_load_sp(c, r);
    r->pc = target;
    hwmmu_sync_mode(c);
    c->dirty_sysreg_mask |= 16u;
    if (c->pending_ic_count != 0u || c->pending_ic_overflow != 0u)
        c->sync_tlbi_pending = 1u;
    hwmmu_publish_epoch(c, target);
    return target;
}
