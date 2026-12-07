// SPDX-License-Identifier: MIT
/* Shared helpers for the P2 CASP fixtures (UART console + EL1 sync handler). */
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

static void print_pair(const char *name, uint64_t lo, uint64_t hi)
{
    uart_puts(name);
    uart_puts(" lo=");
    uart_hex(lo);
    uart_puts(" hi=");
    uart_hex(hi);
    uart_putc('\n');
}

/* Synchronous exception handler: report and resume at the next instruction.
 * Both fixtures only take the alignment fault raised by unaligned CASP. */
void sync_handler(uint64_t esr, uint64_t far, uint64_t elr, uint64_t spsr)
{
    (void)spsr;
    uart_puts("fault esr=");
    uart_hex(esr);
    uart_puts(" far=");
    uart_hex(far);
    uart_puts(" elr=");
    uart_hex(elr);
    uart_putc('\n');
    __asm__ volatile("msr elr_el1, %0" ::"r"(elr + 4) : "memory");
}
