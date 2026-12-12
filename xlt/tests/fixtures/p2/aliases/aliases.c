// SPDX-License-Identifier: MIT
/* P2 mnemonic-alias fixture: MNEG (= MSUB with Ra=XZR), NGC/NGCS (= SBC/SBCS with
 * Rn=XZR), MADD/MSUB/MUL/NEG, with positive/negative values, 32/64-bit variants,
 * destination/source overlap and an explicit XZR destination.  Every line prints the
 * architectural result; the fixture is compared across TCG, xlt JIT, xlt P2 and
 * `-M xlt`. */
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

void fault_handler_c(uint64_t esr, uint64_t far, uint64_t elr)
{
    (void)esr;
    (void)far;
    (void)elr;
    uart_puts("unexpected-exception\n");
}

static void show(const char *name, uint64_t value)
{
    uart_puts(name);
    uart_putc(' ');
    uart_hex(value);
    uart_putc('\n');
}

/* asm helpers that need fixed registers or flag sequences */
__asm__(".global alias_mneg_dst_src\n"
        "alias_mneg_dst_src:\n"          /* x0 = a ; returns -(a*a) with Rd==Rn */
        "    mov x1, x0\n"
        "    mneg x1, x1, x1\n"
        "    mov x0, x1\n"
        "    ret\n");

__asm__(".global alias_mneg_dst_rm\n"
        "alias_mneg_dst_rm:\n"           /* x0 = b ; returns -(3*b) with Rd==Rm */
        "    mov x2, x0\n"
        "    mov x1, #3\n"
        "    mneg x2, x1, x2\n"
        "    mov x0, x2\n"
        "    ret\n");

__asm__(".global alias_mneg_flags\n"
        "alias_mneg_flags:\n"            /* x0 = a, x1 = b ; returns Z flag after mneg */
        "    cmp xzr, xzr\n"             /* Z = 1, C = 1 */
        "    mneg x0, x0, x1\n"
        "    cset x0, eq\n"
        "    ret\n");

__asm__(".global alias_mneg_xzr_dst\n"
        "alias_mneg_xzr_dst:\n"          /* x0 = a, x1 = b ; xzr destination, returns 0x55 */
        "    mneg xzr, x0, x1\n"
        "    mov x0, #0x55\n"
        "    ret\n");

__asm__(".global alias_ngc_after_cmp\n"
        "alias_ngc_after_cmp:\n"         /* x0 = a, x1 = b, x2 = v ; C = (a >= b) */
        "    cmp x0, x1\n"
        "    ngc x0, x2\n"
        "    ret\n");

__asm__(".global alias_ngc_flags\n"
        "alias_ngc_flags:\n"             /* x0 = v ; ngc must not touch flags */
        "    cmp xzr, xzr\n"             /* Z = 1 */
        "    mov x2, x0\n"
        "    ngc x1, x2\n"
        "    cset x0, eq\n"
        "    ret\n");

__asm__(".global alias_ngcs_flags\n"
        "alias_ngcs_flags:\n"            /* x0 = v ; returns Z of the NGCS result */
        "    mov x2, x0\n"
        "    cmp xzr, xzr\n"             /* C = 1 */
        "    ngcs x0, x2\n"
        "    cset x0, eq\n"
        "    ret\n");

__asm__(".global alias_ngcs_c0\n"
        "alias_ngcs_c0:\n"               /* x0 = v ; C = 0, returns 0 - v - 1 */
        "    cmp xzr, x0\n"              /* xzr < v (v != 0) => C = 0 */
        "    ngcs x0, x0\n"
        "    ret\n");

extern uint64_t alias_mneg_dst_src(uint64_t a);
extern uint64_t alias_mneg_dst_rm(uint64_t b);
extern uint64_t alias_mneg_flags(uint64_t a, uint64_t b);
extern uint64_t alias_mneg_xzr_dst(uint64_t a, uint64_t b);
extern uint64_t alias_ngc_after_cmp(uint64_t a, uint64_t b, uint64_t v);
extern uint64_t alias_ngc_flags(uint64_t v);
extern uint64_t alias_ngcs_flags(uint64_t v);
extern uint64_t alias_ngcs_c0(uint64_t v);

int main(void)
{
    uart_init();

    /* MNEG 64-bit: Rd = -(Rn * Rm), encoded as MSUB with Ra = XZR. */
    {
        uint64_t a = 7, b = 3, r;
        __asm__ volatile("mneg %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
        show("mneg64-pos", r);
    }
    {
        uint64_t a = (uint64_t)-5, b = 7, r;
        __asm__ volatile("mneg %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
        show("mneg64-neg", r);
    }
    {
        uint64_t a = 0x123456789ULL, b = 0x10, r;
        __asm__ volatile("mneg %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
        show("mneg64-big", r);
    }
    show("mneg64-dst-src", alias_mneg_dst_src(9));
    show("mneg64-dst-rm", alias_mneg_dst_rm(5));
    show("mneg64-flags", alias_mneg_flags(6, 7));
    show("mneg64-xzr-dst", alias_mneg_xzr_dst(6, 7));

    /* MNEG 32-bit: Wd = -(Wn * Wm) with 32-bit wrap. */
    {
        uint32_t a = 5, b = 9, r;
        __asm__ volatile("mneg %w0, %w1, %w2" : "=r"(r) : "r"(a), "r"(b));
        show("mneg32-pos", r);
    }
    {
        uint32_t a = 0x80000000u, b = 2, r;
        __asm__ volatile("mneg %w0, %w1, %w2" : "=r"(r) : "r"(a), "r"(b));
        show("mneg32-wrap", r);
    }
    {
        uint32_t a = (uint32_t)-3, b = 11, r;
        __asm__ volatile("mneg %w0, %w1, %w2" : "=r"(r) : "r"(a), "r"(b));
        show("mneg32-neg", r);
    }

    /* The full multiply family still behaves. */
    {
        uint64_t a = 0x100000001ULL, b = 3, r;
        __asm__ volatile("mul %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
        show("mul64", r);
    }
    {
        uint64_t a = 7, b = 9, c = 5, r;
        __asm__ volatile("madd %0, %1, %2, %3" : "=r"(r) : "r"(a), "r"(b), "r"(c));
        show("madd64", r);
    }
    {
        uint64_t a = 5, b = 7, c = 9, r;
        __asm__ volatile("msub %0, %1, %2, %3" : "=r"(r) : "r"(a), "r"(b), "r"(c));
        show("msub64", r);
    }
    {
        uint64_t a = 0xffffffffffffffffULL, b = 3, r;
        __asm__ volatile("mul %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
        show("mul64-wrap", r);
    }
    {
        uint32_t a = 0xffffffffu, b = 0xffffffffu, r;
        __asm__ volatile("mul %w0, %w1, %w2" : "=r"(r) : "r"(a), "r"(b));
        show("mul32-wrap", r);
    }
    {
        uint32_t a = 0x10000u, b = 0x10000u, c = 1, r;
        __asm__ volatile("madd %w0, %w1, %w2, %w3" : "=r"(r) : "r"(a), "r"(b), "r"(c));
        show("madd32-wrap", r);
    }
    {
        uint32_t a = 5, b = 7, c = 9, r;
        __asm__ volatile("msub %w0, %w1, %w2, %w3" : "=r"(r) : "r"(a), "r"(b), "r"(c));
        show("msub32", r);
    }
    {
        uint64_t a = 7, b = 9, r;
        __asm__ volatile("msub %0, %1, %2, xzr" : "=r"(r) : "r"(a), "r"(b));
        show("msub64-explicit-xzr", r);
    }

    /* NEG (SUB with Rn = XZR) keeps working. */
    {
        uint64_t a = 0x1234, r;
        __asm__ volatile("neg %0, %1" : "=r"(r) : "r"(a));
        show("neg64", r);
    }
    {
        uint32_t a = 0x80000000u, r;
        __asm__ volatile("neg %w0, %w1" : "=r"(r) : "r"(a));
        show("neg32-min", r);
    }

    /* NGC/NGCS: SBC/SBCS with Rn = XZR; the carry input comes from the previous CMP. */
    show("ngc-c1", alias_ngc_after_cmp(5, 5, 0x100)); /* C = 1 -> -0x100 */
    show("ngc-c0", alias_ngc_after_cmp(3, 5, 0x100)); /* C = 0 -> -0x101 */
    show("ngc-flags", alias_ngc_flags(9));            /* NGC leaves Z = 1 */
    show("ngcs-z", alias_ngcs_flags(0));              /* result 0, Z = 1 */
    show("ngcs-nz", alias_ngcs_flags(1));             /* result -1, Z = 0 */
    show("ngcs-c0", alias_ngcs_c0(0x55));             /* 0 - 0x55 - 1 */

    /* xzr destination of MNEG must not fault and xzr still reads as zero. */
    {
        uint64_t a = 7, b = 3, r;
        __asm__ volatile("mneg %0, %1, %2\n\tmov %0, #0x42" : "=&r"(r) : "r"(a), "r"(b));
        show("mneg64-xzr-rd", r);
    }

    /* Stop the machine via PSCI SYSTEM_OFF (smc/hvc handled by the host). */
    register uint64_t x0 __asm__("x0") = 0x84000008;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("hvc #0" : : "r"(x0), "r"(x1), "r"(x2), "r"(x3) : "memory");
    for (;;) {
    }
}
