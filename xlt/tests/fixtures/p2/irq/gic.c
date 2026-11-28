// SPDX-License-Identifier: MIT
/* P2.3 fixture: GICv3 + EL1 physical timer PPI 30 + self SGI 0, deterministic oracle. */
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

#define GICD_BASE 0x08000000ULL
#define GICD_CTLR 0x0000ULL
#define GICD_TYPER 0x0004ULL
#define GICR_BASE 0x080A0000ULL
#define GICR_CTLR 0x0000ULL
#define GICR_WAKER 0x0014ULL
#define GICR_SGI_BASE 0x080B0000ULL
#define GICR_IGROUPR0 0x0080ULL
#define GICR_ISENABLER0 0x0100ULL
#define GICR_IPRIORITYR0 0x0400ULL
#define GICR_IPRIORITYR7 0x041CULL

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define read32(a) MMIO32(a)
#define write32(a, v) (MMIO32(a) = (uint32_t)(v))

#define SYSREG_READ(reg) ({ uint64_t v_; __asm__ volatile("mrs %0, " #reg : "=r"(v_)); v_; })
#define SYSREG_WRITE(reg, val) __asm__ volatile("msr " #reg ", %0" :: "r"((uint64_t)(val)) : "memory")

#define TIMER_TICKS 100000ULL /* 1.6 ms at 62.5 MHz */

static volatile uint64_t g_timer_count;
static volatile uint64_t g_sgi_count;
static volatile uint64_t g_bad_id;

static void uart_init(void)
{
    write32(UART_BASE + UART_CR, 0);
    write32(UART_BASE + UART_IBRD, 13);
    write32(UART_BASE + UART_FBRD, 1);
    write32(UART_BASE + UART_LCRH, 0x70);
    write32(UART_BASE + UART_CR, UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE);
}

static void uart_putc(char c)
{
    while (MMIO32(UART_BASE + UART_FR) & UART_FR_TXFF) {
    }
    write32(UART_BASE + UART_DR, (uint32_t)(unsigned char)c);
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

static void gic_init(void)
{
    /* Distributor: disable while configuring (single-security-state GICv3). */
    write32(GICD_BASE + GICD_CTLR, 0);

    /* Redistributor for CPU0: clear ProcessorSleep and wait for ChildrenAsleep.
     * Clear bit0 (architectural ProcessorSleep) and bit1 as well: QEMU 8.2.2
     * models ProcessorSleep at bit1 (GICR_WAKER_ProcessorSleep = 1U << 1) and
     * only clears ChildrenAsleep when that bit is written as zero.  Clearing
     * both is harmless on hardware, where bit1 is read-only Legacy.
     */
    write32(GICR_BASE + GICR_CTLR, 0);
    write32(GICR_BASE + GICR_WAKER, 0);
    for (int i = 0; i < 1000000; i++) {
        if (!(read32(GICR_BASE + GICR_WAKER) & (1u << 2))) {
            break;
        }
    }

    /* SGI 0 and PPI 30: group 1, enabled, priority 0xa0. */
    write32(GICR_SGI_BASE + GICR_IGROUPR0, (1u << 0) | (1u << 30));
    write32(GICR_SGI_BASE + GICR_ISENABLER0, (1u << 0) | (1u << 30));
    write32(GICR_SGI_BASE + GICR_IPRIORITYR0, 0xA0A0A0A0u);
    write32(GICR_SGI_BASE + GICR_IPRIORITYR7, 0xA0A0A0A0u);

    /* ICC system registers. */
    SYSREG_WRITE(ICC_SRE_EL1, 0x7); /* SRE | DFB | DIB */
    SYSREG_WRITE(ICC_PMR_EL1, 0xF0);
    SYSREG_WRITE(ICC_BPR1_EL1, 0);
    SYSREG_WRITE(ICC_CTLR_EL1, 0); /* EOImode=0 */
    SYSREG_WRITE(ICC_IGRPEN1_EL1, 1);

    /* Distributor: ARE_NS + EnableGrp1NS. */
    write32(GICD_BASE + GICD_CTLR, (1u << 1) | (1u << 4));
}

void irq_handler_c(void)
{
    uint64_t iar = SYSREG_READ(ICC_IAR1_EL1);
    uint32_t id = (uint32_t)(iar & 0xFFFFFFu);

    if (id == 0) {
        g_sgi_count++;
        uart_puts("sgi: count=");
        uart_hex(g_sgi_count);
        uart_puts("\n");
    } else if (id == 30) {
        uint64_t ctl = SYSREG_READ(CNTP_CTL_EL0);
        uint64_t istatus = (ctl >> 2) & 1u;
        g_timer_count++;
        if (g_timer_count < 3) {
            SYSREG_WRITE(CNTP_TVAL_EL0, TIMER_TICKS);
        } else {
            SYSREG_WRITE(CNTP_CTL_EL0, 0);
        }
        uart_puts("timer: count=");
        uart_hex(g_timer_count);
        uart_puts(" istatus=");
        uart_hex(istatus);
        uart_puts("\n");
    } else {
        g_bad_id = id;
    }

    SYSREG_WRITE(ICC_EOIR1_EL1, iar);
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

int main(void)
{
    uart_init();
    uart_puts("xlt-p2.3-start\n");

    uint64_t frq = SYSREG_READ(CNTFRQ_EL0);
    uart_puts("cntfrq=");
    uart_hex(frq);
    uart_puts("\n");

    gic_init();
    uart_puts("gic: ok\n");

    /* Three EL1 physical timer ticks (PPI 30). */
    SYSREG_WRITE(CNTP_CTL_EL0, 0);
    SYSREG_WRITE(CNTP_TVAL_EL0, TIMER_TICKS);
    SYSREG_WRITE(CNTP_CTL_EL0, 1);
    __asm__ volatile("msr daifclr, #2" ::: "memory");
    while (g_timer_count < 3) {
        __asm__ volatile("wfi");
    }

    /* Self SGI 0. */
    SYSREG_WRITE(ICC_SGI1R_EL1, 1ULL);
    while (g_sgi_count < 1) {
        __asm__ volatile("wfi");
    }

    uint64_t hppir = SYSREG_READ(ICC_HPPIR1_EL1);
    uint64_t rpr = SYSREG_READ(ICC_RPR_EL1);
    uart_puts("hppir=");
    uart_hex(hppir);
    uart_puts(" rpr=");
    uart_hex(rpr);
    uart_puts("\n");

    __asm__ volatile("msr daifset, #2" ::: "memory");

    if (g_timer_count == 3 && g_sgi_count == 1 && g_bad_id == 0 &&
        (hppir & 0xFFFFFFu) == 1023u) {
        uart_puts("xlt-p2.3-ok\n");
    } else {
        uart_puts("xlt-p2.3-fail\n");
    }

    psci_system_off();
    return 0;
}
