// SPDX-License-Identifier: MIT
/* P2.1 negative coverage: unmapped instruction fetch, MMIO device access and SCTLR.M toggling. */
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

/* Stage-1 tables: 4 KiB granule, EL1 only (same layout as the P2.1 fixture). */
static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2_uart[512] __attribute__((aligned(4096)));
static uint64_t l2_ram[512] __attribute__((aligned(4096)));
static uint64_t l2_alias[512] __attribute__((aligned(4096)));
static uint64_t l3_alias[512] __attribute__((aligned(4096)));

#define DATA1_PA 0x40200000ULL
#define DATA2_PA 0x40300000ULL
#define ALIAS_VA 0x80080000ULL

#define NORMAL_BLOCK(pa) ((pa) | 0x701ULL)
#define NORMAL_PAGE(pa) ((pa) | 0x703ULL)
#define DEVICE_BLOCK(pa) ((pa) | 0x405ULL)
#define TABLE(pa) (((uint64_t)(pa)) | 0x3ULL)

extern char vector_table[];
void fault_handler_c(uint64_t esr, uint64_t far, uint64_t elr);

volatile uint64_t g_recover_elr;
static volatile uint64_t g_if_esr;
static volatile uint64_t g_if_far;
static volatile uint64_t g_if_elr;

static uint64_t read_sctlr(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(v));
    return v;
}

static void write_sctlr(uint64_t v)
{
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(v));
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
}

/* Instruction aborts are redirected to g_recover_elr; data aborts would be a failure. */
void fault_handler_c(uint64_t esr, uint64_t far, uint64_t elr)
{
    uint64_t ec = esr >> 26;

    if (ec == 0x21 || ec == 0x20) {
        g_if_esr = esr;
        g_if_far = far;
        g_if_elr = elr;
        __asm__ volatile("msr elr_el1, %0" :: "r"(g_recover_elr));
        return;
    }

    g_if_esr = esr;
    g_if_far = far;
    g_if_elr = elr;
    __asm__ volatile("msr elr_el1, %0" :: "r"(g_recover_elr));
}

static void mmu_setup(void)
{
    l1[0] = TABLE(l2_uart);
    l1[1] = TABLE(l2_ram);
    l1[2] = TABLE(l2_alias);

    l2_uart[(0x09000000ULL >> 21) & 0x1ff] = DEVICE_BLOCK(0x09000000ULL);
    l2_ram[0] = NORMAL_BLOCK(0x40000000ULL);
    l2_ram[1] = NORMAL_BLOCK(0x40200000ULL);
    l2_ram[2] = NORMAL_BLOCK(0x40400000ULL);

    l2_alias[0] = TABLE(l3_alias);
    l3_alias[(ALIAS_VA >> 12) & 0x1ff] = NORMAL_PAGE(DATA1_PA);

    uint64_t tcr = 25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (2ULL << 32);

    __asm__ volatile("msr mair_el1, %0" :: "r"(0xffULL));
    __asm__ volatile("msr tcr_el1, %0" :: "r"(tcr));
    __asm__ volatile("msr ttbr0_el1, %0" :: "r"((uint64_t)l1));
    __asm__ volatile("msr vbar_el1, %0" :: "r"((uint64_t)vector_table));
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("tlbi vmalle1" ::: "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("isb" ::: "memory");

    uint64_t sctlr = read_sctlr();
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12);
    write_sctlr(sctlr);
}

static void psci_system_off(void)
{
    register uint64_t x0 __asm__("x0") = 0x84000008ULL;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}

extern void ifetch_probe(void);

int main(void)
{
    uart_init();
    uart_puts("xlt-p2.1-neg-start\n");

    mmu_setup();

    *(volatile uint64_t *)(uintptr_t)DATA1_PA = 0x1111111111111111ULL;
    *(volatile uint64_t *)(uintptr_t)DATA2_PA = 0x2222222222222222ULL;

    uint64_t alias1 = *(volatile uint64_t *)(uintptr_t)ALIAS_VA;
    uart_puts("alias1=");
    uart_hex(alias1);
    uart_puts("\n");

    /* (a) Branch into an unmapped VA: instruction abort, recovered by the vector handler. */
    ifetch_probe();
    uart_puts("ifetch: esr=");
    uart_hex(g_if_esr);
    uart_puts(" far=");
    uart_hex(g_if_far);
    uart_puts(" elr=");
    uart_hex(g_if_elr);
    uart_puts("\n");

    /* (b) PL011 through the device mapping: status load + data store. */
    uint32_t fr = MMIO32(UART_BASE + UART_FR);
    MMIO32(UART_BASE + UART_DR) = (uint32_t)'M';
    uart_puts("mmio: fr=");
    uart_hex(fr);
    uart_puts("\n");

    /* (c) Disable SCTLR.M, rewrite the alias translation, re-enable without a TLBI. */
    uint64_t sctlr_off = read_sctlr() & ~1ULL;
    write_sctlr(sctlr_off);
    l3_alias[(ALIAS_VA >> 12) & 0x1ff] = NORMAL_PAGE(DATA2_PA);
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t phys = *(volatile uint64_t *)(uintptr_t)DATA1_PA;
    write_sctlr(read_sctlr() | 1ULL);
    uint64_t alias2 = *(volatile uint64_t *)(uintptr_t)ALIAS_VA;

    uart_puts("sctlr: phys=");
    uart_hex(phys);
    uart_puts(" alias2=");
    uart_hex(alias2);
    uart_puts("\n");

    if (alias1 == 0x1111111111111111ULL && (g_if_esr >> 26) == 0x21 &&
        phys == 0x1111111111111111ULL && alias2 == 0x2222222222222222ULL) {
        uart_puts("xlt-p2.1-neg-ok\n");
    } else {
        uart_puts("xlt-p2.1-neg-fail\n");
    }

    psci_system_off();
    return 0;
}
