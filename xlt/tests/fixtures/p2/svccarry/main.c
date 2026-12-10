// SPDX-License-Identifier: MIT
/* P0 fixture: MSR SPSR_EL1 must preserve NZCV so ERET restores PSTATE.C.
 * EL0 does two SVCs; the EL1 handler sets C=1 then C=0 in SPSR_EL1 and ERETs.
 * EL0 validates each return with b.hs/b.lo and reports through SVC #1. */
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

extern char vector_table[];
extern char user_entry[];
extern char __stack_top[];

static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2_uart[512] __attribute__((aligned(4096)));
static uint64_t l2_ram[512] __attribute__((aligned(4096)));
static uint64_t l3_user[512] __attribute__((aligned(4096)));

#define EL0_CODE_PA 0x40200000ULL
#define EL0_STACK_PA 0x40201000ULL

#define TABLE(pa) (((uint64_t)(pa)) | 0x3ULL)
#define EL1_BLOCK(pa) ((pa) | 0x701ULL)
#define DEVICE_BLOCK(pa) ((pa) | 0x405ULL)
#define USER_RW_PAGE(pa) ((pa) | 0x743ULL)
#define USER_RO_PAGE(pa) ((pa) | 0x7c3ULL)

static volatile uint64_t g_svc_count;
static volatile uint64_t g_case1_carry;
static volatile uint64_t g_case2_carry;

static void write_spsr(uint64_t v)
{
    __asm__ volatile("msr spsr_el1, %0" :: "r"(v));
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

void svc_handler_c(uint64_t esr, uint64_t elr, uint64_t guest_x0)
{
    uint32_t ec = (uint32_t)(esr >> 26);
    uint32_t imm = (uint32_t)(esr & 0xffffU);

    if (ec == 0x15 && imm == 0U) { /* SVC from EL0: plant C into the saved SPSR */
        g_svc_count++;
        if (g_svc_count == 1U) {
            write_spsr(0x20000000ULL); /* EL0t, DAIF clear, C=1, NZ=0 */
        } else {
            write_spsr(0x00000000ULL); /* EL0t, C=0 */
        }
        (void)elr;
        return; /* ELR already points past the SVC; eret restores SPSR */
    }

    if (ec == 0x15 && imm == 1U) {
        uart_puts("svccarry: case1=");
        uart_hex((guest_x0 >> 0) & 1ULL);
        uart_puts(" case2=");
        uart_hex((guest_x0 >> 1) & 1ULL);
        uart_puts(" svcs=");
        uart_hex(g_svc_count);
        uart_puts("\n");
        if (guest_x0 == 3ULL && g_svc_count == 2U) {
            uart_puts("xlt-p0-ok\n");
        } else {
            uart_puts("xlt-p0-fail\n");
        }
        psci_system_off();
    }

    uart_puts("svccarry: unexpected esr=");
    uart_hex(esr);
    uart_puts(" elr=");
    uart_hex(elr);
    uart_puts("\n");
    psci_system_off();
}

static void mmu_setup(void)
{
    l1[0] = TABLE(l2_uart);
    l1[1] = TABLE(l2_ram);

    l2_uart[(0x09000000ULL >> 21) & 0x1ff] = DEVICE_BLOCK(0x09000000ULL);
    l2_ram[0] = EL1_BLOCK(0x40000000ULL); /* code, stack, tables: EL1 only */
    l2_ram[1] = TABLE(l3_user);

    l3_user[(EL0_CODE_PA >> 12) & 0x1ff] = USER_RO_PAGE(EL0_CODE_PA);
    l3_user[(EL0_STACK_PA >> 12) & 0x1ff] = USER_RW_PAGE(EL0_STACK_PA);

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

    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12);
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(sctlr));
    __asm__ volatile("isb" ::: "memory");
}

static void enter_el0(void)
{
    __asm__ volatile(
        "msr sp_el0, %0\n"
        "msr spsr_el1, %1\n"
        "msr elr_el1, %2\n"
        "eret\n"
        :: "r"(EL0_STACK_PA + 0x1000ULL), "r"(0x3c0ULL) /* EL0t, DAIF masked */,
           "r"((uint64_t)user_entry));
    __builtin_unreachable();
}

int main(void)
{
    uart_init();
    uart_puts("svccarry-start\n");
    mmu_setup();
    enter_el0();
    return 0;
}
