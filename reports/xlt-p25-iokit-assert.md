# t222 — IOKitBSDInit `assert(pe)` 诊断（guest 环境 vs 引擎语义）

结论先行：这是**引擎侧问题**，不是 guest 环境问题。
同一 payload / kernel / varstore / ESP / EDK2 镜像在 TCG（`-M virt`, 7G, smp1；以及 12G smp4）上
通过 `BSD root: md0` 且全程不触发该 assert；在 `-M xlt` 上 `BSD root` 之后必现
`panic(cpu 0 …): IOKitBSDInit.cpp:1042 Assertion failed: pe`。
触发点是 `IOService::waitForMatchingService(IOPlatformExpert, 30 s)` 返回 NULL
（`iokit/bsddev/IOKitBSDInit.cpp:1042`，由 `bsd/kern/bsd_init.c:898` 在 `vfs_mountroot()` 成功后立即调用）。
NULL 来自等待超时/通知未送达，而不是参数或地址翻译错误。

## 1. 场景

xlt 串口（`/data3/xlt-logs/t211/serial-7g.log`，53,625 B）关键序列：

```
GenericARMPE: platform "D22AP"
GenericARMCPU: cpu 0 (phys id 0x0) registered
BSD root: md0, major 1, minor 0
panic(cpu 0 caller 0xfffffff007aed1c0): IOKitBSDInit.cpp:1042 Assertion failed: pe
```

panic 上下文：`mach_absolute_time: 0xe90c43513cd`；Epoch Boot `0x6b0b0203` → Calendar
`0x6b0b0456`（Δ0x253 = 595 s，即内核启动后约 9m55s 才 panic）；panic 线程 kernel_task tid 101；
栈回溯 `0xfffffff007aa04a0`（IOSecureBSDRoot 内）← `0xfffffff0078049d0` ←
`0xfffffff007312cac`（kernel_bootstrap_thread）。

源码：

- `IOKitBSDInit.cpp:1030-1060`：`matching = IOService::serviceMatching("IOPlatformExpert"); assert(matching);`
  `pe = (IOPlatformExpert *)IOService::waitForMatchingService(matching, 30ULL * kSecondScale);`
  `matching->release(); assert(pe);`（1042 行即 `assert(pe)`）。
- `bsd_init.c:898`：`IOSecureBSDRoot(rootdevice);`（`vfs_mountroot` 之后、`launchd` 之前）。
- `GenericARMPE.cpp:181/213/297`：`GenericARMPE : IODTPlatformExpert`；`start()` 打印
  `GenericARMPE: platform "<name>"`、挂 CPU、末尾 `registerService()`（注释：“BSD looks the
  platform expert up by class (IOSecureBSDRoot)”）。
- `IOService.cpp:6405-6517` `waitForMatchingServiceWithToken`：
  `copyExistingServices(matching, kIOServiceMatchedState, kIONotifyOnce)`
  → 若 NULL，`setNotification(gIOMatchedNotification, …)` → `SLEEPNOTIFYTO(&result, deadline)`
  → 超时返回 NULL。
- `IOService.cpp:6605-6656` `serviceMatching`：设置 `gIOProviderClassKey`（provider class 匹配）。

反汇编 `IOSecureBSDRoot`（0xfffffff007aa0390）：构造 matching 后 `mov x1,#0x6fc23ac00`
（=30,000,000,000 ns）在 0x7aa03c8 一带，`bl 0xfffffff007a0c628`
（`IOService::waitForMatchingService`）在 0x7aa03d8；`cbz x0 → 0x7aa0470` 是 `assert(matching)`，
`cbz x21 → 0x7aa0488`（0x7aa03f0）是 `assert(pe)`。因此 NULL 来自**等待返回**，matching 字典正常。

内核符号：`IOSecureBSDRoot=0xfffffff007aa0390`、`IOService::waitForMatchingService=0xfffffff007a0c628`、
`waitForMatchingServiceWithToken=0xfffffff007a0c2e4`、`copyExistingServices=0xfffffff007a024dc`、
`IOService::registerService=0xfffffff007a018ac`、panic caller `0xfffffff007aed1c0`。

## 2. A/B 证据

| 项目 | xlt | TCG 对照 |
|---|---|---|
| 机器 | `-M xlt`（`xlt/build/xlt` 02d8e375…，QEMU 见 t211） | `-M virt`（`xlt/qemu/p2/boot.sh --machine virt`） |
| payload | `/home/lshan/xlt/p2-fixtures/boot/images/payload.bin` sha256 `74a987b8e6f9f3aec34129f2801463669c287683e4c565403736ad9f1198d9c6` | 同左 |
| varstore | `/data2/xlt-work/t145/vars-t145-7g.fd` sha256 `b5d61568…` | 同左（拷贝） |
| ESP | `/data2/xlt-work/t133/esp` | 同左 |
| 固件 | `/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd` | 同左 |
| 结果 | `BSD root: md0` 后 panic `IOKitBSDInit.cpp:1042 Assertion failed: pe` | 通过 `BSD root: md0`，加载 launchd，仅因 guest 用户态缺 `/usr/lib/libSystem.B.dylib` 在 initproc 处 panic；`grep -c IOKitBSDInit` = 0 |

TCG 串口：`/data3/xlt-logs/t222/tcg7g1/serial.log`（41,304 B，
sha256 `edc3681cfc7a3c862469609e40af5ff01b924f0929018c4fc400e105ce56b622`），
`GenericARMPE: platform "D22AP"` → `BSD root: md0, major 1, minor 0` 完整出现。
12G smp4 的 TCG 控制（t201 `tcg-check`，serial 263,612 B，`a286fa39…`）也到 launchd、无此 assert。

xlt 侧 t211 串口：`/data3/xlt-logs/t211/serial-7g.log`（53,625 B，
sha256 `93bb0dcd8d8770c9ca8096288a239712d79ef09ac30cd0102f4647bcc37a07b0`）。

## 3. 时间线测量（timed2 run）

为区分“等满 30 s 超时（PE 未匹配/未通知）”与“deadline 立即到期（计时/通知实现差异）”，
用实时 poller 在主机侧记录 `BSD root: md0`、`IOKitBSDInit.cpp:1042`、`panic(` 首次出现的时刻：

- run：`/data3/xlt-logs/t222/timed2`（命令见 §5），serial `/data3/xlt-logs/t222/timed2/serial.log`，
  timeline `/data3/xlt-logs/t222/timed2.timeline`。
- 首次 timed2 尝试（16:00 启动）在 BDS 撞上已知的 EDK2 `Pool.c(484)` 抖动，未到 BSD root。
  改用 t211 的同一场 boot 的**内核日志时间戳**直接定量（同为 xlt 引擎、同一 kernel：

  内核消息缓冲（`/data3/xlt-logs/t211/serial-7g.log`）：

  ```
  [256197.831810]: !BSD
  [256198.263992]: Added memory device md0/rmd0 …
  [256199.059413]: BSD root: md0, major 1, minor 0
  [256199.265141]: bsd_init: vfs_mountroot
  ```

  panic 头 `mach_absolute_time: 0xe90c43513cd` = 16,014,929,892,301 ticks；本内核 CNTFRQ
  = 62.5 MHz（`cntfrq_el0`，见 `xlt/src/p2.cpp` 的 timer 实现），换算 = **256,238.878 s**。
  因此 `vfs_mountroot` 日志 → panic ≈ **39.6 s**。作为对照，TCG 同 kernel
  （`/data3/xlt-logs/t222/tcg7g1/serial.log`）：`vfs_mountroot` @14.811 s → launchd 首条
  日志 @15.219 s，即 mount + `IOSecureBSDRoot` 只用了 **0.4 s**（TCG 上 wait 立即命中）。
  xlt 的 39.6 s 远大于 mount 路径本身（TCG 0.4 s；xlt 侧 `!BSD`→`vfs_mountroot` 的相邻步骤
  合计也只有 1.4 s），只能解释为 **30 s 等待真的睡满了并超时**；若 `setNotification` 返回 NULL
  导致立即返回，panic 应在 `vfs_mountroot` 后 1–3 s 内出现，而不是 39.6 s。

  结论：**(a) 成立** — PE 在等待窗口内没有被匹配/通知到（AN 或 MatchedState 未建立），
  而不是 deadline 计时或通知注册失败。剩余 ~9.6 s 是 mount 与引擎执行开销
  （xlt 上同等 guest 时间的工作比 TCG 慢，boot 整体 22 min guest 时间 vs TCG ~15 s）。

  附带观察（时间基）：xlt 的 `mach_absolute_time` 反映宿主 `CLOCK_MONOTONIC`（本次约 2.96 天
  上电），kprintf 时间戳因此从 254,852 s 起步；TCG 从 13.9 s 起步。对 **deadline 语义无影响**
  （绝对时基，差值正确），但会破坏"guest 从 0 开始计时"的可复现假设，已作为独立观察记录。

## 4. 已排除 / 待排除

已排除：

- **guest 环境**：payload、kernel（Mach-O 内嵌）、varstore 种子、ESP、EDK2 镜像与 TCG 完全一致；
  TCG 同配置通过。
- **matching 字典缺失**：反汇编显示 NULL 来自 wait 返回，`assert(matching)` 分支未走。
- **地址翻译/权限**：panic 是 guest assert，不是引擎 fault；且同一内核代码在 TCG 上执行到同一位置。
- **firmware 参与**：xlt 在 `jumping to f745d4a8` 后不再执行 AAVMF 代码。
- **内存大小布局**：已在 7G（及 12G TCG）对照；2G/4G 试验因固件/内存布局不可比，未作为证据。

已由 §3 定时排除：不是 deadline 立即过期 / `setNotification` 返回 NULL（那会 <2 s 返回）。

确认方向（下一任务的起点）：**（a）PE 在 30 s 窗口内未被匹配/通知**。进一步定位步骤：

1. 引擎加 call-hook（`registerService` `0xfffffff007a018ac`、`_IOServiceJob::startJob`、
   `doServiceMatch`、`copyExistingServices` `0xfffffff007a024dc`、`setNotification` 的 VA），
   记录调用/返回与线程上下文，确认 PE 的 `startMatching` 是否跑完、MatchedState 是否置位。
2. 若 MatchedState 已置位而 `copyExistingServices` 仍返回 NULL，则问题在匹配字典/provider-class
   语义或注册表遍历（键/属性比较）；若未置位，则追 `startMatching`/`_IOServiceJob` 调度
   （thread_call / 锁 / 唤醒语义）。
3. 同时检查 xlt 的 cooperative SMP-1 调度是否会饿死 IOKit 的匹配工作线程（当前 `-smp 1`）。

## 5. 最小复现

```bash
# xlt（-M xlt）
xlt/qemu/p2/boot.sh --machine xlt --smp 1 --mem 7G \
  --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  --vars /data2/xlt-work/t145/vars-t145-7g.fd \
  --esp /data2/xlt-work/t133/esp \
  --payload /home/lshan/xlt/p2-fixtures/boot/images/payload.bin \
  --timeout 2700 --out /data3/xlt-logs/t222/timed2

# TCG 对照（-M virt）
xlt/qemu/p2/boot.sh --machine virt --smp 1 --mem 7G \
  --vars /data2/xlt-work/t145/vars-t145-7g.fd \
  --esp /data2/xlt-work/t133/esp \
  --payload /home/lshan/xlt/p2-fixtures/boot/images/payload.bin \
  --timeout 900 --out /data3/xlt-logs/t222/tcg7g1
```

注意：xlt 7G 启动有 EDK2 `Pool.c(484)` 抖动（约三成），失败重跑即可；判定看 `serial.log`
里 `BSD root: md0` 之后是否出现 `IOKitBSDInit.cpp:1042`。

## 6. 所需文件清单（均已本地化，可直接交接）

- kernel + 符号：`/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/hakios-kernel`（Mach-O arm64，
  含符号；`kernel.syms` 同目录）。
- XNU 源码：`/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/xnu-src/xnu-8796.121.2/`
  （关键文件：`iokit/bsddev/IOKitBSDInit.cpp`、`iokit/Kernel/IOService.cpp`、
  `iokit/Kernel/GenericARMPE.cpp`、`bsd/kern/bsd_init.c`）。
- payload：`/home/lshan/xlt/p2-fixtures/boot/images/payload.bin`（sha 见 §2）。
- ESP：`/data2/xlt-work/t133/esp`；varstore 种子：`/data2/xlt-work/t145/vars-t145-7g.fd`（sha `b5d61568…`）。
- EDK2：`/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd`。
- 串口/时间线：`/data3/xlt-logs/t211/serial-7g.log`、`/data3/xlt-logs/t222/tcg7g1/serial.log`、
  `/data3/xlt-logs/t222/timed2/`。

## 7. 附带：同 PC 的 static-region abort（t211 P2WALK）

t211 里非致命的 data abort：pc `0xfffffff0076f76c8`（`_skmem_sysctl_init+0x18`，`str w8,[x0]`），
FAR `0xfffffff7e32d0000`，ESR `0x96000047`（translation L3），P2WALK 显示 leaf descriptor
lvl3=0。xlt 侧记录在 `/data3/xlt-logs/t211/err-7g.log`。TCG 7G 控制（相同 kernel）跑到 launchd
未出现同一 abort/panic，说明 skmem 写路径同样存在引擎侧差异（可能与我们 walker/TLB 对某页的
翻译/缓存有关），需要独立任务用 `XLT_P2_FAULT=1` + `p2walk.patch`
（`/data2/xlt-work/t210/p2walk.patch`）+ TCG 同 PC 对照继续定位；本报告不将其与 IOKit assert 混为
一因（前者发生在 BSD root 之前的 static 区写，后者是 BSD root 之后的 always-null wait）。

## 8. 回归

本任务纯诊断，未改动引擎源码；工作区在 t217 快照（HEAD `dacef5d` + 未提交 t217 修复），
`make -C xlt test` 27/27、P1/P2/mmu16k/distro 全绿沿用 t217 完成时数据。
未提交、未推送。
