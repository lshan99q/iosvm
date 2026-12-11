# xlt 7G `-smp 4` nested panic 归因（t304，只读对照）

日期：2026-12-09 ｜ 基线：`823aad7`（F3 per-vCPU 状态） ｜ 日志：`/data3/xlt-logs/t304/`、`/data3/xlt-logs/t298/postpush-smp4/`
结论先行：**这是引擎侧独有的 nested panic，不是 XNU/TCG 同配方也会有的 panic**。TCG 同镜像同参数跑到同一阶段只 panic 一次、文本完整（`initproc failed to start … libSystem.dylib`）；xlt 在同一阶段（System 卷挂载后、`hakios: exec pid=1` 之前）进入“第 2 次 panic 才被记录、随后 125 次嵌套”的雪崩，且**第一现场的 panic 文本从未输出**。xlt 独有的直接推手是**跨 CPU debugger 同步失败**：3 次 `cpu_signal failed in DebuggerXCallEnter`（目标 CPU 的 `SIGPdisabled` 从未被 IPI 清掉）＋ PSCI `CPU_OFF` 未被模拟，导致 XNU 无法停住其他核、panic 路径自身重入。

## 1. 对照实验（同镜像/固件/参数）

| | TCG (`-M virt,gic-version=3`) | xlt (`-M xlt -accel xlt`) |
|---|---|---|
| 参数 | `-smp 4 -m 7G`，`edk2-debug/QEMU_EFI_64M.fd`，同 vars 种子 | 同左（`boot.sh --smp 4 --mem 7G --efi edk2-debug/…`） |
| 二进制 | `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64` | `/data3/xlt-work/t298/qemu/…xlt-build/qemu-system-aarch64` |
| serial | 67,840 B，sha256 `ce40fe8a97547bd0…` | 47,204 B，sha256 `273085b28371…` |
| 终点 | `hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development` → `/sbin/launchd` → `libignition: 1: initproc : 0x1` → **单次** `panic(cpu 1 caller 0xfffffff007837a24): initproc failed to start -- exit reason namespace 6 subcode 0x1 description: Library not loaded: /usr/lib/libSystem.dylib`，有 `Debugger message`、`CORE 0/2/3 PC=0xfffffff007461d68 (_machine_idle+0xf8)`、`** Stackshot Succeeded **` | `apfs: volume 0 "System" … 601951 blocks` 后**直接** `Nested panic detected - entry count: 2/3/4 …` → `Nested panic count exceeds limit 125` → `THE KERNEL LEFT CORE 1 RUNNING (the firmware says 0)`、`psci: cpu 1 did not stop: it is left running` ×2；**无任何 `hakios: exec`、`libignition`、第一现场 panic 文本** |
| nested | 无 | 有（125 上限） |

TCG 的 panic 是“initproc 启动失败（缺 libSystem）”，属于镜像/root 内容问题；xlt 连 `exec pid=1` 这条打印都没走到，因此在 **initproc exec（launchd 的 vnode 读 + Mach-O 加载/page-in + 线程创建）阶段**发生了第一次 panic。

## 2. xlt 时间线（`/data3/xlt-logs/t298/postpush-smp4/serial.log`）

```
[394449..394451] bsd_init → apfs 挂载 "System" 卷（45052 files / 601951 blocks）   ← 与 TCG 一致
[394452.022]      apfs: volume 0 "System" … 601951 blocks of 4096 used
[394452.157]      cpu_start() cpu: 0
[394452.161]      cpu_start() cpu: 1
[394452.247]      cpu_signal failed in DebuggerXCallEnter     ← 3 次
[394452.428]      cpu_signal failed in DebuggerXCallEnter
[394452.530]      cpu_signal failed in DebuggerXCallEnter
--- panic buffer ---
Nested panic detected - entry count: 2 panic_caller: 0xfffffff007305100
Nested panic detected - entry count: 3 panic_caller: 0xfffffff00742454c
Nested panic detected - entry count: 4 panic_caller: 0xfffffff00742454c
Nested panic count exceeds limit 125, machine will reset or spin
--- END OF LOG ---
```

- `0xfffffff007305100` = `_thread_invoke+0x570`（`bl _panic` 的下一条），对应 `osfmk/kern/sched_prim.c:3004`：
  `panic("thread_invoke: preemption_level %d, possible cause: %s @%s:%d", preempt_level, cause, file, line)`，
  cause 字符串二选一："blocking while holding a spinlock, or within interrupt context" / "unlocking an unlocked mutex or spinlock"。
  → **能记录到的第 2 次 panic 是内核不变式被破坏：切到用户线程（launchd）时 preemption_level ≠ 0**。
- `0xfffffff00742454c` = `__cnputs+0x0`（控制台输出返回地址）→ 第 3..125 次 panic 全部发生在 **panic 日志打印路径自身**（console 在 panic 中重入），所以第一现场的 panic 文本从未落盘。
- entry count 2 的 `db_panic_str` 为 NULL（serial 里没有 "Nested panic string"），即第 1 次 panic 没有带字符串（`panic_plain`/断言**之前**的 `Debugger()`/`panic_trap_to_debugger` 缺省路径），其 caller 未落盘。
- 附带平台差异（只在 xlt 出现）：`pe_arm_map_interrupt_controller: failed to find the interrupt-controller`、`pe_arm_init_debug: failed to find cpu-debug-interface`；`cpu_signal failed in DebuggerXCallEnter` 说明 **IPI(SGI) 没能让目标 vCPU 进入异常并清 `SIGPdisabled`**；`psci: cpu 1 did not stop` 说明 **PSCI CPU_OFF 未生效**。

## 3. 归因

1. **非 TCG 共享**：同镜像同参数 TCG 只 panic 一次且文本完整（initproc/libSystem），无 nested、无 `SIGPdisabled`/PSCI 报错。xlt 的 nested 雪崩和跨核停核失败是引擎/平台层问题。
2. **直接推手（引擎）**：`DebuggerXCallEnter` 的 `cpu_signal` 对 3 个目标 vCPU 全失败（`osfmk/arm/cpu_common.c:483`：目标 `cpu_signal` 带 `SIGPdisabled` 直接返回 KERN_FAILURE；`osfmk/arm64/cpu.c:822` 初始化即置 `SIGPdisabled`，`osfmk/arm/cpu_common.c:595-598` 在收到 IPI 时才清）。→ xlt 的 GIC SGI 投递/目标核 WFI 唤醒/IRQ 解除屏蔽至少有一环不工作，panic 调试器无法停住其他核。
3. **第一现场未明**：第 1 次 panic 的 caller 未落盘（entry 1 未进 paniclog，文本被 console 重入吞掉）。但紧随其后的第 2 次 panic（sched_prim preemption_level）说明第一次 panic 发生后内核已在“持锁/关抢占”状态里被中断或继续调度。可能是：
   - 引擎在异常注入（IRQ/fault）时未保持 EL1 临界区语义，导致 `preempt_count` 泄漏后仍进入 `thread_invoke`；或
   - 引擎在 initproc exec 的访存上抛错→XNU 走 panic→panic 控制台输出路径在 xlt 上再次触发异常（`__cnputs` 雪崩），把第一现场盖掉。
4. **旁证（引擎缺陷，不一定是本次第一现场）**：xlt guest 时间基 = host 计数器——xlt 侧内核日志从 `[394423]` 起（≈host uptime 394-395k 秒），TCG 同镜像从 `[8.6s]` 起；说明 `CNTPCT/CNTVCT` 未按虚拟时钟/CNTVOFF 虚拟化，所有以绝对时间计的超时（含 `cpu_signal`/panic 相关超时）在 xlt 上按真实墙钟流逝，会放大“超时提前”类问题。
5. **gdb 不可用旁证**：`-M xlt` 机器 init 时没有 CPU，`-gdb` 直接报 `gdbstub: meaningless to attach gdb to a machine without any CPU`（t302 的 gdb 采样对象是 TCG virt，不是 xlt）。这也意味着 QMP `info registers`/`x-query` 拿不到 xlt guest 寄存器，事后只能靠串口/paniclog/内存 dump。

## 4. 给 code5 的修点（按优先级）

- **P0 跨核 SGI/IPI 投递**（否则任何 SMP panic 都无法定位）：在 xlt 的 GIC 模型里验证 guest `ICC_SGI1R_EL1` 写 → 目标 redistributor pending → 目标 vCPU WFI 唤醒 → 目标核 `ICC_IAR1_EL1` 读到假 IRQ；重点看 `xlt/qemu/hw/arm/xltm.c`/`hw/intc/arm_gicv3*` 与 per-vCPU 唤醒路径。验收：`-smp 4` 下 3 次 `cpu_signal failed` 消失、`CORE 1/2/3` 能停在 `_machine_idle`。
- **P0 PSCI CPU_OFF**：实现/vCPU park，验收 `psci: cpu 1 did not stop` 消失、`THE KERNEL LEFT CORE 1 RUNNING` 不出现。
- **P1 时间基虚拟化**：`CNTPCT_EL0`/`CNTVCT_EL0` 用 QEMU virtual clock（`qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)` 或 timer 模型），`CNTFRQ_EL0` 固定，`CNTVOFF_EL2` 生效；验收 7G 启动日志时间戳从 `[0.x]`/`[8.x]` 起，与 TCG 同量级。
- **P1 DTB 平台节点**：`SecureDTFindEntry("interrupt-controller","master")`（名字必须是 `interrupt-controller`，compatible 需含 `master`）与 `device_type="timer"`、`/cpus/cpu*/cpu-debug-interface` 节点，消除 `pe_arm_map_interrupt_controller`/`pe_arm_init_debug` 失败（gPicBase/gTimerBase 为 0 会波及后续 IPI/timer 路径）。
- **P2 诊断增强**：在 xlt 的异常注入点记录 `preempt_count/(_preempt_count?)` 与 `db_entry_count`；或在 `ERET to EL0` 且 `preempt_count != 0` 时先落一条串口日志（帮助下次直接拿到第一现场）；另外 gdbstub 需要 `-M xlt` 在 machine init 前就登记 CPU（或提供 `-smp N` 的 `cpu` 对象），否则无法调试。

## 5. 复现

```bash
# TCG 对照（19s 到 panic，稳定）
cd /data3/xlt-work/t298/tree
./xlt/qemu/p2/boot.sh --machine virt --smp 4 --mem 7G \
  --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  --vars /home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd \
  --timeout 900 --out /data3/xlt-logs/t304/tcg-smp4 \
  --qemu /home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64

# xlt（47,204 B nested panic；7G flaky，失败重跑）
cd /data3/xlt-work/t298/tree
./xlt/qemu/p2/boot.sh --smp 4 --mem 7G \
  --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  --vars /home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd \
  --timeout 900 --out /data3/xlt-logs/t304/xlt-smp4-repro \
  --qemu /data3/xlt-work/t298/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64
```
（`boot.sh` 每次会复制 vars 种子到 `$OUT/vars.fd`；镜像是 `hakios-xnu-m1-initproc-2026-12-05`。）

## 6. 留待确认

- 第一现场 panic 的 caller/文本：需要 P0 修好后再跑一次 `-smp 4`，届时 `entry count` 应停在 1，serial 会直接给出第一现场（或 `Debugger message`）。
- 若修好 P0/P1 后 xlt 仍在该阶段 panic，可与 TCG 的 `initproc failed to start … libSystem` 对比是否为同一镜像根分区问题（TCG 侧已能复现 initproc 失败，属镜像内容问题）。
