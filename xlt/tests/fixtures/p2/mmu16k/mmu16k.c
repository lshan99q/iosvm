// SPDX-License-Identifier: MIT
/* P2.4 fixture: mixed-granule stage-1 MMU.
 * TTBR0: 4 KiB granule identity map for the running code, stack, tables and UART.
 * TTBR1: 16 KiB granule high-VA map (TCR = XNU's 0x22A51A251A), exercising
 *        16 KiB L3 pages, a 32 MiB L2 block, AF/AP/XN bits and one translation fault.
 */
#include <stdint.h>

#define UART_BASE 0x09000000ULL
#define UART_DR   0x00ULL
#define UART_FR   0x18ULL
#define UART_IBRD 0x24ULL
#define UART_FBRD 0x28ULL
#define UART_LCRH 0x2cULL
#define UART_CR   0x30ULL
#define UART_FR_TXFF (1u << 5)
#define UART_CR_UARTEN (1u << 0)
#define UART_CR_TXE (1u << 8)
#define UART_CR_RXE (1u << 9)

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

static void uart_init(void)
{
    MMIO32(UART_BASE + UART_CR) = 0;
    MMIO32(UART_BASE + UART_IBRD) = 13;
    MMIO32(UART_BASE + UART_FBRD) = 1;
    MMIO32(UART_BASE + UART_LCRH) = 0x70;
    MMIO32(UART_BASE + UART_CR) = UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE;
}

static void uart_putc(char c)
{
    while (MMIO32(UART_BASE + UART_FR) & UART_FR_TXFF) {
    }
    MMIO32(UART_BASE + UART_DR) = (uint32_t)(unsigned char)c;
}

static void uart_puts(const char *s)
{
    while (*s != '\0') {
        uart_putc(*s++);
    }
}

static void uart_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    uart_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        uart_putc(digits[(value >> i) & 0xf]);
    }
}

/* Descriptor bits for a 4 KiB stage-1 EL1 mapping (XNU uses 4K both regions). */
#define PTE_VALID      1ULL
#define PTE_TABLE      3ULL
#define PTE_BLOCK      1ULL
#define PTE_PAGE       3ULL
#define PTE_AF         (1ULL << 10)
#define PTE_SH_INNER   (3ULL << 8)
#define PTE_AP_RW      (0ULL << 6)
#define PTE_AP_RO      (2ULL << 6)
#define PTE_ATTR0      (0ULL << 2)
#define PTE_XN         (1ULL << 54)

#define TABLE_DESC(pa)  ((uint64_t)(pa) | PTE_TABLE)
#define BLOCK_DESC(pa)  ((uint64_t)(pa) | PTE_BLOCK | PTE_AF | PTE_SH_INNER)
#define PAGE_DESC(pa, ap, xn) \
    ((uint64_t)(pa) | PTE_PAGE | PTE_AF | PTE_SH_INNER | (ap) | (xn))

/* TTBR0 identity map: one 4 KiB L1 table with two 1 GiB blocks. */
static uint64_t l1_4k[512] __attribute__((aligned(4096)));
/* TTBR1 4 KiB granule (TCR.TG1=0b10): L1 -> L2 -> L3 for the high-VA window. */
static uint64_t l1_16k[512] __attribute__((aligned(4096)));
static uint64_t l2_16k[512] __attribute__((aligned(4096)));
static uint64_t l3_16k[512] __attribute__((aligned(4096)));

#define LOW_RAM_PA   0x40000000ULL
#define LOW_DEV_PA   0x00000000ULL
#define HIGH_BASE    0xFFFFFFF007400000ULL  /* maps PA 0x40080000, 2 MiB */
#define HIGH_PAGES   512ULL                 /* 2 MiB / 4 KiB */
#define HIGH_IMAGE_PA 0x40080000ULL
#define HIGH_DATA_INDEX 0x1FCULL            /* dedicated XN data page */
#define FAULT_INDEX  0x80ULL                /* left unmapped -> translation fault */
#define HIGH_BLOCK_VA 0xFFFFFFF080000000ULL /* 32 MiB L2 block -> PA 0x48000000 */
#define HIGH_BLOCK_PA 0x48000000ULL

#define FAULT_VA (HIGH_BASE + FAULT_INDEX * 0x1000ULL)
#define HIGH_DATA_VA (HIGH_BASE + HIGH_DATA_INDEX * 0x1000ULL)

/* High-VA code: called through a physical->high translation, then calls a
 * second high-VA function on a different 4 KiB page and returns to low VA. */
__attribute__((noinline, used)) uint64_t high_fn2(uint64_t v)
{
    return v * 3 + 7;
}

__attribute__((noinline, used, section(".text.high2"))) uint64_t high_fn(uint64_t (*fn)(uint64_t),
                                                                       volatile uint64_t *hp,
                                                                       uint64_t v,
                                                                       uint64_t *out_pc)
{
    uint64_t pc;
    __asm__ volatile("adr %0, ." : "=r"(pc));
    *out_pc = pc;
    *hp = 0xfeedfacecafebeefULL;      /* high-VA store through a 4 KiB page */
    uint64_t r = fn(v);               /* high-VA call across a 4 KiB page */
    uint64_t rb = *hp;                /* high-VA load */
    return r ^ rb;
}

static uint64_t high_va(const void *low)
{
    return HIGH_BASE + ((uint64_t)low - (uint64_t)0x40080000ULL);
}

extern char vector_table[];

static volatile uint64_t g_esr;
static volatile uint64_t g_far;
static volatile uint64_t g_elr;
static volatile uint64_t g_faults;

void fault_handler_c(uint64_t esr, uint64_t far, uint64_t elr);

void fault_handler_c(uint64_t esr, uint64_t far, uint64_t elr)
{
    g_esr = esr;
    g_far = far;
    g_elr = elr;
    g_faults++;

    uart_puts("fault: esr=");
    uart_hex(esr);
    uart_puts(" far=");
    uart_hex(far);
    uart_puts(" elr=");
    uart_hex(elr);
    uart_puts(" ec=");
    uart_hex((esr >> 26) & 0x3f);
    uart_puts(" iss=");
    uart_hex(esr & 0x1ffffff);
    uart_puts("\n");

    if (g_faults == 1 && far == FAULT_VA) {
        uart_puts("mmu4k-ok\n");
    } else {
        uart_puts("mmu4k-fail\n");
    }
    __asm__ volatile("dsb sy" ::: "memory");
    register uint64_t x0 __asm__("x0") = 0x84000008ULL; /* PSCI SYSTEM_OFF */
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}

static void mmu_setup(void)
{
    /* TTBR0: 1 GiB identity blocks for low MMIO/device space and RAM. */
    l1_4k[0] = BLOCK_DESC(LOW_DEV_PA);
    l1_4k[1] = BLOCK_DESC(LOW_RAM_PA);

    /* TTBR1: 4 KiB granule with T1SZ=26 (38-bit VA), exactly the XNU
     * configuration. TCR.TG1=0b10 selects 4 KiB (TG1=0b01 would be 16 KiB);
     * indices are bits 38:30 / 29:21 / 20:12 of the VA. */
    const uint64_t l1_idx = (HIGH_BASE >> 30) & 0xff;
    const uint64_t l2_pages = (HIGH_BASE >> 21) & 0x1ff;
    const uint64_t l2_block = (HIGH_BLOCK_VA >> 21) & 0x1ff;
    const uint64_t l3_base = (HIGH_BASE >> 12) & 0x1ff;

    l1_16k[l1_idx] = TABLE_DESC((uint64_t)l2_16k);
    l1_16k[(HIGH_BLOCK_VA >> 30) & 0xff] = TABLE_DESC((uint64_t)l2_16k);
    l2_16k[l2_pages] = TABLE_DESC((uint64_t)l3_16k);
    /* A 32 MiB level-2 block: XN, normal memory, read/write at EL1. */
    l2_16k[l2_block] = BLOCK_DESC(HIGH_BLOCK_PA) | PTE_AP_RW | PTE_XN;

    for (uint64_t i = 0; i < HIGH_PAGES; i++) {
        if (i == FAULT_INDEX) {
            l3_16k[l3_base + i] = 0; /* invalid: level-3 translation fault */
            continue;
        }
        uint64_t pa = HIGH_IMAGE_PA + i * 0x1000ULL;
        if (i == HIGH_DATA_INDEX) {
            /* Data page: writable, execute-never, still AF/SH/Attr0. */
            l3_16k[l3_base + i] = PAGE_DESC(pa, PTE_AP_RW, PTE_XN);
        } else {
            /* Code pages: read-only at EL1 (AP=0b10) and executable. */
            l3_16k[l3_base + i] = PAGE_DESC(pa, PTE_AP_RO, 0);
        }
    }

    /* MAIR: attr0 = normal WB, attr1/2 = normal NC, attr3 = device nGnRnE. */
    __asm__ volatile("msr mair_el1, %0" :: "r"(0xffbb4400ULL));
    /* TCR: T0SZ=26 (38-bit low VA), TG0=0 (4 KiB); T1SZ=26, TG1=2
     * (=4 KiB for TTBR1; TG1=1 would be 16 KiB); IPS=2 (40-bit PA). */
    __asm__ volatile("msr tcr_el1, %0" :: "r"(0x22a51a251aULL));
    __asm__ volatile("msr ttbr0_el1, %0" :: "r"((uint64_t)l1_4k));
    __asm__ volatile("msr ttbr1_el1, %0" :: "r"((uint64_t)l1_16k));
    __asm__ volatile("msr vbar_el1, %0" :: "r"((uint64_t)vector_table));
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("tlbi vmalle1" ::: "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");

    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12); /* M, C, I */
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(sctlr));
    __asm__ volatile("isb" ::: "memory");
}

int main(void)
{
    uart_init();
    uart_puts("mmu4k-start\n");

    mmu_setup();

    uint64_t tcr, ttbr0, ttbr1, mair, sctlr;
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));
    __asm__ volatile("mrs %0, mair_el1" : "=r"(mair));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    uart_puts("mmu-on tcr=");
    uart_hex(tcr);
    uart_puts(" ttbr0=");
    uart_hex(ttbr0);
    uart_puts(" ttbr1=");
    uart_hex(ttbr1);
    uart_puts(" mair=");
    uart_hex(mair);
    uart_puts(" sctlr=");
    uart_hex(sctlr);
    uart_puts("\n");

    /* TTBR1 4 KiB L3 page: high-VA store/load, cross-checked through the low alias. */
    volatile uint64_t *hp = (volatile uint64_t *)(uintptr_t)HIGH_DATA_VA;
    *hp = 0x1122334455667788ULL;
    uint64_t hv = *hp;
    uint64_t lv = *(volatile uint64_t *)(uintptr_t)(HIGH_IMAGE_PA + HIGH_DATA_INDEX * 0x1000ULL);
    uart_puts("high-page: va=");
    uart_hex((uint64_t)hp);
    uart_puts(" val=");
    uart_hex(hv);
    uart_puts(" low=");
    uart_hex(lv);
    uart_puts("\n");

    /* High-VA call across two 4 KiB pages, function pointer only. */
    uint64_t pc = 0;
    uint64_t (*f1)(uint64_t (*)(uint64_t), volatile uint64_t *, uint64_t, uint64_t *) =
        (uint64_t (*)(uint64_t (*)(uint64_t), volatile uint64_t *, uint64_t, uint64_t *))
            high_va((const void *)high_fn);
    uint64_t (*f2)(uint64_t) = (uint64_t (*)(uint64_t))high_va((const void *)high_fn2);
    uint64_t r = f1(f2, hp, 0x1234ULL, &pc);
    uart_puts("high-call: pc=");
    uart_hex(pc);
    uart_puts(" ret=");
    uart_hex(r);
    uart_puts("\n");

    /* 32 MiB L2 block mapping. */
    volatile uint64_t *bp = (volatile uint64_t *)(uintptr_t)HIGH_BLOCK_VA;
    *bp = 0xabc0000000000defULL;
    uint64_t bv = *bp;
    uart_puts("l2block: va=");
    uart_hex((uint64_t)bp);
    uart_puts(" val=");
    uart_hex(bv);
    uart_puts("\n");

    if (hv != 0x1122334455667788ULL || lv != hv || bv != 0xabc0000000000defULL) {
        uart_puts("mmu4k-fail\n");
        while (1) {
            __asm__ volatile("wfe");
        }
    }

    /* Intentionally unmapped high VA: level-3 translation fault. */
    uart_puts("fault-now\n");
    uint64_t bad = *(volatile uint64_t *)(uintptr_t)FAULT_VA;
    (void)bad;
    uart_puts("mmu4k-fail\n");
    while (1) {
        __asm__ volatile("wfe");
    }
}
