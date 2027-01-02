/* SPDX-License-Identifier: MIT
 *
 * monitor_ring0.c — Freestanding x86-64 KVM Ring-0 Micro-Monitor & Shadow MMU Engine.
 *
 * Runs strictly in KVM Ring-0 (U/S=0, PML4[258..259]) with SSE/AVX disabled so Ring-3
 * XMM0..15 registers remain untouched across #PF / #GP / INT 0x80 fast paths.
 *
 * Core responsibilities:
 *   1. Per-vCPU GDT / IDT / TSS initialization (Ring-0 + Ring-3 segments, IST1 trap stack).
 *   2. 64-slot PCID LRU shadow root cache (mov cr3 | NOFLUSH, ~15 cycles; INVPCID type 0/1/2).
 *   3. Ring-0 #PF handler:
 *        - Walks AArch64 Stage-1 page tables directly via PML4[259] 1:1 Guest RAM window
 *          (exact port of p2.cpp 4K/16K/64K granules, L1/L2 blocks, AF/AP/UXN/PXN/PAN,
 *          Apple SPRR 16-entry permission table & GXF guarded isolation).
 *        - Batch-fills 4x4 KiB x86 PTEs (for 16 KiB guest page) or 16x2 MiB x86 huge PDEs
 *          (for 32 MiB guest L2 block) and IRETQs directly back to Ring-3 (0 VM-Exit!).
 *        - On MMIO / readonly ROM write / Data Abort / exclusive WP hit: binary-searches
 *          HwMmuExTable and redirects IRETQ RIP to cold_abort_stub (0 hot code bloat!).
 *   4. Ring-0 #GP handler: binary-searches HwMmuExTable for TBI non-canonical pointer
 *      accesses and redirects IRETQ RIP to cold_abort_stub.
 */

#include "hwmmu_abi.h"

#include <stddef.h>
#include <stdint.h>

/* ---- x86-64 PTE / CR3 / PF Error Bits --------------------------------------------- */
#define PTE_P        (1ULL << 0)
#define PTE_RW       (1ULL << 1)
#define PTE_US       (1ULL << 2)
#define PTE_PS       (1ULL << 7)
#define PTE_EXCL_WP  (1ULL << 9)  /* OS-available bit: page write-protected for LDXR */
#define PTE_NX       (1ULL << 63)
#define PTE_ADDR_MASK 0x000ffffffffff000ULL

#define CR3_NOFLUSH  (1ULL << 63)

#define PF_ERR_P     (1ULL << 0)
#define PF_ERR_W     (1ULL << 1)
#define PF_ERR_U     (1ULL << 2)
#define PF_ERR_I     (1ULL << 4)

/* AArch64 PSTATE / TCR bits matching p2.cpp */
#define AARCH64_PSTATE_PAN (1u << 22)
#define AARCH64_TCR_DS     (1ULL << 59)

/* ---- Assembly Trap Frame & Externs ------------------------------------------------ */
typedef struct TrapFrame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vec;
    uint64_t err;
    uint64_t rip, cs, rflags, rsp, ss;
} TrapFrame;

extern void monitor_load_gdt_tss(const void *gdtr, uint16_t tss_sel);
extern void monitor_load_idt(const void *idtr);
extern void monitor_enter_ring3(uint64_t *save_r0_rsp, uint64_t r3_rip, uint64_t r3_rsp,
                                uint64_t r3_r15, uint64_t r3_arg0);
extern void monitor_return_to_ring0(uint64_t saved_r0_rsp) __attribute__((noreturn));

extern void isr_pf(void);
extern void isr_gp(void);
extern void isr_ud(void);
extern void isr_df(void);
extern void isr_unexpected(void);
extern void isr_int80(void);
extern void hwmmu_vec_dispatch(uint64_t *scratch, uint64_t *cpuregs, uint8_t *membuf);
extern uint64_t hwmmu_cntvct_dispatch(uint64_t *cpuregs);
extern uint64_t hwmmu_cntv_ctl_dispatch(uint64_t *cpuregs);
extern void hwmmu_msr_cntv_tval_dispatch(uint64_t *cpuregs, uint64_t val);
extern void hwmmu_msr_spsel_dispatch(uint64_t *cpuregs, uint64_t val);
extern uint64_t hwmmu_pacga_dispatch(uint64_t data, uint64_t modifier);
extern void hwmmu_ic_ivau_dispatch(KvmVcpuCtrl *c, uint64_t va);
extern void hwmmu_ic_iallu_dispatch(KvmVcpuCtrl *c);
extern uint64_t hwmmu_genter_dispatch(KvmVcpuCtrl *c, uint64_t pc, uint64_t tag);
extern uint64_t hwmmu_gexit_dispatch(KvmVcpuCtrl *c, uint64_t pc);
extern uint64_t hwmmu_svc_dispatch(KvmVcpuCtrl *c, uint64_t pc, uint64_t imm);
extern uint64_t hwmmu_eret_dispatch(KvmVcpuCtrl *c, uint64_t pc);
extern void hwmmu_tlbi_dispatch(KvmVcpuCtrl *c, uint64_t raw, uint64_t operand);
extern void hwmmu_at_dispatch(KvmVcpuCtrl *c, uint64_t va, uint64_t sel);
extern uint64_t xlt_fp_binary(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double, uint32_t fpcr);
extern uint64_t xlt_fp_unary(uint32_t op, uint64_t a, uint32_t is_double, uint32_t fpcr);
extern uint64_t xlt_fp_minmax(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double, uint32_t fpcr);
extern uint64_t xlt_fp_round(uint32_t op, uint64_t a, uint32_t is_double, uint32_t fpcr);
extern uint64_t xlt_fp_compare(uint64_t a, uint64_t b, uint32_t is_double);
extern uint64_t xlt_fp_fma(uint64_t a, uint64_t b, uint64_t c, uint32_t is_double, uint32_t op, uint32_t fpcr);
extern uint64_t xlt_fp_from_fixed(uint64_t value, uint32_t is_signed, uint32_t width, uint32_t to_double, uint32_t fbits);
extern uint64_t xlt_fp_to_fixed(uint64_t bits, uint32_t is_double, uint32_t is_signed, uint32_t width, uint32_t fbits);
extern uint64_t xlt_fp_to_int_rmode(uint64_t bits, uint32_t is_double, uint32_t is_signed, uint32_t width, uint32_t rmode);
extern uint64_t xlt_fp_fjcvtzs(uint64_t bits);
extern uint64_t xlt_fp_convert(uint64_t bits, uint32_t from_double, uint32_t to_double, uint32_t fpcr);
extern uint64_t xlt_fp_fmov_imm(uint64_t imm, uint32_t to_double);
extern uint32_t xlt_fp_take_flags(void);
extern void hwmmu_fpsr_or(uint32_t bits);

/* ---- Low-level x86-64 Primitives -------------------------------------------------- */
static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port) : "memory");
}

static inline uint64_t mon_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline uint64_t read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void write_cr3(uint64_t v)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(v) : "memory");
}

static inline void invlpg_va(uint64_t va)
{
    __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
}

typedef struct InvpcidDesc {
    uint64_t pcid;
    uint64_t addr;
} InvpcidDesc;

/* type 0 = single address in pcid; type 1 = single pcid; type 2 = all pcids incl global */
static inline void do_invpcid(uint64_t type, uint64_t pcid, uint64_t addr)
{
    if (type == 0u && ((int64_t)(addr << 16) >> 16) != (int64_t)addr) {
        type = 1u;
        addr = 0u;
    }
    InvpcidDesc desc = { pcid & 0xfffULL, addr };
    __asm__ volatile("invpcid %1, %0" : : "r"(type), "m"(desc) : "memory");
}

static void mem_zero64(void *dst, size_t bytes)
{
    uint64_t *p = (uint64_t *)dst;
    size_t n = bytes >> 3;
    for (size_t i = 0; i < n; ++i)
        p[i] = 0;
}

static inline KvmVcpuCtrl *cur_ctrl(void)
{
    return (KvmVcpuCtrl *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_CTRL);
}

static inline const KvmVmGlobal *vm_global(void)
{
    return (const KvmVmGlobal *)(uintptr_t)HWMMU_GLOBAL_VA_BASE;
}

static inline uint64_t *pt_gpa_to_va(uint64_t gpa)
{
    return (uint64_t *)(uintptr_t)(HWMMU_SHADOW_PT_VA_BASE + (gpa - HWMMU_SHADOW_PT_GPA_BASE));
}

static inline uint64_t pt_va_to_gpa(const void *va)
{
    return HWMMU_SHADOW_PT_GPA_BASE + ((uint64_t)(uintptr_t)va - HWMMU_SHADOW_PT_VA_BASE);
}

/* ---- Per-vCPU GDT / IDT / TSS & Shadow MMU State (in Ring-0 .bss) ----------------- */
typedef struct __attribute__((packed)) DescPtr {
    uint16_t limit;
    uint64_t base;
} DescPtr;

typedef struct __attribute__((packed)) IdtEntry {
    uint16_t off_lo;
    uint16_t sel;
    uint8_t  ist;
    uint8_t  attr;
    uint16_t off_mid;
    uint32_t off_hi;
    uint32_t zero;
} IdtEntry;

typedef struct __attribute__((packed)) Tss64 {
    uint32_t rsv0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t rsv1;
    uint64_t ist[7];
    uint64_t rsv2;
    uint16_t rsv3;
    uint16_t iopb;
} Tss64;

typedef struct ShadowRootKey {
    uint64_t ttbr0_key;   /* ttbr0 base + ASID (0 in flat mode) */
    uint64_t ttbr1_key;   /* ttbr1 base + ASID (0 in flat/EL0 mode) */
    uint64_t sprr_perm;   /* active EL's SPRR_UPERM (0 if SPRR off) */
    uint64_t tcr_key;     /* T0SZ/T1SZ/TG0/TG1/EPD/E0PD/A1/TBI/DS bits */
    uint32_t mode_flags;  /* bit0=el0, bit1=pan, bit2=sprr_en, bit3=guarded, bit4=flat, bit5=gl0_perm */
    uint32_t pad;
} ShadowRootKey;

typedef struct ShadowRootSlot {
    uint8_t       valid;
    uint16_t      pcid;        /* 1 .. HWMMU_MAX_PCID_SLOTS */
    uint32_t      pad;
    uint64_t      lru_tick;
    uint64_t      pml4_gpa;    /* fixed 4 KiB PML4 page owned by this slot */
    ShadowRootKey key;
} ShadowRootSlot;

typedef struct __attribute__((aligned(64))) MonitorCpu {
    uint32_t vcpu_id;
    uint32_t initialized;
    uint64_t ring0_resume_rsp;
    uint64_t boot_pml4_gpa;    /* Fixed PML4[256..259] template built by host */

    /* Fixed per-vCPU shadow PT pool slice (16 MiB = 4096 x 4K pages).
     * Pages [0..7]     : host boot fixed tables (boot PML4 + PML4[256..259] sub-tables).
     * Pages [16..79]   : 64 fixed PML4 root pages for PCID slots 1..64.
     * Pages [80..4095] : bump-allocated PDPT/PD/PT pages for guest VA mappings. */
    uint64_t pt_pool_base_gpa;
    uint32_t pt_bump_next;
    uint32_t pt_bump_limit;
    uint32_t pt_free_head;
    uint32_t pt_pad;

    uint64_t lru_clock;
    int32_t  active_slot;
    uint32_t same_pf_streak;
    uint32_t in_ring3;
    uint32_t pad_r3;
    uint64_t last_pf_rip;
    uint64_t last_pf_cr2;
    uint64_t last_pf_err;
    ShadowRootSlot slots[HWMMU_MAX_PCID_SLOTS];

    /* Per-vCPU GDT (7 qwords: null, kcode, kdata, udata, ucode, tss_lo, tss_hi), TSS, stacks */
    uint64_t gdt[8] __attribute__((aligned(16)));
    Tss64    tss    __attribute__((aligned(16)));
    uint8_t  rsp0_stack[16384] __attribute__((aligned(16)));
    uint8_t  ist1_stack[16384] __attribute__((aligned(16)));
} MonitorCpu;

static IdtEntry   g_idt[256] __attribute__((aligned(16)));
static MonitorCpu g_cpus[HWMMU_MAX_VCPUS];

static inline MonitorCpu *cur_mcpu(void)
{
    uint32_t id = cur_ctrl()->vcpu_id;
    if (id >= HWMMU_MAX_VCPUS)
        id = 0;
    return &g_cpus[id];
}

/* ---- IDT & Per-vCPU GDT/TSS Setup ------------------------------------------------- */
static void set_idt_gate(unsigned vec, void (*fn)(void), uint8_t ist, uint8_t dpl)
{
    uint64_t addr = (uint64_t)(uintptr_t)fn;
    g_idt[vec].off_lo  = (uint16_t)(addr & 0xffffu);
    g_idt[vec].sel     = 0x08u; /* Ring-0 code */
    g_idt[vec].ist     = ist & 7u;
    g_idt[vec].attr    = (uint8_t)(0x8Eu | ((dpl & 3u) << 5)); /* P=1, 64-bit intr gate */
    g_idt[vec].off_mid = (uint16_t)((addr >> 16) & 0xffffu);
    g_idt[vec].off_hi  = (uint32_t)((addr >> 32) & 0xffffffffu);
    g_idt[vec].zero    = 0;
}

static void init_idt_once(void)
{
    static volatile uint32_t state = 0; /* 0=uninit, 1=initing, 2=ready */
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&state, &expected, 1u, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        for (unsigned v = 0; v < 256u; ++v)
            set_idt_gate(v, isr_unexpected, 1u, 0u);
        set_idt_gate(6u, isr_ud, 1u, 0u);
        set_idt_gate(8u, isr_df, 1u, 0u);
        set_idt_gate(13u, isr_gp, 1u, 0u);
        set_idt_gate(14u, isr_pf, 1u, 0u);
        set_idt_gate(0x80u, isr_int80, 0u, 3u); /* DPL=3: Ring-3 callable */
        __atomic_store_n(&state, 2u, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2u)
            __asm__ volatile("pause");
    }
}

static void init_cpu_descriptors(MonitorCpu *c, uint32_t vcpu_id)
{
    init_idt_once();
    c->vcpu_id = vcpu_id;
    c->pt_pool_base_gpa = HWMMU_SHADOW_PT_GPA_BASE + (uint64_t)vcpu_id * HWMMU_SHADOW_PT_PER_VCPU;
    c->boot_pml4_gpa = c->pt_pool_base_gpa; /* Page 0 built by host */
    c->pt_bump_next = 80u;
    c->pt_bump_limit = (uint32_t)(HWMMU_SHADOW_PT_PER_VCPU >> 12);
    c->pt_free_head = 0xffffffffu;
    c->active_slot = -1;
    c->lru_clock = 1;

    /* Copy fixed PML4[256..259] template into all 64 PCID shadow PML4 roots (pages 16..79). */
    const uint64_t *boot_pml4 = pt_gpa_to_va(c->boot_pml4_gpa);
    for (unsigned s = 0; s < HWMMU_MAX_PCID_SLOTS; ++s) {
        uint64_t root_gpa = c->pt_pool_base_gpa + ((uint64_t)(16u + s) << 12);
        uint64_t *root_va = pt_gpa_to_va(root_gpa);
        mem_zero64(root_va, 4096);
        root_va[256] = boot_pml4[256];
        root_va[257] = boot_pml4[257];
        root_va[258] = boot_pml4[258];
        root_va[259] = boot_pml4[259];
        c->slots[s].valid = 0;
        c->slots[s].pcid = (uint16_t)(s + 1u);
        c->slots[s].lru_tick = 0;
        c->slots[s].pml4_gpa = root_gpa;
    }

    /* Setup TSS */
    mem_zero64(&c->tss, sizeof(c->tss));
    c->tss.rsp0 = ((uint64_t)(uintptr_t)&c->rsp0_stack[sizeof(c->rsp0_stack)]) & ~15ULL;
    c->tss.ist[0] = ((uint64_t)(uintptr_t)&c->ist1_stack[sizeof(c->ist1_stack)]) & ~15ULL;
    c->tss.iopb = sizeof(Tss64);

    /* Setup GDT:
     *   0x00: null
     *   0x08: Ring-0 64-bit code
     *   0x10: Ring-0 data
     *   0x18: Ring-3 data (RPL=3 -> 0x1B)
     *   0x20: Ring-3 64-bit code (RPL=3 -> 0x23)
     *   0x28: 64-bit TSS (16 bytes) */
    c->gdt[0] = 0ULL;
    c->gdt[1] = 0x00AF9A000000FFFFULL;
    c->gdt[2] = 0x00CF92000000FFFFULL;
    c->gdt[3] = 0x00CFF2000000FFFFULL;
    c->gdt[4] = 0x00AFFA000000FFFFULL;

    uint64_t tss_base = (uint64_t)(uintptr_t)&c->tss;
    uint64_t tss_lim = sizeof(Tss64) - 1u;
    c->gdt[5] = (tss_lim & 0xffffULL) |
                ((tss_base & 0xffffffULL) << 16) |
                (0x89ULL << 40) |
                (((tss_lim >> 16) & 0xfULL) << 48) |
                (((tss_base >> 24) & 0xffULL) << 56);
    c->gdt[6] = (tss_base >> 32) & 0xffffffffULL;
    c->gdt[7] = 0ULL;

    DescPtr gdtr = { (uint16_t)(sizeof(c->gdt) - 1u), (uint64_t)(uintptr_t)c->gdt };
    DescPtr idtr = { (uint16_t)(sizeof(g_idt) - 1u), (uint64_t)(uintptr_t)g_idt };
    monitor_load_gdt_tss(&gdtr, 0x28u);
    monitor_load_idt(&idtr);
    c->initialized = 1u;
}

/* ---- Shadow PT Pool & PCID Shadow Root Management --------------------------------- */
static void clear_guest_pml4_entries(uint64_t *pml4)
{
    for (unsigned i = 0; i < 256u; ++i)
        pml4[i] = 0;
    for (unsigned i = 384u; i < 512u; ++i)
        pml4[i] = 0;
}

static void reset_all_shadow_roots(MonitorCpu *c, KvmVcpuCtrl *ctrl)
{
    for (unsigned s = 0; s < HWMMU_MAX_PCID_SLOTS; ++s) {
        if (c->slots[s].valid) {
            clear_guest_pml4_entries(pt_gpa_to_va(c->slots[s].pml4_gpa));
            c->slots[s].valid = 0;
        }
    }
    c->pt_bump_next = 80u;
    c->pt_free_head = 0xffffffffu;
    c->active_slot = -1;
    do_invpcid(2u, 0u, 0u);
    ctrl->stat_invpcid_ops++;
    ctrl->stat_pool_resets++;
}

static uint64_t alloc_pt_page(MonitorCpu *c, KvmVcpuCtrl *ctrl)
{
    if (c->pt_free_head != 0xffffffffu) {
        uint32_t idx = c->pt_free_head;
        uint64_t gpa = c->pt_pool_base_gpa + ((uint64_t)idx << 12);
        uint32_t *slot = (uint32_t *)(uintptr_t)pt_gpa_to_va(gpa);
        c->pt_free_head = *slot;
        mem_zero64(pt_gpa_to_va(gpa), 4096);
        (void)ctrl;
        return gpa;
    }
    if (c->pt_bump_next >= c->pt_bump_limit)
        return 0;
    uint64_t gpa = c->pt_pool_base_gpa + ((uint64_t)c->pt_bump_next << 12);
    c->pt_bump_next++;
    mem_zero64(pt_gpa_to_va(gpa), 4096);
    (void)ctrl;
    return gpa;
}

static void free_pt_page(MonitorCpu *c, uint64_t gpa)
{
    if (gpa < c->pt_pool_base_gpa)
        return;
    if (gpa >= c->pt_pool_base_gpa + HWMMU_SHADOW_PT_PER_VCPU)
        return;
    uint32_t idx = (uint32_t)((gpa - c->pt_pool_base_gpa) >> 12);
    if (idx < 80u || idx >= c->pt_bump_limit)
        return;
    uint32_t *slot = (uint32_t *)(uintptr_t)pt_gpa_to_va(gpa);
    *slot = c->pt_free_head;
    c->pt_free_head = idx;
}

static ShadowRootKey build_root_key(const KvmVcpuCtrl *ctrl)
{
    ShadowRootKey k;
    mem_zero64(&k, sizeof(k));
    const uint32_t flat = (ctrl->sctlr_el1 & 1ULL) == 0 ? 1u : 0u;
    if (flat) {
        k.mode_flags = (1u << 4);
        return k;
    }
    const uint32_t el0 = (ctrl->mmu_mode == 3u) ? 1u : 0u;
    const uint32_t pan = (!el0 && (ctrl->pstate & AARCH64_PSTATE_PAN) != 0) ? 1u : 0u;
    const uint32_t sprr_en = (ctrl->sprr_config_el1 & 1ULL) != 0 ? 1u : 0u;
    const uint32_t guarded = el0 ? (ctrl->guarded_el0 ? 1u : 0u) : (ctrl->guarded_el1 ? 1u : 0u);
    const uint32_t gl0p = (el0 && guarded && ctrl->gl0_permissive) ? 1u : 0u;

    k.ttbr0_key = ctrl->ttbr0_el1;
    k.ttbr1_key = ctrl->ttbr1_el1;
    k.sprr_perm = sprr_en ? (el0 ? ctrl->sprr_uperm_el0 : ctrl->sprr_uperm_el1) : 0ULL;
    /* Keep all translation-affecting TCR bits (T0SZ, EPD0, TG0, T1SZ, A1, EPD1, TG1, IPS, TBI, E0PD, DS) */
    k.tcr_key = ctrl->tcr_el1 & 0x09980077C0FFC0BFULL;
    k.mode_flags = el0 | (pan << 1) | (sprr_en << 2) | (guarded << 3) | (gl0p << 5);
    return k;
}

static int keys_equal(const ShadowRootKey *a, const ShadowRootKey *b)
{
    return a->ttbr0_key == b->ttbr0_key &&
           a->ttbr1_key == b->ttbr1_key &&
           a->sprr_perm == b->sprr_perm &&
           a->tcr_key == b->tcr_key &&
           a->mode_flags == b->mode_flags;
}

static void free_shadow_subtree(MonitorCpu *c, uint64_t table_gpa, int level);

static void select_pcid_cr3(MonitorCpu *c, KvmVcpuCtrl *ctrl)
{
    ShadowRootKey key = build_root_key(ctrl);
    c->lru_clock++;

    /* Fast path: already active slot matches */
    if (c->active_slot >= 0) {
        ShadowRootSlot *as = &c->slots[c->active_slot];
        if (as->valid && keys_equal(&as->key, &key)) {
            as->lru_tick = c->lru_clock;
            return;
        }
    }

    int free_idx = -1;
    int lru_idx = 0;
    uint64_t lru_min = ~0ULL;
    for (unsigned s = 0; s < HWMMU_MAX_PCID_SLOTS; ++s) {
        ShadowRootSlot *sl = &c->slots[s];
        if (sl->valid) {
            if (keys_equal(&sl->key, &key)) {
                sl->lru_tick = c->lru_clock;
                c->active_slot = (int32_t)s;
                write_cr3(sl->pml4_gpa | (uint64_t)sl->pcid | CR3_NOFLUSH);
                ctrl->stat_pcid_switches++;
                return;
            }
            if (sl->lru_tick < lru_min) {
                lru_min = sl->lru_tick;
                lru_idx = (int)s;
            }
        } else if (free_idx < 0) {
            free_idx = (int)s;
        }
    }

    int target = free_idx >= 0 ? free_idx : lru_idx;
    ShadowRootSlot *sl = &c->slots[target];
    if (sl->valid) {
        uint64_t *old = pt_gpa_to_va(sl->pml4_gpa);
        for (unsigned i = 0; i < 256u; ++i) {
            uint64_t e = old[i];
            if ((e & PTE_P) && !(e & PTE_PS))
                free_shadow_subtree(c, e & PTE_ADDR_MASK, 2);
            old[i] = 0;
        }
        for (unsigned i = 384u; i < 512u; ++i) {
            uint64_t e = old[i];
            if ((e & PTE_P) && !(e & PTE_PS))
                free_shadow_subtree(c, e & PTE_ADDR_MASK, 2);
            old[i] = 0;
        }
        do_invpcid(1u, sl->pcid, 0u);
        ctrl->stat_invpcid_ops++;
        ctrl->stat_pcid_evictions++;
    }
    sl->valid = 1;
    sl->key = key;
    sl->lru_tick = c->lru_clock;
    c->active_slot = (int32_t)target;
    /* Reused PCID slots were already invalidated via INVPCID type 1 above; fresh PCIDs have no
     * TLB entries.  Load CR3 with PCID NOFLUSH so unrelated PCID views keep their TLB entries
     * (a full CR3 flush on every eviction destroys the whole hardware TLB). */
    write_cr3(sl->pml4_gpa | (uint64_t)sl->pcid | CR3_NOFLUSH);
    ctrl->stat_pcid_switches++;
}

/* ---- Selective Shadow PTE Clearing (TLBI VAE1 / ASIDE1 / RANGE / EXCL_WP) --------- */
static void clear_shadow_va_4k_in_root(uint64_t pml4_gpa, uint16_t pcid, uint64_t va,
                                       KvmVcpuCtrl *ctrl)
{
    uint64_t *pml4 = pt_gpa_to_va(pml4_gpa);
    unsigned i4 = (unsigned)((va >> 39) & 0x1ffu);
    if (!(pml4[i4] & PTE_P)) return;
    uint64_t *pdpt = pt_gpa_to_va(pml4[i4] & PTE_ADDR_MASK);
    unsigned i3 = (unsigned)((va >> 30) & 0x1ffu);
    if (!(pdpt[i3] & PTE_P)) return;
    if (pdpt[i3] & PTE_PS) {
        pdpt[i3] = 0;
        do_invpcid(1u, pcid, 0u);
        ctrl->stat_invpcid_ops++;
        return;
    }
    uint64_t *pd = pt_gpa_to_va(pdpt[i3] & PTE_ADDR_MASK);
    unsigned i2 = (unsigned)((va >> 21) & 0x1ffu);
    if (!(pd[i2] & PTE_P)) return;
    if (pd[i2] & PTE_PS) {
        /* Drop 2 MiB huge PDE cleanly */
        pd[i2] = 0;
        do_invpcid(1u, pcid, 0u);
        ctrl->stat_invpcid_ops++;
        return;
    }
    uint64_t *pt = pt_gpa_to_va(pd[i2] & PTE_ADDR_MASK);
    unsigned i1 = (unsigned)((va >> 12) & 0x1ffu);
    if (pt[i1] & PTE_P) {
        pt[i1] = 0;
        do_invpcid(0u, pcid, va & ~0xfffULL);
        ctrl->stat_invpcid_ops++;
    }
}

static uint16_t slot_asid_for_half(const ShadowRootSlot *sl, int high)
{
    if (high)
        return (uint16_t)((sl->key.ttbr1_key >> 48) & 0xffffu);
    const uint64_t ttbr = ((sl->key.tcr_key >> 22) & 1ULL) != 0
                              ? sl->key.ttbr1_key
                              : sl->key.ttbr0_key;
    return (uint16_t)((ttbr >> 48) & 0xffffu);
}

static uint16_t slot_asid_for_va(const ShadowRootSlot *sl, uint64_t va)
{
    return slot_asid_for_half(sl, (int)((va >> 55) & 1ULL));
}

static void free_shadow_subtree(MonitorCpu *c, uint64_t table_gpa, int level)
{
    uint64_t *t = pt_gpa_to_va(table_gpa);
    if (level > 0) {
        for (unsigned i = 0; i < 512u; ++i) {
            uint64_t e = t[i];
            if ((e & PTE_P) && !(e & PTE_PS))
                free_shadow_subtree(c, e & PTE_ADDR_MASK, level - 1);
        }
    }
    free_pt_page(c, table_gpa);
}

static void clear_shadow_range_table(MonitorCpu *c, uint64_t table_gpa, int level,
                                     uint64_t base, uint64_t end, int *changed)
{
    const unsigned shift = (unsigned)(12 + 9 * level);
    const uint64_t prefix = base & ~((1ULL << (shift + 9)) - 1ULL);
    uint64_t *t = pt_gpa_to_va(table_gpa);
    unsigned lo = (unsigned)((base >> shift) & 0x1ffu);
    unsigned hi = (unsigned)(((end - 1ULL) >> shift) & 0x1ffu);
    for (unsigned idx = lo; idx <= hi; ++idx) {
        const uint64_t estart = prefix + ((uint64_t)idx << shift);
        const uint64_t eend = estart + (1ULL << shift);
        if (estart >= end || eend <= base)
            continue;
        if (level == 3 && idx >= 256u && idx < 384u)
            continue; /* reserved boot/forbidden PML4 region */
        uint64_t e = t[idx];
        if (!(e & PTE_P))
            continue;
        const int full = (base <= estart && eend <= end) ? 1 : 0;
        if (level == 0 || (e & PTE_PS)) {
            t[idx] = 0;
            *changed = 1;
            continue;
        }
        uint64_t child = e & PTE_ADDR_MASK;
        if (full) {
            t[idx] = 0;
            *changed = 1;
            free_shadow_subtree(c, child, level - 1);
        } else {
            uint64_t sb = base > estart ? base : estart;
            uint64_t se = end < eend ? end : eend;
            int sub = 0;
            clear_shadow_range_table(c, child, level - 1, sb, se, &sub);
            if (sub) {
                *changed = 1;
                uint64_t *ct = pt_gpa_to_va(child);
                int empty = 1;
                for (unsigned j = 0; j < 512u; ++j) {
                    if (ct[j]) { empty = 0; break; }
                }
                if (empty) {
                    t[idx] = 0;
                    free_pt_page(c, child);
                }
            }
        }
    }
}

static void apply_tlbi_range(MonitorCpu *c, KvmVcpuCtrl *ctrl, uint64_t base, uint64_t end,
                             uint16_t asid)
{
    const uint64_t mask48 = (1ULL << 48) - 1ULL;
    const uint64_t limit48 = (1ULL << 48);
    uint64_t b = base & mask48;
    uint64_t e = end & mask48;
    if (end > base && e <= b)
        e = limit48;
    if (b >= e)
        return;
    const int cross_half = (b < (1ULL << 47)) && (e > (1ULL << 47));
    const int high_b = (int)((b >> 47) & 1ULL);
    int touched = 0;
    for (unsigned s = 0; s < HWMMU_MAX_PCID_SLOTS; ++s) {
        ShadowRootSlot *sl = &c->slots[s];
        if (!sl->valid || (sl->key.mode_flags & (1u << 4)))
            continue;
        if (asid != 0xffffu) {
            if (!cross_half) {
                if (slot_asid_for_half(sl, high_b) != asid)
                    continue;
            } else if (slot_asid_for_half(sl, 0) != asid &&
                       slot_asid_for_half(sl, 1) != asid) {
                continue;
            }
        }
        int changed = 0;
        clear_shadow_range_table(c, sl->pml4_gpa, 3, b, e, &changed);
        if (changed)
            touched = 1;
    }
    if (touched) {
        do_invpcid(2u, 0u, 0u);
        ctrl->stat_invpcid_ops++;
    }
}

static void apply_tlbi_va(MonitorCpu *c, KvmVcpuCtrl *ctrl, uint64_t va, unsigned page_shift,
                          uint16_t asid)
{
    const uint64_t subpages = page_shift >= 12u ? (1ULL << (page_shift - 12u)) : 1ULL;
    const uint64_t base_va = va & ~((subpages << 12) - 1ULL);
    for (unsigned s = 0; s < HWMMU_MAX_PCID_SLOTS; ++s) {
        ShadowRootSlot *sl = &c->slots[s];
        if (!sl->valid) continue;
        if (sl->key.mode_flags & (1u << 4)) continue; /* flat mode */
        if (asid != 0xffffu && slot_asid_for_va(sl, base_va) != asid) continue;
        for (uint64_t p = 0; p < subpages; ++p)
            clear_shadow_va_4k_in_root(sl->pml4_gpa, sl->pcid, base_va + (p << 12), ctrl);
    }
}

static void apply_tlbi_asid(MonitorCpu *c, KvmVcpuCtrl *ctrl, uint16_t asid)
{
    for (unsigned s = 0; s < HWMMU_MAX_PCID_SLOTS; ++s) {
        ShadowRootSlot *sl = &c->slots[s];
        if (!sl->valid || (sl->key.mode_flags & (1u << 4))) continue;
        uint16_t ttbr0_asid = (uint16_t)((sl->key.ttbr0_key >> 48) & 0xffffu);
        uint16_t ttbr1_asid = (uint16_t)((sl->key.ttbr1_key >> 48) & 0xffffu);
        int touched = 0;
        uint64_t *pml4 = pt_gpa_to_va(sl->pml4_gpa);
        if (ttbr0_asid == asid) {
            for (unsigned i = 0; i < 256u; ++i) {
                uint64_t e = pml4[i];
                if ((e & PTE_P) && !(e & PTE_PS))
                    free_shadow_subtree(c, e & PTE_ADDR_MASK, 2);
                pml4[i] = 0;
            }
            touched = 1;
        }
        if (ttbr1_asid == asid) {
            for (unsigned i = 384u; i < 512u; ++i) {
                uint64_t e = pml4[i];
                if ((e & PTE_P) && !(e & PTE_PS))
                    free_shadow_subtree(c, e & PTE_ADDR_MASK, 2);
                pml4[i] = 0;
            }
            touched = 1;
        }
        if (touched) {
            do_invpcid(1u, sl->pcid, 0u);
            ctrl->stat_invpcid_ops++;
        }
    }
}

/* Write-protect any mapped 4K/2M shadow entry matching physical page pa_page (for LDXR). */
static void apply_excl_wp_pa(MonitorCpu *c, KvmVcpuCtrl *ctrl, uint64_t pa_page)
{
    if (!__atomic_load_n(&vm_global()->excl_wp_active, __ATOMIC_ACQUIRE))
        return;
    /* Fast safe strategy: if exclusive WP is armed on a PA, scan active slot(s) or drop
     * writable bit on any shadow PTE mapping pa_page. Because LDXR conflicts are rare and
     * active slots are small, walking valid PML4s is bounded, or if >4 slots active we can
     * simply drop PTE_RW on matching entries across valid roots. */
    const uint64_t target_pa = pa_page & ~0xfffULL;
    const uint64_t target_2m = pa_page & ~0x1fffffULL;
    for (unsigned s = 0; s < HWMMU_MAX_PCID_SLOTS; ++s) {
        ShadowRootSlot *sl = &c->slots[s];
        if (!sl->valid) continue;
        uint64_t *pml4 = pt_gpa_to_va(sl->pml4_gpa);
        int flushed_slot = 0;
        for (unsigned i4 = 0; i4 < 512u; ++i4) {
            if (i4 >= 256u && i4 < 384u) continue;
            if (!(pml4[i4] & PTE_P)) continue;
            uint64_t *pdpt = pt_gpa_to_va(pml4[i4] & PTE_ADDR_MASK);
            for (unsigned i3 = 0; i3 < 512u; ++i3) {
                if (!(pdpt[i3] & PTE_P) || (pdpt[i3] & PTE_PS)) continue;
                uint64_t *pd = pt_gpa_to_va(pdpt[i3] & PTE_ADDR_MASK);
                for (unsigned i2 = 0; i2 < 512u; ++i2) {
                    uint64_t pde = pd[i2];
                    if (!(pde & PTE_P)) continue;
                    if (pde & PTE_PS) {
                        if ((pde & PTE_ADDR_MASK) == target_2m && (pde & PTE_RW)) {
                            /* Drop 2M huge PDE so next access splits into 4K with WP */
                            pd[i2] = 0;
                            flushed_slot = 1;
                        }
                        continue;
                    }
                    uint64_t *pt = pt_gpa_to_va(pde & PTE_ADDR_MASK);
                    for (unsigned i1 = 0; i1 < 512u; ++i1) {
                        uint64_t pte = pt[i1];
                        if ((pte & PTE_P) && (pte & PTE_RW) &&
                            (pte & PTE_ADDR_MASK) == target_pa) {
                            pt[i1] = (pte & ~PTE_RW) | PTE_EXCL_WP;
                            flushed_slot = 1;
                        }
                    }
                }
            }
        }
        if (flushed_slot) {
            do_invpcid(1u, sl->pcid, 0u);
            ctrl->stat_invpcid_ops++;
        }
    }
}

static void sync_mmu_commands(MonitorCpu *c, KvmVcpuCtrl *ctrl)
{
    if (ctrl->tlbi_full_pending) {
        ctrl->tlbi_full_pending = 0;
        ctrl->tlbi_cmd_count = 0;
        ctrl->dbg_rst_src[1]++;
        reset_all_shadow_roots(c, ctrl);
        return;
    }
    uint32_t n = ctrl->tlbi_cmd_count;
    if (n == 0)
        return;
    if (n > HWMMU_MAX_TLBI_CMDS)
        n = HWMMU_MAX_TLBI_CMDS;
    for (uint32_t i = 0; i < n; ++i) {
        const HwMmuTlbiCmd *cmd = &ctrl->tlbi_cmds[i];
        switch (cmd->kind) {
        case HWMMU_TLBI_FULL:
            ctrl->dbg_rst_src[2]++;
            reset_all_shadow_roots(c, ctrl);
            break;
        case HWMMU_TLBI_VA:
            apply_tlbi_va(c, ctrl, cmd->va, cmd->page_shift, cmd->asid);
            break;
        case HWMMU_TLBI_ASID:
            apply_tlbi_asid(c, ctrl, cmd->asid);
            break;
        case HWMMU_TLBI_RANGE: {
            uint32_t cnt = cmd->count;
            if (cnt > 512u) {
                ctrl->dbg_rst_src[3]++;
                reset_all_shadow_roots(c, ctrl);
            } else {
                uint64_t step = 1ULL << (cmd->page_shift >= 12u ? cmd->page_shift : 12u);
                for (uint32_t k = 0; k < cnt; ++k)
                    apply_tlbi_va(c, ctrl, cmd->va + (uint64_t)k * step, cmd->page_shift,
                                  cmd->asid);
            }
            break;
        }
        case HWMMU_TLBI_WP_PA_ADD:
            apply_excl_wp_pa(c, ctrl, cmd->va);
            break;
        default:
            break;
        }
    }
    ctrl->tlbi_cmd_count = 0;
}

/* ---- Guest RAM Region Lookup & Exclusive WP Check --------------------------------- */
static int find_ram_region(const KvmVmGlobal *g, uint64_t pa, uint64_t size, int *readonly_out)
{
    uint32_t n = g->num_ram_regions;
    if (n > HWMMU_MAX_RAM_REGIONS)
        n = HWMMU_MAX_RAM_REGIONS;
    for (uint32_t i = 0; i < n; ++i) {
        const HwMmuRamRegion *r = &g->ram_regions[i];
        if (pa >= r->base && (pa - r->base) + size <= r->size) {
            if (readonly_out)
                *readonly_out = r->readonly != 0 ? 1 : 0;
            return 1;
        }
    }
    return 0;
}

static int pa_is_excl_wp(const KvmVmGlobal *g, uint64_t pa_base, uint64_t size)
{
    if (!__atomic_load_n(&g->excl_wp_active, __ATOMIC_ACQUIRE))
        return 0;
    uint32_t n = __atomic_load_n(&g->excl_wp_count, __ATOMIC_ACQUIRE);
    if (n > HWMMU_MAX_EXCL_WP_PAGES)
        n = HWMMU_MAX_EXCL_WP_PAGES;
    const uint64_t pa_end = pa_base + size;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t wp = g->excl_wp_pa_pages[i] & ~0xfffULL;
        if (wp >= pa_base && wp < pa_end)
            return 1;
    }
    return 0;
}

static int read_guest_phys_u64(const KvmVmGlobal *g, uint64_t pa, uint64_t *out)
{
    if (pa + 8ULL > HWMMU_PHYS_IDENT_LIMIT)
        return 0;
    if (!find_ram_region(g, pa, 8ULL, NULL))
        return 0;
    const volatile uint64_t *p = (const volatile uint64_t *)(uintptr_t)(HWMMU_PHYS_IDENT_VA_BASE + pa);
    *out = *p;
    return 1;
}

/* ---- Exact AArch64 Stage-1 Page Table Walker + Apple SPRR / GXF ------------------- */
/* Exact 1:1 port of P2Engine::Impl::sprr_decode_prot & eval_stage1_perms (p2.cpp:3153). */
typedef struct SprrProt {
    int read_ok;
    int write_ok;
    int exec_ok;
} SprrProt;

static SprrProt sprr_decode_prot(uint64_t sprr_perm, unsigned sprr_idx, int is_guarded)
{
    const unsigned attr = (unsigned)((sprr_perm >> ((sprr_idx & 0xfu) * 4u)) & 0xfu);
    SprrProt prot = { 0, 0, 0 };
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

static void eval_stage1_perms(const KvmVcpuCtrl *ctrl, int af, int ap_readonly, int ap_user,
                              int uxn, int pxn, int el0, int *read_ok, int *write_ok, int *exec_ok)
{
    const int guarded = el0 ? (ctrl->guarded_el0 != 0) : (ctrl->guarded_el1 != 0);
    if (el0 && guarded && ctrl->gl0_permissive) {
        *read_ok = af;
        *write_ok = af;
        *exec_ok = af;
        return;
    }
    if ((ctrl->sprr_config_el1 & 1ULL) != 0) {
        const unsigned ap = ((unsigned)ap_readonly << 1) | (unsigned)ap_user;
        const unsigned sprr_idx = ((ap << 2) | ((unsigned)uxn << 1) | (unsigned)pxn) & 0xfu;
        const uint64_t sprr_perm = el0 ? ctrl->sprr_uperm_el0 : ctrl->sprr_uperm_el1;
        SprrProt sp = sprr_decode_prot(sprr_perm, sprr_idx, guarded);
        *read_ok = af && sp.read_ok;
        *write_ok = af && sp.write_ok;
        *exec_ok = af && sp.exec_ok;
        return;
    }
    const int user_rw = ap_user && !ap_readonly;
    const int pan_denied = !el0 && ((ctrl->pstate & AARCH64_PSTATE_PAN) != 0) && ap_user;
    *read_ok = af && (!el0 || ap_user) && !pan_denied;
    *write_ok = af && !ap_readonly && (!el0 || ap_user) && !pan_denied;
    const int xn = el0 ? uxn : (pxn || user_rw);
    *exec_ok = af && !xn;
}

static uint64_t mask_width(unsigned bits)
{
    return bits >= 64u ? ~0ULL : ((1ULL << bits) - 1ULL);
}

static unsigned granule_shift_for(uint64_t tcr, int use_ttbr1)
{
    if (!use_ttbr1) {
        unsigned tg0 = (unsigned)((tcr >> 14) & 3u);
        if (tg0 == 2u) return 14u; /* 16 KiB */
        if (tg0 == 1u) return 16u; /* 64 KiB */
        return 12u;                /* 4 KiB */
    }
    unsigned tg1 = (unsigned)((tcr >> 30) & 3u);
    if (tg1 == 1u) return 14u; /* 16 KiB */
    if (tg1 == 3u) return 16u; /* 64 KiB */
    return 12u;                /* 4 KiB */
}

static int start_level_for(unsigned va_bits, unsigned page_shift, unsigned index_bits)
{
    unsigned bits_above_page = va_bits - page_shift;
    unsigned levels = (bits_above_page + index_bits - 1u) / index_bits;
    int first = 4 - (int)levels;
    return first < 0 ? 0 : first;
}

static uint64_t root_table_base_mask(unsigned va_bits, int first_level, unsigned page_shift,
                                     unsigned index_bits)
{
    unsigned shift = page_shift + (unsigned)(3 - first_level) * index_bits;
    unsigned top_bits = va_bits > shift ? va_bits - shift : 0u;
    if (top_bits > index_bits) top_bits = index_bits;
    unsigned align_shift = top_bits + 3u;
    if (align_shift < 4u) align_shift = 4u;
    return ~((1ULL << align_shift) - 1ULL);
}

typedef struct WalkResult {
    uint64_t pa;
    uint64_t map_size; /* 4K, 16K, 64K, 2M, 32M, 1G, etc. */
    int      read_ok;
    int      write_ok;
    int      exec_ok;
    uint64_t leaf_table_pa; /* L3 table GPA when leaf_level == 3 */
    int      leaf_level;
    unsigned leaf_ps;
    int      leaf_el0;
} WalkResult;

static int walk_guest_stage1(const KvmVmGlobal *g, const KvmVcpuCtrl *ctrl, uint64_t va,
                             int is_write, WalkResult *out)
{
    /* Flat mode (SCTLR_EL1.M == 0): 1:1 VA == PA */
    if ((ctrl->sctlr_el1 & 1ULL) == 0) {
        out->pa = va;
        out->map_size = 4096ULL;
        out->read_ok = 1;
        out->write_ok = 1;
        out->exec_ok = 1;
        out->leaf_table_pa = 0;
        out->leaf_level = 0;
        out->leaf_ps = 12u;
        out->leaf_el0 = (ctrl->mmu_mode == 3u) ? 1 : 0;
        return 1;
    }

    const int use_ttbr1 = ((va >> 55) & 1ULL) != 0;
    const uint64_t tcr = ctrl->tcr_el1;
    const unsigned page_shift = granule_shift_for(tcr, use_ttbr1);
    const unsigned raw_tsz = (unsigned)((tcr >> (use_ttbr1 ? 16 : 0)) & 0x3fu);
    const unsigned min_tsz = (page_shift == 16u) ? 12u : 16u;
    const unsigned max_tsz = (page_shift == 16u) ? 47u : 48u;
    if (raw_tsz < min_tsz || raw_tsz > max_tsz)
        return 0;
    const int epd = ((tcr >> (use_ttbr1 ? 23 : 7)) & 1ULL) != 0;
    const int e0pd = ((tcr >> (use_ttbr1 ? 56 : 55)) & 1ULL) != 0;
    const int el0 = (ctrl->mmu_mode == 3u) ? 1 : 0;
    if (epd || (e0pd && el0))
        return 0;

    const unsigned va_bits = 64u - raw_tsz;
    if (va_bits < 64u && (va >> va_bits) != (use_ttbr1 ? mask_width(64u - va_bits) : 0ULL))
        return 0;

    static const unsigned kPamax[7] = { 32u, 36u, 40u, 42u, 44u, 48u, 52u };
    unsigned ips = (unsigned)((tcr >> 32) & 7u);
    unsigned outputsize = kPamax[ips > 6u ? 6u : ips];
    if (page_shift != 16u && outputsize > 48u)
        outputsize = 48u;

    uint64_t table = (use_ttbr1 ? ctrl->ttbr1_el1 : ctrl->ttbr0_el1) & 0x0000ffffffffffffULL;
    if (outputsize < 48u && (table >> outputsize) != 0ULL)
        return 0;

    const unsigned index_bits = page_shift - 3u;
    const uint64_t page_mask = mask_width(page_shift);
    const int first = start_level_for(va_bits, page_shift, index_bits);
    table &= root_table_base_mask(va_bits, first, page_shift, index_bits);

    for (int level = first; level <= 3; ++level) {
        const unsigned shift = page_shift + (unsigned)(3 - level) * index_bits;
        unsigned walk_bits = index_bits;
        if (level == first && va_bits < shift + index_bits)
            walk_bits = va_bits > shift ? va_bits - shift : 0u;
        const uint64_t idx = (va >> shift) & mask_width(walk_bits);
        uint64_t desc = 0;
        if (!read_guest_phys_u64(g, table + idx * 8ULL, &desc))
            return 0;
        if ((desc & 1ULL) == 0)
            return 0;
        const int is_block = (desc & 3ULL) == 1ULL;
        const int is_table = (desc & 3ULL) == 3ULL;
        const int block_ok = (page_shift == 12u)
                                 ? (level == 1 || level == 2)
                                 : (level == 2 || (level == 1 && (tcr & AARCH64_TCR_DS) != 0));
        int valid = 0;
        uint64_t result_pa = 0;
        uint64_t map_size = 1ULL << page_shift;
        if (level == 3) {
            if (!is_table) return 0;
            result_pa = (desc & 0x0000ffffffffffffULL & ~page_mask) | (va & page_mask);
            valid = 1;
            out->leaf_table_pa = table;
        } else if (is_block && block_ok) {
            const uint64_t bmask = mask_width(shift);
            result_pa = (desc & 0x0000ffffffffffffULL & ~bmask) | (va & bmask);
            map_size = 1ULL << shift;
            valid = 1;
        } else if (!is_table) {
            return 0;
        }

        if (valid) {
            const int af = (desc & (1ULL << 10)) != 0;
            const int ap_ro = (desc & (1ULL << 7)) != 0;
            const int ap_u = (desc & (1ULL << 6)) != 0;
            const int uxn = (desc & (1ULL << 54)) != 0;
            const int pxn = (desc & (1ULL << 53)) != 0;
            int rok = 0, wok = 0, xok = 0;
            eval_stage1_perms(ctrl, af, ap_ro, ap_u, uxn, pxn, el0, &rok, &wok, &xok);
            if (!af) return 0;
            if (is_write && !wok) return 0;
            if (!is_write && !rok) return 0;
            out->pa = result_pa;
            out->map_size = map_size;
            out->read_ok = rok;
            out->write_ok = wok;
            out->exec_ok = xok;
            out->leaf_level = level;
            out->leaf_ps = page_shift;
            out->leaf_el0 = el0;
            if (level != 3) out->leaf_table_pa = 0;
            return 1;
        }
        table = desc & 0x0000ffffffffffffULL & ~page_mask;
    }
    return 0;
}

/* Validate and insert a cross-ASID shared code entry into the current epoch's
 * CompactL1.  Called from Ring-3 via INT 0x80 HWMMU_SYS_VALIDATE_CODE with the
 * target pc, the cached expected guest physical page and the native fast_code
 * pointer/instruction count.  The live guest stage-1 mapping must still be
 * executable and map pc to the same physical page; only then is the L1 slot
 * installed under the current active epoch.  Returns fn on success, 0 on miss. */
static uint64_t hwmmu_validate_shared_code(KvmVcpuCtrl *ctrl, uint64_t pc,
                                           uint64_t expected_pa_page,
                                           uint64_t fn, uint64_t insns)
{
    ctrl->dbg_sh_attempts++;
    if (fn == 0 || (pc & 3ULL) != 0) {
        ctrl->dbg_sh_fail_fn++;
        return 0;
    }
    WalkResult wr;
    if (!walk_guest_stage1(vm_global(), ctrl, pc & ~0xfffULL, 0, &wr)) {
        ctrl->dbg_sh_fail_walk++;
        return 0;
    }
    if (!wr.exec_ok) {
        ctrl->dbg_sh_fail_exec++;
        return 0;
    }
    if ((wr.pa & ~0xfffULL) != (expected_pa_page & ~0xfffULL)) {
        ctrl->dbg_sh_fail_pa++;
        return 0;
    }
    uint8_t *base = (uint8_t *)ctrl - HWMMU_OFF_CTRL;
    uint64_t ep = *(volatile uint64_t *)(base + HWMMU_OFF_CHAIN_STATE);
    if (((pc >> 55) & 1ULL) != 0)
        ep = *(volatile uint64_t *)(base + HWMMU_OFF_CHAIN_STATE + 56u);
    {
        const unsigned high = ((pc >> 55) & 1ULL) != 0 ? 1u : 0u;
        const unsigned grp = (ctrl->mmu_mode == 3u) ? 2u : 0u;
        const uint64_t allowed = ctrl->chain_epochs[grp + high];
        if (ep == 0 || ep == 0x9E3779B97F4A7C15ULL || ep != allowed) {
            ctrl->dbg_sh_fail_epoch++;
            return 0;
        }
    }
    const uint64_t idx = ((pc >> 2) ^ (pc >> 16)) & (HWMMU_SHARED_SETS - 1u);
    HwMmuL1Slot *set = (HwMmuL1Slot *)(base + HWMMU_OFF_COMPACT_L1 +
                                       (idx << HWMMU_L1_STRIDE_SHIFT));
    HwMmuL1Slot *slot = NULL;
    HwMmuL1Slot *empty = NULL;
    HwMmuL1Slot *other = NULL;
    for (unsigned w = 0; w < HWMMU_L1_WAYS; ++w) {
        HwMmuL1Slot *s = &set[w];
        if (s->key_va == pc && s->key_epoch == ep) {
            slot = s;
            break;
        }
        if (empty == NULL && (s->key_epoch == 0 || s->key_va == 0))
            empty = s;
        else if (other == NULL && s->key_epoch != ep)
            other = s;
    }
    if (slot == NULL) {
        slot = (empty != NULL) ? empty : other;
        if (slot == NULL) {
            ctrl->dbg_sh_fail_l1++;
            return fn;
        }
        slot->key_va = pc;
        slot->key_epoch = ep;
    }
    slot->kvm_fast_va = fn;
    slot->insns = insns;
    ctrl->dbg_sh_ok++;
    return fn;
}

/* ---- Shadow Page-Table Insertion (4x4K or 16x2M Huge PDEs) ------------------------ */
static uint64_t *ensure_next_table(MonitorCpu *c, KvmVcpuCtrl *ctrl, uint64_t *parent_entry)
{
    uint64_t e = *parent_entry;
    if ((e & PTE_P) && !(e & PTE_PS))
        return pt_gpa_to_va(e & PTE_ADDR_MASK);
    uint64_t new_gpa = alloc_pt_page(c, ctrl);
    if (new_gpa == 0)
        return NULL;
    *parent_entry = new_gpa | PTE_P | PTE_RW | PTE_US;
    if ((e & PTE_P) && (e & PTE_PS) && c->active_slot >= 0) {
        do_invpcid(1u, c->slots[c->active_slot].pcid, 0u);
        ctrl->stat_invpcid_ops++;
    }
    return pt_gpa_to_va(new_gpa);
}

static int install_shadow_4k_batch(MonitorCpu *c, KvmVcpuCtrl *ctrl, uint64_t root_gpa,
                                   uint64_t va_base, uint64_t pa_base, unsigned n_4k,
                                   int write_ok, int is_present_pf, uint64_t fault_va)
{
    const KvmVmGlobal *g = vm_global();
    const uint16_t active_pcid = c->slots[c->active_slot].pcid;
    uint64_t *pml4 = pt_gpa_to_va(root_gpa);
    for (unsigned i = 0; i < n_4k; ++i) {
        uint64_t va = va_base + ((uint64_t)i << 12);
        uint64_t pa = pa_base + ((uint64_t)i << 12);
        unsigned i4 = (unsigned)((va >> 39) & 0x1ffu);
        unsigned i3 = (unsigned)((va >> 30) & 0x1ffu);
        unsigned i2 = (unsigned)((va >> 21) & 0x1ffu);
        unsigned i1 = (unsigned)((va >> 12) & 0x1ffu);

        uint64_t *pdpt = ensure_next_table(c, ctrl, &pml4[i4]);
        if (!pdpt) return 0;
        uint64_t *pd = ensure_next_table(c, ctrl, &pdpt[i3]);
        if (!pd) return 0;
        /* If an existing 2M huge PDE occupies pd[i2], replace it with a 4K PT */
        if ((pd[i2] & PTE_P) && (pd[i2] & PTE_PS)) {
            pd[i2] = 0;
            if (c->active_slot >= 0) {
                do_invpcid(1u, active_pcid, 0u);
                ctrl->stat_invpcid_ops++;
            }
        }
        uint64_t *pt = ensure_next_table(c, ctrl, &pd[i2]);
        if (!pt) return 0;

        int excl_wp = pa_is_excl_wp(g, pa, 4096ULL);
        uint64_t flags = PTE_P | PTE_US | PTE_NX;
        if (write_ok && !excl_wp)
            flags |= PTE_RW;
        else if (write_ok && excl_wp)
            flags |= PTE_EXCL_WP;
        const uint64_t old_pte = pt[i1];
        const uint64_t new_pte = (pa & PTE_ADDR_MASK) | flags;
        pt[i1] = new_pte;
        if ((old_pte & PTE_P) && old_pte != new_pte)
            invlpg_va(va);
    }
    if (is_present_pf)
        invlpg_va(fault_va);
    ctrl->stat_pf_filled_4k += n_4k;
    return 1;
}

static int install_shadow_2m_batch(MonitorCpu *c, KvmVcpuCtrl *ctrl, uint64_t root_gpa,
                                   uint64_t va_base, uint64_t pa_base, unsigned n_2m,
                                   int write_ok, int is_present_pf, uint64_t fault_va)
{
    uint64_t *pml4 = pt_gpa_to_va(root_gpa);
    int mapped_fault_slice = 0;
    uint64_t fault_2m = fault_va & ~0x1fffffULL;
    for (unsigned i = 0; i < n_2m; ++i) {
        uint64_t va = va_base + ((uint64_t)i << 21);
        uint64_t pa = pa_base + ((uint64_t)i << 21);
        unsigned i4 = (unsigned)((va >> 39) & 0x1ffu);
        unsigned i3 = (unsigned)((va >> 30) & 0x1ffu);
        unsigned i2 = (unsigned)((va >> 21) & 0x1ffu);

        uint64_t *pdpt = ensure_next_table(c, ctrl, &pml4[i4]);
        if (!pdpt) return 0;
        uint64_t *pd = ensure_next_table(c, ctrl, &pdpt[i3]);
        if (!pd) return 0;

        /* Do not overwrite an existing 4K page table (e.g. split for exclusive WP) */
        if ((pd[i2] & PTE_P) && !(pd[i2] & PTE_PS))
            continue;
        uint64_t flags = PTE_P | PTE_US | PTE_PS | PTE_NX | (write_ok ? PTE_RW : 0ULL);
        const uint64_t old_pde = pd[i2];
        const uint64_t new_pde = (pa & 0x000fffffffe00000ULL) | flags;
        pd[i2] = new_pde;
        if ((old_pde & PTE_P) && old_pde != new_pde)
            invlpg_va(va);
        if (va == fault_2m)
            mapped_fault_slice = 1;
    }
    if (!mapped_fault_slice)
        return 0; /* Fall back to 4K fill for the already-split 2M slice */
    if (is_present_pf)
        invlpg_va(fault_va);
    ctrl->stat_pf_filled_2m += n_2m;
    return 1;
}

/* ---- HwMmuExTable Binary Search --------------------------------------------------- */
static uint64_t lookup_ex_table(const KvmVmGlobal *g, uint64_t rip)
{
    if (rip < HWMMU_JIT_VA_BASE)
        return 0;
    uint64_t rel = rip - HWMMU_JIT_VA_BASE;
    if (rel > 0xffffffffULL)
        return 0;
    uint32_t target = (uint32_t)rel;
    uint32_t n = __atomic_load_n(&g->ex_table_count, __ATOMIC_ACQUIRE);
    if (n > HWMMU_EXTABLE_MAX_ENTRIES)
        n = (uint32_t)HWMMU_EXTABLE_MAX_ENTRIES;
    const HwMmuExEntry *tbl = (const HwMmuExEntry *)(uintptr_t)HWMMU_EXTABLE_VA_BASE;
    for (;;) {
        uint32_t s1 = __atomic_load_n(&g->ex_table_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u)
            continue;
        uint32_t cnt = __atomic_load_n(&g->ex_table_count, __ATOMIC_ACQUIRE);
        if (cnt > HWMMU_EXTABLE_MAX_ENTRIES)
            cnt = (uint32_t)HWMMU_EXTABLE_MAX_ENTRIES;
        uint32_t lo = 0, hi = cnt;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            if (tbl[mid].hot_rip_off < target)
                lo = mid + 1u;
            else
                hi = mid;
        }
        uint64_t res = 0;
        if (lo < cnt && tbl[lo].hot_rip_off == target)
            res = HWMMU_JIT_VA_BASE + (uint64_t)tbl[lo].cold_stub_off;
        uint32_t s2 = __atomic_load_n(&g->ex_table_seq, __ATOMIC_ACQUIRE);
        if (s1 == s2 && (s2 & 1u) == 0)
            return res;
    }
}

static void fatal_exit_to_host(MonitorCpu *c, KvmVcpuCtrl *ctrl, const TrapFrame *f, uint64_t cr2)
{
    ctrl->exit_reason = HWMMU_EXIT_FATAL;
    ctrl->fault_kind = (ctrl->stat_fatal_dbg0 != 0ULL)
                           ? (uint32_t)(ctrl->stat_fatal_dbg0 & 0xffULL)
                           : HWMMU_FAULT_UNHANDLED;
    ctrl->fault_va = cr2;
    ctrl->fault_rip = f->rip;
    ctrl->fault_err = f->err;
    ctrl->stat_last_vec = f->vec;
    ctrl->stat_last_cr2 = cr2;
    ctrl->stat_last_rip = f->rip;
    ctrl->stat_last_err = f->err;
    ctrl->stat_last_rsp = f->rsp;
    if (c->in_ring3) {
        c->in_ring3 = 0u;
        monitor_return_to_ring0(c->ring0_resume_rsp);
    }
    for (;;) {
        outb(HWMMU_IO_EXIT_PORT, (uint8_t)HWMMU_EXIT_FATAL);
    }
}

static void redirect_or_fatal(MonitorCpu *c, KvmVcpuCtrl *ctrl, TrapFrame *f, uint64_t cr2,
                              uint32_t fault_kind)
{
    c->same_pf_streak = 0u;
    const KvmVmGlobal *g = vm_global();
    uint64_t cold_rip = lookup_ex_table(g, f->rip);
    if (cold_rip != 0) {
        ctrl->fault_va = cr2;
        ctrl->fault_rip = f->rip;
        ctrl->fault_err = f->err;
        ctrl->fault_kind = fault_kind;
        f->rip = cold_rip;
        if (fault_kind == HWMMU_FAULT_GP_TBI)
            ctrl->stat_gp_redirect++;
        else
            ctrl->stat_pf_redirect++;
        return; /* IRETQ directly to cold_abort_stub! */
    }
    ctrl->stat_fatal_dbg0 = 0x100ULL | (uint64_t)fault_kind;
    ctrl->stat_fatal_dbg1 = (uint64_t)c->same_pf_streak;
    fatal_exit_to_host(c, ctrl, f, cr2);
}

/* Check if faulting PTE has PTE_EXCL_WP set.
 * Returns: 0 = not WP, 1 = actively WP (must redirect), 2 = stale WP restored in Ring-0 (0 VM-Exit!). */
static int handle_pte_excl_wp(const KvmVmGlobal *g, uint64_t root_gpa, uint64_t va)
{
    const uint64_t *pml4 = pt_gpa_to_va(root_gpa);
    unsigned i4 = (unsigned)((va >> 39) & 0x1ffu);
    if (!(pml4[i4] & PTE_P)) return 0;
    const uint64_t *pdpt = pt_gpa_to_va(pml4[i4] & PTE_ADDR_MASK);
    unsigned i3 = (unsigned)((va >> 30) & 0x1ffu);
    if (!(pdpt[i3] & PTE_P) || (pdpt[i3] & PTE_PS)) return 0;
    const uint64_t *pd = pt_gpa_to_va(pdpt[i3] & PTE_ADDR_MASK);
    unsigned i2 = (unsigned)((va >> 21) & 0x1ffu);
    if (!(pd[i2] & PTE_P) || (pd[i2] & PTE_PS)) return 0;
    uint64_t *pt = pt_gpa_to_va(pd[i2] & PTE_ADDR_MASK);
    unsigned i1 = (unsigned)((va >> 12) & 0x1ffu);
    uint64_t pte = pt[i1];
    if ((pte & (PTE_P | PTE_EXCL_WP)) != (PTE_P | PTE_EXCL_WP))
        return 0;
    uint64_t pa = pte & PTE_ADDR_MASK;
    if (!pa_is_excl_wp(g, pa, 4096ULL)) {
        /* Exclusive reservation already completed via STXR/CLREX: restore RW in Ring-0! */
        pt[i1] = (pte & ~PTE_EXCL_WP) | PTE_RW;
        invlpg_va(va);
        return 2;
    }
    return 1;
}

/* Aggregate 2M-aligned contiguous uniform 16K/4K/64K L3 pages into one 2M shadow PDE. */
static int install_shadow_2m_aggregate(MonitorCpu *c, KvmVcpuCtrl *ctrl, uint64_t root_gpa,
                                       uint64_t fault_va, const WalkResult *wr, int ro_ram,
                                       int is_present_pf)
{
    const KvmVmGlobal *g = vm_global();
    if (wr->leaf_level != 3 || wr->leaf_table_pa == 0) return 0;
    const unsigned ps = wr->leaf_ps;
    if (ps != 12u && ps != 14u && ps != 16u) return 0;
    const uint64_t page_mask = (1ULL << ps) - 1ULL;
    if ((wr->pa & 0x1fffffULL) != (fault_va & 0x1fffffULL)) return 0;
    const uint64_t va2m = fault_va & ~0x1fffffULL;
    const uint64_t pa2m = wr->pa & ~0x1fffffULL;
    const unsigned entries = (unsigned)((2ULL << 20) >> ps);
    const unsigned index_bits = ps - 3u;
    const unsigned idx0 = (unsigned)((va2m >> ps) & ((1ULL << index_bits) - 1ULL));
    if ((idx0 & (entries - 1u)) != 0 || idx0 + entries > (1u << index_bits)) return 0;
    const int want_w = wr->write_ok ? 1 : 0;
    for (unsigned i = 0; i < entries; ++i) {
        const uint64_t va_i = va2m + ((uint64_t)i << ps);
        uint64_t desc = 0;
        if (!read_guest_phys_u64(g, wr->leaf_table_pa + ((uint64_t)(idx0 + i) << 3), &desc))
            return 0;
        if ((desc & 3ULL) != 3ULL) return 0;
        const int af = (desc & (1ULL << 10)) != 0;
        if (!af) return 0;
        const uint64_t pa_i = (desc & 0x0000ffffffffffffULL & ~page_mask) | (va_i & page_mask);
        if (pa_i != pa2m + ((uint64_t)i << ps)) return 0;
        int rok = 0, wok = 0, xok = 0;
        eval_stage1_perms(ctrl, af, (int)((desc >> 7) & 1ULL), (int)((desc >> 6) & 1ULL),
                          (int)((desc >> 54) & 1ULL), (int)((desc >> 53) & 1ULL),
                          wr->leaf_el0, &rok, &wok, &xok);
        if (!rok) return 0;
        if ((wok ? 1 : 0) != want_w) return 0;
    }
    int blk_ro = 0;
    if (!find_ram_region(g, pa2m, 2ULL << 20, &blk_ro)) return 0;
    if ((blk_ro ? 1 : 0) != (ro_ram ? 1 : 0)) return 0;
    if (pa_is_excl_wp(g, pa2m, 2ULL << 20)) return 0;

    uint64_t *pml4 = pt_gpa_to_va(root_gpa);
    const unsigned i4 = (unsigned)((va2m >> 39) & 0x1ffu);
    const unsigned i3 = (unsigned)((va2m >> 30) & 0x1ffu);
    const unsigned i2 = (unsigned)((va2m >> 21) & 0x1ffu);
    uint64_t *pdpt = ensure_next_table(c, ctrl, &pml4[i4]);
    if (!pdpt) return 0;
    uint64_t *pd = ensure_next_table(c, ctrl, &pdpt[i3]);
    if (!pd) return 0;
    const uint64_t old = pd[i2];
    const int old_present = (old & PTE_P) != 0;
    const int old_4k_pt = old_present && !(old & PTE_PS);
    const uint64_t new_pde = (pa2m & 0x000fffffffe00000ULL) |
                             PTE_P | PTE_US | PTE_PS | PTE_NX | (want_w ? PTE_RW : 0ULL);
    pd[i2] = new_pde;
    if (old_4k_pt) {
        /* The old 4K PT may have up to 512 distinct TLB entries; drop the whole PCID. */
        do_invpcid(1u, c->slots[c->active_slot].pcid, 0u);
        ctrl->stat_invpcid_ops++;
        free_pt_page(c, old & PTE_ADDR_MASK);
    } else {
        if (is_present_pf) invlpg_va(fault_va);
        if (old_present && old != new_pde) invlpg_va(va2m);
    }
    ctrl->stat_pf_filled_2m += 1;
    return 1;
}

/* ---- Trap Handlers (called from monitor_entry.S) ---------------------------------- */
static void monitor_handle_pf_impl(TrapFrame *f, uint64_t cr2)
{
    MonitorCpu *c = cur_mcpu();
    KvmVcpuCtrl *ctrl = cur_ctrl();
    ctrl->stat_pf_total++;

    if (f->rip == c->last_pf_rip && cr2 == c->last_pf_cr2 && f->err == c->last_pf_err) {
        if (++c->same_pf_streak >= 8u) {
            ctrl->stat_fatal_dbg0 = 0x201ULL;
            ctrl->stat_fatal_dbg1 = (uint64_t)c->same_pf_streak;
            fatal_exit_to_host(c, ctrl, f, cr2);
        }
    } else {
        c->last_pf_rip = f->rip;
        c->last_pf_cr2 = cr2;
        c->last_pf_err = f->err;
        c->same_pf_streak = 0u;
    }

    /* Fault from Ring-0 or instruction fetch fault: always fatal */
    if (!(f->err & PF_ERR_U) || (f->err & PF_ERR_I)) {
        ctrl->stat_fatal_dbg0 = 0x202ULL;
        ctrl->stat_fatal_dbg1 = f->err;
        fatal_exit_to_host(c, ctrl, f, cr2);
    }

    const unsigned pml4_idx = (unsigned)((cr2 >> 39) & 0x1ffu);
    if (pml4_idx >= 256u && pml4_idx < 384u) {
        redirect_or_fatal(c, ctrl, f, cr2, HWMMU_FAULT_PF_RESERVED);
        return;
    }

    const int is_write = (f->err & PF_ERR_W) != 0;
    const int is_present = (f->err & PF_ERR_P) != 0;

    if (c->active_slot < 0)
        select_pcid_cr3(c, ctrl);
    uint64_t root_gpa = c->slots[c->active_slot].pml4_gpa;

    const KvmVmGlobal *g = vm_global();
    /* Exclusive monitor write-protect hit: if reservation is still active, redirect to
     * cold_abort_stub for exact xlt_excl_invalidate(); if already finished, restore RW in Ring-0! */
    if (is_present && is_write) {
        int wp = handle_pte_excl_wp(g, root_gpa, cr2);
        if (wp == 2) {
            c->same_pf_streak = 0u;
            return;
        }
        if (wp == 1) {
            redirect_or_fatal(c, ctrl, f, cr2, HWMMU_FAULT_PF_EXCL_WP);
            return;
        }
    }

    WalkResult wr;
    if (!walk_guest_stage1(g, ctrl, cr2, is_write, &wr)) {
        ctrl->stat_fatal_dbg2 = 0ULL;
        ctrl->stat_fatal_dbg3 = 0x10000ULL | (uint64_t)(is_write & 1) |
                                ((uint64_t)(is_present & 1) << 1);
        redirect_or_fatal(c, ctrl, f, cr2, HWMMU_FAULT_PF_ABORT);
        return;
    }

    /* Check host-backed RAM region (MMIO or unmapped PA must NOT be shadow-mapped!) */
    int ro_ram = 0;
    if (!find_ram_region(g, wr.pa & ~0xfffULL, 4096ULL, &ro_ram)) {
        ctrl->stat_fatal_dbg2 = wr.pa;
        ctrl->stat_fatal_dbg3 = 0x20000ULL | wr.map_size;
        redirect_or_fatal(c, ctrl, f, cr2, HWMMU_FAULT_PF_MMIO);
        return;
    }
    if (ro_ram) {
        if (is_write) {
            ctrl->stat_fatal_dbg2 = wr.pa;
            ctrl->stat_fatal_dbg3 = 0x30000ULL | wr.map_size;
            redirect_or_fatal(c, ctrl, f, cr2, HWMMU_FAULT_PF_RO_RAM);
            return;
        }
        wr.write_ok = 0;
    }

    /* Attempt 2 MiB hugepage batch fill for 32 MiB (16K L2) or 2 MiB (4K L2) blocks */
    int filled = 0;
    for (int attempt = 0; attempt < 2 && !filled; ++attempt) {
        root_gpa = c->slots[c->active_slot].pml4_gpa;
        if (wr.map_size >= (2ULL << 20)) {
            const uint64_t blk_sz = wr.map_size > (32ULL << 20) ? (32ULL << 20) : wr.map_size;
            const uint64_t va_blk = cr2 & ~(blk_sz - 1ULL);
            const uint64_t pa_blk = wr.pa & ~(blk_sz - 1ULL);
            int blk_ro = 0;
            if (find_ram_region(g, pa_blk, blk_sz, &blk_ro) && blk_ro == ro_ram &&
                !pa_is_excl_wp(g, pa_blk, blk_sz)) {
                unsigned n2m = (unsigned)(blk_sz >> 21);
                filled = install_shadow_2m_batch(c, ctrl, root_gpa, va_blk, pa_blk, n2m,
                                                 wr.write_ok, is_present, cr2);
                if (filled)
                    break;
            }
        }
        if (!filled) {
            filled = install_shadow_2m_aggregate(c, ctrl, root_gpa, cr2, &wr, ro_ram,
                                                 is_present);
            if (filled)
                break;
        }

        /* Otherwise fill 4x4K (for 16K/64K page) or 1x4K (for 4K page / flat mode) */
        unsigned batch_4k = (wr.map_size >= 16384ULL) ? 4u : 1u;
        uint64_t batch_bytes = (uint64_t)batch_4k << 12;
        uint64_t va_base = cr2 & ~(batch_bytes - 1ULL);
        uint64_t pa_base = wr.pa & ~(batch_bytes - 1ULL);
        int batch_ro = 0;
        if (batch_4k > 1u &&
            (!find_ram_region(g, pa_base, batch_bytes, &batch_ro) || batch_ro != ro_ram)) {
            batch_4k = 1u;
            va_base = cr2 & ~0xfffULL;
            pa_base = wr.pa & ~0xfffULL;
        }
        /* If faulting 4K page itself is exclusive-WP and this is a write, redirect! */
        if (is_write && pa_is_excl_wp(g, wr.pa & ~0xfffULL, 4096ULL)) {
            ctrl->stat_fatal_dbg2 = wr.pa;
            ctrl->stat_fatal_dbg3 = 0x40000ULL | wr.map_size;
            redirect_or_fatal(c, ctrl, f, cr2, HWMMU_FAULT_PF_EXCL_WP);
            return;
        }
        filled = install_shadow_4k_batch(c, ctrl, root_gpa, va_base, pa_base, batch_4k,
                                         wr.write_ok, is_present, cr2);
        if (!filled) {
            /* Shadow PT pool full: reset & re-select active PCID root and retry once */
            ctrl->dbg_rst_src[0]++;
            reset_all_shadow_roots(c, ctrl);
            select_pcid_cr3(c, ctrl);
        }
    }

    if (!filled) {
        ctrl->stat_fatal_dbg0 = 0x203ULL;
        ctrl->stat_fatal_dbg1 = (uint64_t)c->same_pf_streak;
        ctrl->stat_fatal_dbg2 = wr.pa;
        ctrl->stat_fatal_dbg3 = ((uint64_t)wr.map_size << 32) |
                                ((uint64_t)(wr.write_ok & 1) << 1) |
                                (uint64_t)(wr.read_ok & 1) | ((uint64_t)(ro_ram & 1) << 2);
        ctrl->stat_fatal_dbg4 = (uint64_t)c->pt_bump_next;
        fatal_exit_to_host(c, ctrl, f, cr2);
    }
    c->same_pf_streak = 0u;
}

void monitor_handle_pf(TrapFrame *f, uint64_t cr2)
{
    KvmVcpuCtrl *ctrl = cur_ctrl();
    const uint64_t t0 = mon_rdtsc();
    monitor_handle_pf_impl(f, cr2);
    ctrl->dbg_pf_cnt++;
    ctrl->dbg_pf_tsc += mon_rdtsc() - t0;
}

void monitor_handle_gp(TrapFrame *f)
{
    MonitorCpu *c = cur_mcpu();
    KvmVcpuCtrl *ctrl = cur_ctrl();
    /* Ring-3 #GP(0) on non-canonical TBI pointer: redirect via HwMmuExTable to cold stub! */
    if ((f->cs & 3u) == 3u && f->err == 0ULL) {
        redirect_or_fatal(c, ctrl, f, 0ULL, HWMMU_FAULT_GP_TBI);
        return;
    }
    fatal_exit_to_host(c, ctrl, f, 0ULL);
}

void monitor_handle_unexpected(TrapFrame *f)
{
    MonitorCpu *c = cur_mcpu();
    KvmVcpuCtrl *ctrl = cur_ctrl();
    fatal_exit_to_host(c, ctrl, f, 0ULL);
}

void monitor_handle_int80(TrapFrame *f)
{
    MonitorCpu *c = cur_mcpu();
    KvmVcpuCtrl *ctrl = cur_ctrl();
    const uint64_t t0 = mon_rdtsc();
    const uint32_t op = (uint32_t)f->rax;
    if (op == HWMMU_SYS_EXIT_HOST) {
        ctrl->dbg_exit_int80_cnt++;
        ctrl->exit_reason = f->rdi;
        ctrl->exit_next_pc = f->rsi;
        monitor_return_to_ring0(c->ring0_resume_rsp);
    } else if (op == HWMMU_SYS_SWITCH_VIEW) {
        select_pcid_cr3(c, ctrl);
        ctrl->dbg_int80_cnt++;
        ctrl->dbg_int80_tsc += mon_rdtsc() - t0;
        return; /* IRETQ directly back to Ring-3 (0 VM-Exit!) */
    } else if (op == HWMMU_SYS_INVPCID) {
        const uint32_t kind = (uint32_t)f->rdi;
        if (kind == HWMMU_TLBI_FULL) {
            ctrl->dbg_rst_src[4]++;
            reset_all_shadow_roots(c, ctrl);
            select_pcid_cr3(c, ctrl);
        } else if (kind == HWMMU_TLBI_VA) {
            uint64_t ps = f->r8;
            if (ps != 12u && ps != 14u && ps != 16u) ps = 14u;
            apply_tlbi_va(c, ctrl, f->rsi, (unsigned)ps, (uint16_t)f->rdx);
        } else if (kind == HWMMU_TLBI_ASID) {
            apply_tlbi_asid(c, ctrl, (uint16_t)f->rdx);
        } else if (kind == HWMMU_TLBI_RANGE_SPAN) {
            apply_tlbi_range(c, ctrl, f->rsi, f->rdx, (uint16_t)f->r8);
        }
        ctrl->dbg_int80_cnt++;
        ctrl->dbg_int80_tsc += mon_rdtsc() - t0;
        return; /* IRETQ directly back to Ring-3 (0 VM-Exit!) */
    } else if (op == HWMMU_SYS_VEC) {
        ctrl->stat_vec_calls++;
        hwmmu_vec_dispatch((uint64_t *)(uintptr_t)(f->r15 + HWMMU_OFF_VEC_SCRATCH),
                           (uint64_t *)(uintptr_t)f->r15,
                           (uint8_t *)(uintptr_t)(f->r15 + HWMMU_OFF_VEC_MEMBUF));
        ctrl->dbg_int80_cnt++;
        ctrl->dbg_int80_tsc += mon_rdtsc() - t0;
        return; /* IRETQ directly back to Ring-3 (0 VM-Exit!) */
    } else if (op == HWMMU_SYS_AT) {
        hwmmu_at_dispatch(ctrl, f->rsi, f->rdx);
        ctrl->dbg_int80_cnt++;
        ctrl->dbg_int80_tsc += mon_rdtsc() - t0;
        return; /* IRETQ directly back to Ring-3 (0 VM-Exit!) */
    } else if (op == HWMMU_SYS_VALIDATE_CODE) {
        f->rax = hwmmu_validate_shared_code(ctrl, f->rdi, f->rsi, f->rdx, f->rcx);
        ctrl->dbg_int80_cnt++;
        ctrl->dbg_int80_tsc += mon_rdtsc() - t0;
        return; /* IRETQ directly back to Ring-3 (0 VM-Exit!) */
    } else if (op == HWMMU_SYS_TRANSLATE) {
        WalkResult wr;
        uint64_t pa = ~0ULL;
        if (walk_guest_stage1(vm_global(), ctrl, f->rdi & ~0xfffULL, 0, &wr))
            pa = wr.pa & ~0xfffULL;
        f->rax = pa;
        ctrl->dbg_int80_cnt++;
        ctrl->dbg_int80_tsc += mon_rdtsc() - t0;
        return; /* IRETQ directly back to Ring-3 (0 VM-Exit!) */
    }
    fatal_exit_to_host(c, ctrl, f, 0ULL);
}

/* ---- Main Ring-0 Loop (persists across KVM_EXIT_IO with 0 KVM_SET_REGS!) ---------- */
void monitor_main(uint64_t vcpu_id_arg)
{
    uint32_t vcpu_id = (uint32_t)vcpu_id_arg;
    if (vcpu_id >= HWMMU_MAX_VCPUS)
        vcpu_id = 0;
    KvmVcpuCtrl *ctrl = cur_ctrl();
    ctrl->vcpu_id = vcpu_id;
    /* Export Ring-3 callable helper entry points into this vCPU's shared slab. */
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE) =
        (uint64_t)(uintptr_t)&hwmmu_vec_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 8u) =
        (uint64_t)(uintptr_t)&hwmmu_cntvct_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 16u) =
        (uint64_t)(uintptr_t)&hwmmu_msr_spsel_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 24u) =
        (uint64_t)(uintptr_t)&hwmmu_cntv_ctl_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 32u) =
        (uint64_t)(uintptr_t)&hwmmu_msr_cntv_tval_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 40u) =
        (uint64_t)(uintptr_t)&hwmmu_pacga_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 48u) =
        (uint64_t)(uintptr_t)&hwmmu_ic_ivau_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 56u) =
        (uint64_t)(uintptr_t)&hwmmu_ic_iallu_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 64u) =
        (uint64_t)(uintptr_t)&hwmmu_svc_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 72u) =
        (uint64_t)(uintptr_t)&hwmmu_eret_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 80u) =
        (uint64_t)(uintptr_t)&hwmmu_genter_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 88u) =
        (uint64_t)(uintptr_t)&hwmmu_gexit_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 96u) =
        (uint64_t)(uintptr_t)&hwmmu_tlbi_dispatch;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 104u) =
        (uint64_t)(uintptr_t)&xlt_fp_binary;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 112u) =
        (uint64_t)(uintptr_t)&xlt_fp_unary;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 120u) =
        (uint64_t)(uintptr_t)&xlt_fp_minmax;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 128u) =
        (uint64_t)(uintptr_t)&xlt_fp_round;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 136u) =
        (uint64_t)(uintptr_t)&xlt_fp_compare;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 144u) =
        (uint64_t)(uintptr_t)&xlt_fp_fma;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 152u) =
        (uint64_t)(uintptr_t)&xlt_fp_from_fixed;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 160u) =
        (uint64_t)(uintptr_t)&xlt_fp_to_fixed;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 168u) =
        (uint64_t)(uintptr_t)&xlt_fp_to_int_rmode;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 176u) =
        (uint64_t)(uintptr_t)&xlt_fp_fjcvtzs;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 184u) =
        (uint64_t)(uintptr_t)&xlt_fp_convert;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 192u) =
        (uint64_t)(uintptr_t)&xlt_fp_fmov_imm;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 200u) =
        (uint64_t)(uintptr_t)&xlt_fp_take_flags;
    *(uint64_t *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_HCALL_TABLE + 208u) =
        (uint64_t)(uintptr_t)&hwmmu_fpsr_or;

    MonitorCpu *c = &g_cpus[vcpu_id];
    init_cpu_descriptors(c, vcpu_id);

    /* Initial handshake to host: Ring-0 monitor is ready! */
    ctrl->exit_reason = HWMMU_EXIT_READY;
    outb(HWMMU_IO_EXIT_PORT, (uint8_t)HWMMU_EXIT_READY);

    for (;;) {
        const uint64_t loop_t0 = mon_rdtsc();
        sync_mmu_commands(c, ctrl);
        select_pcid_cr3(c, ctrl);
        ctrl->dbg_loop_tsc += mon_rdtsc() - loop_t0;
        ctrl->fault_kind = HWMMU_FAULT_NONE;
        c->same_pf_streak = 0u;
        c->in_ring3 = 1u;
        const uint64_t r3_t0 = mon_rdtsc();
        monitor_enter_ring3(&c->ring0_resume_rsp, ctrl->entry_rip, ctrl->entry_rsp,
                            ctrl->entry_r15, ctrl->entry_arg0);
        ctrl->stat_mon_ring3_tsc += mon_rdtsc() - r3_t0;
        c->in_ring3 = 0u;
        ctrl->stat_vm_exits++;
        outb(HWMMU_IO_EXIT_PORT, (uint8_t)(ctrl->exit_reason & 0xffu));
    }
}
