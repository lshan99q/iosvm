// SPDX-License-Identifier: MIT
/*
 * F1 (high-half / bad-PA）回归 fixture。
 *
 * 背景：-M xlt 在 EDK2 启动早期会执行一条 MMU 关闭状态下对高地址（VA 当 PA）的写
 * （t285 日志 addr=0xfffffffbcaba3a80，pc=0xfffffff0072c907c）。引擎当前把它交给宿主
 * address_space_rw，QEMU 对未分配地址返回 MEMTX_DECODE_ERROR，引擎直接
 * `xlt: guest MMIO write failed` + exit(70) —— 整个 VM 进程死亡，而不是像真硬件那样给
 * guest 一个同步 abort。
 *
 * 本 fixture 用 9 个 case 把这条契约钉下来，每例输出一行：
 *
 *     mmio-guard:<case>:<ok|fault|bad>
 *
 *   ok    —— 访问完成且读回的模型值与真机/TCG 一致（或写后读回一致）；
 *   fault —— 访问产生了同步异常，vector 捕获并跳过该指令（引擎修复后的期望行为）；
 *   bad   —— 访问“完成”了但值不对（典型的静默 0：宿主桥返回 0 却当成正常读）。
 *
 * 断言不在 guest 内做：TCG（-M virt,gic-version=3）跑出的 stdout 就是 oracle，
 * xlt 必须逐字节相同；见 xlt/tests/mmio_guard_test.cpp。
 *
 * 用例：
 *   M1-high-read   MMU 关，`ldr` 0xfffffff000000000（非设备、未分配的高半区）→ fault
 *   M1-high-write  MMU 关，`str` 0xfffffffbcaba3a80（t285 的 F1 原地址）→ fault
 *   M3-pl011       PL011 FR 读 + DR 写（设备窗口必须仍然可达，不能被守卫误杀）
 *   M3-gicd        GICD_PIDR2 / GICD_IIDR（GICv3 分布器）
 *   M3-gicr        GICR_TYPER / GICR_WAKER（CPU0 再分布器）
 *   M3-fwcfg       fw_cfg 签名 'QEMU'
 *   M4-ram         0x40200000 写-读回环（窗口内 RAM 必须仍可访问）
 *   M6-unmapped-read   MMU 开，0x70000000 未映射 → fault
 *   M6-unmapped-write  MMU 开，0x70000000 未映射 → fault
 *
 * 可选（-DMMIO_GUARD_EXTENDED，默认不编进 oracle ELF）：
 *   M3-gicr1       CPU1 的 GICR（0x080c0008）——t290 审计的 P0-4：p2 只建模
 *                  [0x080a0000,0x080c0000)，第二个再分布器的窗口没有模型也没有宿主
 *                  region，SMP 唤醒会在这里 exit(70)。本 case 用于把该缺口钉在 fixture 里。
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

#define GICD_BASE 0x08000000ULL
#define GICD_IIDR 0x004ULL
#define GICD_PIDR2 0xfe8ULL
#define GICR_BASE 0x080A0000ULL
#define GICR_TYPER 0x008ULL
#define GICR_WAKER 0x014ULL
#define GICR1_BASE 0x080C0000ULL

#define FWCFG_BASE 0x09020000ULL

#define RAM_DATA 0x40200000ULL
#define HIGH_READ 0xfffffff000000000ULL
#define HIGH_WRITE 0xfffffffbcaba3a80ULL /* t285 F1：EDK2 的 `str x3,x4,[x1],#0x10` 落点 */
#define UNMAPPED_VA 0x70000000ULL

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define MMIO64(addr) (*(volatile uint64_t *)(uintptr_t)(addr))

/* ---- 串口 ---------------------------------------------------------------- */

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

static void uart_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    uart_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        uart_putc(digits[(value >> i) & 0xf]);
    }
}

/* ---- 异常记录 ------------------------------------------------------------ */

volatile uint64_t g_esr;
volatile uint64_t g_far;
volatile uint64_t g_elr;
volatile uint64_t g_faults;

void fault_handler_c(uint64_t esr, uint64_t far, uint64_t elr);

void fault_handler_c(uint64_t esr, uint64_t far, uint64_t elr)
{
    g_esr = esr;
    g_far = far;
    g_elr = elr;
    g_faults++;
    /* 跳过当前指令：A64 定长 4 字节，本 fixture 的访存都是单条 4 字节指令。 */
    __asm__ volatile("msr elr_el1, %0" ::"r"(elr + 4));
}

/* ---- 用例驱动 ------------------------------------------------------------ */

static uint64_t g_case_faults;

static void case_begin(void)
{
    g_case_faults = g_faults;
    g_esr = 0;
    g_far = 0;
}

static void emit(const char *name, const char *verdict)
{
    uart_puts("mmio-guard:");
    uart_puts(name);
    uart_putc(':');
    uart_puts(verdict);
    uart_putc('\n');
}

/* 完成且值正确 → ok；发生异常 → fault；完成但值错 → bad。 */
static void verdict_write(const char *name)
{
    if (g_faults != g_case_faults) {
        emit(name, "fault");
        return;
    }
    emit(name, "ok");
}

static void verdict_value(const char *name, uint64_t got, uint64_t want)
{
    if (g_faults != g_case_faults) {
        emit(name, "fault");
        return;
    }
    emit(name, got == want ? "ok" : "bad");
}

/* ---- MMU（只给 M6 用例用） ----------------------------------------------- */

static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2_dev[512] __attribute__((aligned(4096)));  /* VA[38:30] = 0：0x00000000..0x3fffffff */
static uint64_t l2_ram[512] __attribute__((aligned(4096)));  /* VA[38:30] = 1：0x40000000..0x7fffffff */

#define NORMAL_BLOCK(pa) ((pa) | 0x701ULL)
#define DEVICE_BLOCK(pa) ((pa) | 0x405ULL)
#define TABLE(pa) (((uint64_t)(pa)) | 0x3ULL)

extern char vector_table[];

static void mmu_on(void)
{
    /* L1 索引 = VA[38:30]：0x0800_0000/0x0900_0000 落 l1[0]，0x4000_0000/0x7000_0000 落 l1[1]。 */
    l1[0] = TABLE((uint64_t)l2_dev);
    l1[1] = TABLE((uint64_t)l2_ram);
    /* L2 索引 = VA[29:21]。0x08000000 起的 2 MiB：GICD(0x08000000) + GICR(0x080a0000)。 */
    l2_dev[(0x08000000ULL >> 21) & 0x1ff] = DEVICE_BLOCK(0x08000000ULL);
    /* 0x09000000 起的 2 MiB：PL011(0x09000000) + fw_cfg(0x09020000)。 */
    l2_dev[(0x09000000ULL >> 21) & 0x1ff] = DEVICE_BLOCK(0x09000000ULL);
    /* 0x40000000 起的 4 MiB：代码/栈/表/数据页。 */
    l2_ram[(0x40000000ULL >> 21) & 0x1ff] = NORMAL_BLOCK(0x40000000ULL);
    l2_ram[(0x40200000ULL >> 21) & 0x1ff] = NORMAL_BLOCK(0x40200000ULL);
    /* 0x70000000 落在 l2_ram[0x180]，保持 invalid → M6 的 translation fault。 */

    /* T0SZ=25 (39-bit VA)，TG0=4 KiB，WB/WA walk，inner shareable，IPS=40-bit。 */
    uint64_t tcr = 25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (2ULL << 32);
    uint64_t sctlr;
    __asm__ volatile("msr mair_el1, %0" ::"r"(0xffULL)); /* attr0 normal WB，attr1 nGnRnE */
    __asm__ volatile("msr tcr_el1, %0" ::"r"(tcr));
    __asm__ volatile("msr ttbr0_el1, %0" ::"r"((uint64_t)l1));
    __asm__ volatile("msr vbar_el1, %0" ::"r"(vector_table));
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12); /* M | C | I */
    __asm__ volatile("msr sctlr_el1, %0" ::"r"(sctlr));
    __asm__ volatile("isb" ::: "memory");
}

static void mmu_off(void)
{
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr &= ~(1ULL << 0);
    __asm__ volatile("msr sctlr_el1, %0" ::"r"(sctlr));
    __asm__ volatile("isb" ::: "memory");
}

/* ---- case 实现 ----------------------------------------------------------- */

static void case_m1_high_read(void)
{
    uint64_t value = 0;
    case_begin();
    __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(HIGH_READ));
    (void)value;
    verdict_write("M1-high-read");
}

static void case_m1_high_write(void)
{
    case_begin();
    __asm__ volatile("str %0, [%1]" ::"r"(UINT64_C(0xdeadbeefcafebabe)), "r"(HIGH_WRITE));
    verdict_write("M1-high-write");
}

static void case_m3_pl011(const char *name)
{
    uint32_t fr;
    case_begin();
    fr = MMIO32(UART_BASE + UART_FR);
    /* 写路径：DR 回显一个字符，单独成行，避免和 verdict 行粘连。 */
    MMIO32(UART_BASE + UART_DR) = (uint32_t)'G';
    MMIO32(UART_BASE + UART_DR) = (uint32_t)'\n';
    /* FR 的 TXFE(bit7)|RXFE(bit4) 在空 FIFO 上恒置位；低 4 位保留为 0。 */
    verdict_value(name, fr & 0x9fu, 0x90u);
}

static void case_m3_gicd(void)
{
    uint32_t iidr;
    case_begin();
    iidr = MMIO32(GICD_BASE + GICD_IIDR);
    /* QEMU GICv3 无安全扩展复位：IIDR = 0x037a0008（JEP106 Altra + 产品号）。 */
    verdict_value("M3-gicd", iidr, 0x037a0008u);
}

static void case_m3_gicr(void)
{
    uint64_t typer;
    uint32_t waker;
    case_begin();
    typer = MMIO64(GICR_BASE + GICR_TYPER);
    waker = MMIO32(GICR_BASE + GICR_WAKER);
    /* TYPER[23:8] = 处理器号 0；WAKER 复位 = ProcessorSleep|ChildrenAsleep = 0x6。 */
    verdict_value("M3-gicr", (typer >> 8) & 0xffu, 0u);
    if (waker != 0x6u) {
        emit("M3-gicr-waker", "bad");
    } else {
        emit("M3-gicr-waker", "ok");
    }
}

static void case_m3_fwcfg(void)
{
    uint32_t sig;
    case_begin();
    sig = MMIO32(FWCFG_BASE);
    /* fw_cfg 选择子 0 = 签名，大端 'QEMU' → 小端读出 0x554d4551。 */
    verdict_value("M3-fwcfg", sig, 0x554d4551u);
}

static void case_m4_ram(void)
{
    volatile uint64_t *cell = (volatile uint64_t *)(uintptr_t)RAM_DATA;
    uint64_t value;
    case_begin();
    *cell = UINT64_C(0x600df00d12345678);
    value = *cell;
    verdict_value("M4-ram", value, UINT64_C(0x600df00d12345678));
}

static void case_m6_unmapped_read(void)
{
    uint64_t value = 0;
    case_begin();
    __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"((uint64_t)UNMAPPED_VA));
    (void)value;
    verdict_write("M6-unmapped-read");
}

static void case_m6_unmapped_write(void)
{
    case_begin();
    __asm__ volatile("str %0, [%1]" ::"r"(UINT64_C(0xbad0cafe)), "r"((uint64_t)UNMAPPED_VA));
    verdict_write("M6-unmapped-write");
}

#ifdef MMIO_GUARD_EXTENDED
static void case_m3_gicr1(void)
{
    uint64_t typer;
    case_begin();
    typer = MMIO64(GICR1_BASE + GICR_TYPER);
    /* CPU1 的处理器号 = 1。 */
    verdict_value("M3-gicr1", (typer >> 8) & 0xffu, 1u);
}
#endif

int main(void)
{
    /* VBAR 必须先于任何可能 fault 的访存：M1 用例跑在 MMU 关闭、mmu_on() 之前。 */
    __asm__ volatile("msr vbar_el1, %0" ::"r"(vector_table));
    __asm__ volatile("isb" ::: "memory");
    uart_init();

#ifdef MMIO_GUARD_PROBE
    /* 探针模式：只打印原始值，供人工建立 oracle 常量。 */
    uart_puts("probe:uart-fr=");
    uart_hex64(MMIO32(UART_BASE + UART_FR));
    uart_puts("\nprobe:gicd-iidr=");
    uart_hex64(MMIO32(GICD_BASE + GICD_IIDR));
    uart_puts("\nprobe:gicd-pidr2=");
    uart_hex64(MMIO32(GICD_BASE + GICD_PIDR2));
    uart_puts("\nprobe:gicr-typer=");
    uart_hex64(MMIO64(GICR_BASE + GICR_TYPER));
    uart_puts("\nprobe:gicr-waker=");
    uart_hex64(MMIO32(GICR_BASE + GICR_WAKER));
    uart_puts("\nprobe:gicr1-typer=");
    uart_hex64(MMIO64(GICR1_BASE + GICR_TYPER));
    uart_puts("\nprobe:fwcfg=");
    uart_hex64(MMIO32(FWCFG_BASE));
    uart_puts("\n");

    mmu_on();
    uart_puts("probe:after-mmu fr=");
    uart_hex64(MMIO32(UART_BASE + UART_FR));
    uart_puts("\n");
    uart_puts("probe:after-mmu second-line\n");
    {
        uint64_t v = 0;
        case_begin();
        uart_puts("probe:high-read-begin\n");
        __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(HIGH_READ));
        uart_puts("probe:high-read-end faults=");
        uart_hex64(g_faults - g_case_faults);
        uart_puts(" val=");
        uart_hex64(v);
        uart_puts(" esr=");
        uart_hex64(g_esr);
        uart_puts("\n");
    }
    {
        case_begin();
        uart_puts("probe:high-write-begin\n");
        __asm__ volatile("str %0, [%1]" ::"r"(UINT64_C(0xdeadbeefcafebabe)), "r"(HIGH_WRITE));
        uart_puts("probe:high-write-end faults=");
        uart_hex64(g_faults - g_case_faults);
        uart_puts(" esr=");
        uart_hex64(g_esr);
        uart_puts("\n");
    }
    goto done;
#endif

    case_m4_ram();

    /* MMU 关：设备窗口与 RAM 必须可达（修复绝不能把它们误判成非法 PA）。 */
    case_m3_pl011("M3-pl011");
    case_m3_gicd();
    case_m3_gicr();
    case_m3_fwcfg();

    /* MMU 开：已映射的设备仍然 ok，未映射 0x70000000 必须 fault。 */
    mmu_on();
    case_m3_pl011("M3-pl011-mmu");
    case_m6_unmapped_read();
    case_m6_unmapped_write();
    mmu_off();

    /* 高半区两种形态：读、写（MMU 关，地址直接当 PA）——F1 的原形态。
     * 放在最后：TCG 对 MMU 关的高地址访存会给同步 external/address-size abort，
     * 之后继续跑 MMU-on 代码会让串口停摆（TCG 的行为怪癖），因此 M1 收尾。 */
    case_m1_high_read();
    case_m1_high_write();

#ifdef MMIO_GUARD_EXTENDED
    case_m3_gicr1();
#endif

done:
    emit("done", "ok");

    /* PSCI SYSTEM_OFF：TCG 与 -M xlt 都实现了这个调用，跑完干净退出。 */
    register uint64_t x0 __asm__("x0") = 0x84000008;
    register uint64_t x1 __asm__("x1") = 0;
    __asm__ volatile("hvc #0" ::"r"(x0), "r"(x1));
    return 0;
}
