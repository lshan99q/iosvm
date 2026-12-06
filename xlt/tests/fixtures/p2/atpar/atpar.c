// SPDX-License-Identifier: MIT
/* P2 AT/PAR_EL1 fixture: stage-1 translations reported through PAR_EL1, no exceptions.
 *
 * Layout (4 KiB granule, 39-bit VA, EL1&0 regime):
 *   0x40080000  identity block, Normal WB, attr0, SH=3      -> S1E1R success
 *   0x40200000  identity block, Normal WB, attr0, SH=3      -> S1E1W success
 *   0x09000000  Device nGnRnE block, attr1                  -> S1E1R success, SH forced 2
 *   0x80080000  L3 page -> 0x40200000, read-only (AP[2])     -> S1E1R ok, S1E1W perm fault
 *   0x80081000  L3 page -> 0x40300000, EL0 RW (AP[1])       -> S1E0R ok, S1E1R ok
 *   0x90000000  unmapped L3 entry                            -> translation fault level 3
 */
#include <stdint.h>

#define UART_BASE 0x09000000ULL
#define UART_DR 0x00ULL
#define UART_FR 0x18ULL
#define UART_IBRD 0x24ULL
#define UART_FBRD 0x28ULL
#define UART_LCRH 0x2cULL
#define UART_CR 0x30ULL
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
    while (*s != '\0')
        uart_putc(*s++);
}

static void uart_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    uart_puts("0x");
    for (int i = 60; i >= 0; i -= 4)
        uart_putc(digits[(value >> i) & 0xf]);
}

static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2_low[512] __attribute__((aligned(4096)));
static uint64_t l2_high[512] __attribute__((aligned(4096)));
static uint64_t l3_alias[512] __attribute__((aligned(4096)));
static uint64_t l3_unmapped[512] __attribute__((aligned(4096)));

#define RAM_PA 0x40000000ULL
#define ALIAS_VA 0x80080000ULL
#define UNMAPPED_VA 0x90000000ULL

extern char vector_table[];
extern char _start[];

void fault_handler_c(uint64_t esr, uint64_t far, uint64_t elr)
{
    (void)esr;
    (void)far;
    (void)elr;
    uart_puts("unexpected-exception\n");
}

#define NORMAL_BLOCK(pa) ((pa) | 0x701ULL)
#define NORMAL_PAGE(pa) ((pa) | 0x703ULL)
#define DEVICE_BLOCK(pa) ((pa) | 0x405ULL)
#define TABLE(pa) (((uint64_t)(pa)) | 0x3ULL)

static void mmu_setup(void)
{
    l1[0] = TABLE(l2_low);
    l1[1] = TABLE(l2_low); /* 0x40000000-0x7fffffff shares l2_low */
    l1[2] = TABLE(l2_high); /* 0x80000000-0xbfffffff includes the alias */

    l2_low[(0x09000000ULL >> 21) & 0x1ff] = DEVICE_BLOCK(0x09000000ULL);
    l2_low[(RAM_PA >> 21) & 0x1ff] = NORMAL_BLOCK(RAM_PA);        /* 0x40000000 2 MiB */
    l2_low[(0x40200000ULL >> 21) & 0x1ff] = NORMAL_BLOCK(0x40200000ULL);

    l2_high[0] = TABLE(l3_alias);
    l3_alias[(ALIAS_VA >> 12) & 0x1ff] = NORMAL_PAGE(0x40200000ULL);          /* RO */
    l3_alias[(ALIAS_VA >> 12) & 0x1ff] |= (1ULL << 7);                        /* AP[2] RO */
    l3_alias[((ALIAS_VA + 0x1000) >> 12) & 0x1ff] =
        NORMAL_PAGE(0x40300000ULL) | (1ULL << 6);                            /* EL0 RW */
    /* UNMAPPED_VA's L3 table entry is left invalid.  The L2 entry maps it to a
     * table so the walk reaches level 3 and reports a translation fault there. */
    l2_high[(UNMAPPED_VA >> 21) & 0x1ff] = TABLE(l3_unmapped); /* all entries invalid */

    uint64_t tcr = 25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (25ULL << 16) |
                   (3ULL << 30) | (2ULL << 32);

    __asm__ volatile("msr mair_el1, %0" ::"r"(0xffULL));
    __asm__ volatile("msr tcr_el1, %0" ::"r"(tcr));
    __asm__ volatile("msr ttbr0_el1, %0" ::"r"((uint64_t)l1));
    __asm__ volatile("msr ttbr1_el1, %0" ::"r"(0ULL));
    __asm__ volatile("msr vbar_el1, %0" ::"r"((uint64_t)vector_table));
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("tlbi vmalle1" ::: "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");

    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12);
    __asm__ volatile("msr sctlr_el1, %0" ::"r"(sctlr));
    __asm__ volatile("isb" ::: "memory");
}

static uint64_t par_read(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, par_el1" : "=r"(v));
    return v;
}

static void report(const char *name, uint64_t par, uint64_t reg)
{
    uart_puts(name);
    uart_puts(" par=");
    uart_hex(par);
    uart_puts(" reg=");
    uart_hex(reg);
    uart_putc('\n');
}

static void psci_system_off(void)
{
    register uint64_t x0 __asm__("x0") = 0x84000008ULL;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
}

int main(void)
{
    uart_init();
    mmu_setup();

    uart_puts("par-reset par=");
    uart_hex(par_read());
    uart_putc('\n');

    uint64_t reg = 0x1234;

    __asm__ volatile("at s1e1r, %0" ::"r"(0x40080000ULL));
    report("s1e1r-code", par_read(), reg);

    __asm__ volatile("at s1e1r, %0" ::"r"(0x40200000ULL));
    report("s1e1r-rw", par_read(), reg);

    __asm__ volatile("at s1e1w, %0" ::"r"(0x40200000ULL));
    report("s1e1w-rw", par_read(), reg);

    __asm__ volatile("at s1e1r, %0" ::"r"(ALIAS_VA));
    report("s1e1r-ro-page", par_read(), reg);

    __asm__ volatile("at s1e1w, %0" ::"r"(ALIAS_VA));
    report("s1e1w-ro-page", par_read(), reg);

    __asm__ volatile("at s1e0r, %0" ::"r"(ALIAS_VA + 0x1000));
    report("s1e0r-user-page", par_read(), reg);

    __asm__ volatile("at s1e0r, %0" ::"r"(ALIAS_VA));
    report("s1e0r-ro-page", par_read(), reg);

    __asm__ volatile("at s1e1r, %0" ::"r"(0x09000000ULL));
    report("s1e1r-device", par_read(), reg);

    __asm__ volatile("at s1e1r, %0" ::"r"(UNMAPPED_VA));
    report("s1e1r-unmapped", par_read(), reg);

    /* Two translations back to back: the second must replace the first, and a repeat of
     * the first must reproduce the same encoding. */
    __asm__ volatile("at s1e1r, %0" ::"r"(ALIAS_VA));
    const uint64_t first = par_read();
    __asm__ volatile("at s1e1r, %0" ::"r"(0x40080000ULL));
    const uint64_t second = par_read();
    __asm__ volatile("at s1e1r, %0" ::"r"(ALIAS_VA));
    const uint64_t third = par_read();
    report("consecutive-a", first, reg);
    report("consecutive-b", second, reg);
    report("consecutive-a2", third, reg);

    /* AT must not modify the address register. */
    register uint64_t x9 __asm__("x9") = 0x80080000ULL;
    __asm__ volatile("at s1e1r, %0" : "+r"(x9));
    report("s1e1r-gpr", par_read(), x9);

    /* PAR_EL1 is writable and MRS returns the last written value. */
    const uint64_t marker = 0x0000123456789abcULL;
    __asm__ volatile("msr par_el1, %0" ::"r"(marker));
    uart_puts("par-write par=");
    uart_hex(par_read());
    uart_putc('\n');

    psci_system_off();
    for (;;)
        __asm__ volatile("wfe");
}
