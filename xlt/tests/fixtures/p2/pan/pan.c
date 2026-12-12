// SPDX-License-Identifier: MIT
/* P2 PAN fixture: MRS/MSR PAN encoding, SCTLR_EL1.SPAN on exception entry,
 * ERET restore, EL0 round trip and PAN permission enforcement.
 *
 * Layout (4 KiB granule, 39-bit VA, EL1&0 regime):
 *   0x40000000  identity block Normal WB (code, data, stack)
 *   0x40200000  identity block Normal WB (physical target of the alias page)
 *   0x09000000  Device nGnRnE block (UART)
 *   0x80081000  L3 page -> 0x40300000, AP[1]=1 (accessible at EL0)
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
#define PAN_BIT (1ULL << 22)
#define SCTLR_SPAN (1ULL << 23)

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

__attribute__((noinline)) static void report(const char *name, uint64_t value)
{
    uart_puts(name);
    uart_puts("=");
    uart_hex(value);
    uart_putc('\n');
}

static uint64_t read_pan(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, pan" : "=r"(v));
    return v;
}

static void pan_set(void)
{
    __asm__ volatile("msr pan, #1");
    __asm__ volatile("isb" ::: "memory");
}

static void pan_write_reg(uint64_t v)
{
    __asm__ volatile("msr pan, %0" ::"r"(v));
    __asm__ volatile("isb" ::: "memory");
}

static void pan_clear(void)
{
    __asm__ volatile("msr pan, #0");
    __asm__ volatile("isb" ::: "memory");
}

static void set_span(int on)
{
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    if (on)
        sctlr |= SCTLR_SPAN;
    else
        sctlr &= ~SCTLR_SPAN;
    __asm__ volatile("msr sctlr_el1, %0" ::"r"(sctlr));
    __asm__ volatile("isb" ::: "memory");
}

static uint64_t sctlr_read(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(v));
    return v;
}

static uint64_t spsr_read(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, spsr_el1" : "=r"(v));
    return v;
}

static void elr_write(uint64_t v)
{
    __asm__ volatile("msr elr_el1, %0" ::"r"(v));
}

static void spsr_write(uint64_t v)
{
    __asm__ volatile("msr spsr_el1, %0" ::"r"(v));
}

static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2_low[512] __attribute__((aligned(4096)));
static uint64_t l2_high[512] __attribute__((aligned(4096)));
static uint64_t l3_alias[512] __attribute__((aligned(4096)));

#define RAM_PA 0x40000000ULL
#define USER_VA 0x80081000ULL

extern char vector_table[];

#define NORMAL_BLOCK(pa) ((pa) | 0x701ULL)
#define NORMAL_PAGE(pa) ((pa) | 0x703ULL)
#define DEVICE_BLOCK(pa) ((pa) | 0x405ULL)
#define TABLE(pa) (((uint64_t)(pa)) | 0x3ULL)

static void mmu_setup(void)
{
    l1[0] = TABLE(l2_low);
    l1[1] = TABLE(l2_low);
    l1[2] = TABLE(l2_high);

    l2_low[(0x09000000ULL >> 21) & 0x1ff] = DEVICE_BLOCK(0x09000000ULL);
    l2_low[(RAM_PA >> 21) & 0x1ff] = NORMAL_BLOCK(RAM_PA);
    l2_low[(0x40200000ULL >> 21) & 0x1ff] = NORMAL_BLOCK(0x40200000ULL);

    l2_high[0] = TABLE(l3_alias);
    l3_alias[(USER_VA >> 12) & 0x1ff] = NORMAL_PAGE(0x40300000ULL) | (1ULL << 6); /* AP[1] */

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

    uint64_t sctlr = sctlr_read();
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12);
    __asm__ volatile("msr sctlr_el1, %0" ::"r"(sctlr));
    __asm__ volatile("isb" ::: "memory");
}

static volatile uint64_t g_stage;
static volatile uint64_t g_pan_entry;
static volatile uint64_t g_spsr_entry;
static volatile uint64_t g_resume_el1;
static volatile uint64_t g_esr;
static volatile uint64_t g_far;
static volatile int g_fault_seen;

/* Called from sync_entry (x0=ESR, x1=FAR, x2=ELR, x3=SPSR). */
void sync_handler(uint64_t esr, uint64_t far, uint64_t elr, uint64_t spsr)
{
    const uint32_t ec = (uint32_t)((esr >> 26) & 0x3f);

    if (ec == 0x15) { /* SVC */
        g_pan_entry = read_pan();
        g_spsr_entry = spsr;
        if (g_stage == 3) {
            /* Returning from EL0: resume EL1 code with PAN restored from SPSR. */
            elr_write(g_resume_el1);
            spsr_write(0x5ULL | PAN_BIT);
        } else {
            elr_write(elr + 4);
            spsr_write((spsr & ~PAN_BIT) | PAN_BIT);
        }
        return;
    }

    if (ec == 0x25) { /* Data abort: PAN permission fault on the user page. */
        g_esr = esr;
        g_far = far;
        g_fault_seen = 1;
        elr_write(elr + 4);
        return;
    }

    uart_puts("unexpected-exception ec=");
    uart_hex(ec);
    uart_puts(" esr=");
    uart_hex(esr);
    uart_putc('\n');
    for (;;)
        __asm__ volatile("wfe");
}

__attribute__((noinline)) static void svc0(void)
{
    __asm__ volatile("svc #0" ::: "memory");
    __asm__ volatile("" ::: "memory");
}

/* Read handler results through opaque calls so the compiler cannot hoist the
 * load above the SVC (the handler runs in between and modifies these). */
__attribute__((noinline)) static uint64_t load_pan_entry(void) { return g_pan_entry; }
__attribute__((noinline)) static uint64_t load_spsr_entry(void) { return g_spsr_entry; }
__attribute__((noinline)) static uint64_t load_esr(void) { return g_esr; }
__attribute__((noinline)) static uint64_t load_far(void) { return g_far; }
__attribute__((noinline)) static int load_fault_seen(void) { return g_fault_seen; }

/* Enter EL0 with SPSR.PAN=1 and take an SVC back to EL1.  On the SVC the handler
 * resumes at local label 2 in EL1h with SPSR.PAN=1 set by itself. */
static void enter_el0_roundtrip(void)
{
    __asm__ volatile(
        "adr x1, 1f\n"
        "msr elr_el1, x1\n"
        "mov x0, #0x400000\n"          /* EL0t, PAN=1 */
        "msr spsr_el1, x0\n"
        "adr x2, 2f\n"
        "str x2, [%0]\n"
        "eret\n"
        "1:\n"
        "svc #0\n"
        "b 1b\n"
        "2:\n" ::"r"(&g_resume_el1)
        : "x0", "x1", "x2", "memory");
}

static uint64_t load64(uint64_t addr)
{
    uint64_t v;
    __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

static void vbar_set(void)
{
    __asm__ volatile("msr vbar_el1, %0" ::"r"((uint64_t)vector_table));
    __asm__ volatile("isb" ::: "memory");
}

int main(void)
{
    uart_init();
    vbar_set();
    set_span(0);

    /* 1. MSR PAN, #imm is the immediate form; MRS returns the PSTATE encoding. */
    pan_set();
    report("pan-read-after-1", read_pan());
    pan_clear();
    report("pan-read-after-0", read_pan());

    /* Register form: MSR PAN, Xt takes the PSTATE encoding (bit 22). */
    pan_write_reg(PAN_BIT);
    report("pan-reg-read-after-set", read_pan());
    pan_write_reg(0);
    report("pan-reg-read-after-clear", read_pan());

    /* 2. Exception entry with SPAN=0 sets PAN, SPSR.PAN keeps the old value. */
    g_stage = 1;
    pan_clear();
    svc0();
    report("span0-entry-pan", load_pan_entry());
    report("span0-spsr-pan", load_spsr_entry() & PAN_BIT);
    report("span0-eret-pan", read_pan());

    /* 3. Exception entry with SPAN=1 leaves PAN unchanged. */
    set_span(1);
    g_stage = 2;
    pan_clear();
    svc0();
    report("span1-entry-pan", load_pan_entry());
    report("span1-spsr-pan", load_spsr_entry() & PAN_BIT);
    report("span1-eret-pan", read_pan());

    /* 4. EL0 -> EL1 entry sets PAN (SPAN=0) and ERET restores SPSR.PAN. */
    set_span(0);
    g_stage = 3;
    pan_clear();
    enter_el0_roundtrip();
    report("el0-entry-pan", load_pan_entry());
    report("el0-spsr-pan", load_spsr_entry() & PAN_BIT);
    report("el0-eret-pan", read_pan());

    /* 5. PAN=1 denies EL1 access to an EL0-accessible page; PAN=0 allows it. */
    mmu_setup();
    g_fault_seen = 0;
    pan_set();
    (void)load64(USER_VA);
    report("pan-page-fault", load_fault_seen());
    report("pan-page-esr", load_esr());
    report("pan-page-fsc", load_esr() & 0x3f);
    report("pan-page-far", load_far());
    pan_clear();
    report("pan-page-ok-val", load64(USER_VA));

    uart_puts("done\n");

    register uint64_t x0 __asm__("x0") = 0x84000008ULL;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return 0;
}
