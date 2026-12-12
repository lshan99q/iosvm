# t261 — `ml_get_interrupts_enabled()` 断言残留：归档定性与关闭

结论：在 HEAD `b43eb4c`（含 67505ad 的 SP-bank 同步修复）上，`machine_routines.c:2168 Assertion failed: ml_get_interrupts_enabled() == FALSE` **不再复现**（7G 实跑 5/5 无命中，`make -C xlt test` 32/32 PASS）。历史 3 次命中全部发生在 67505ad **之前**的构建上，与 t254 的 invalid-kernel-stack-pointer / fetch-abort 同族：C3「SP 内联写」使 `sp_el0/sp_el1` bank 与 `regs->sp` 失同步，异常入口/返回用陈旧 bank 恢复 SP，栈帧（含 `SPSR_EL1`/`ELR_EL1`）被覆盖后返回路径的 `PSTATE.DAIF.I` 变为 0，`rtclock_intr → ml_set_decrementer` 的断言点读到 I=0 即 panic。不是独立的 DAIF/ERET 逻辑错误，也不是 P2 IRQ 投递跨临界区。建议以「已随 67505ad（SP bank 同步）消失」关闭。

## 1. 任务与范围
- 任务：t254 残留——旧二进制 userspace 偶发 `machine_routines.c:2168 ml_get_interrupts_enabled()==FALSE`（t254 的 fix2、E53 各命中一次；t254 修复版 2/2 未复现）。要求：归档定性是否为无 SP 修复的旧构建特有；HEAD 复现则抓现场（DAIF/PSTATE/EL）；不争 t260 资源。
- 基线：`b43eb4c7192f296baa52bb6e1628447abf6f97e1`（feat/xlt-translator），共享树除未跟踪报告外干净。

## 2. 断言现场
- panic 行：`panic(cpu 0 caller 0xfffffff007aed1c0): machine_routines.c:2168 Assertion failed: ml_get_interrupts_enabled() == FALSE`（随后 nested panic 超限）。
- 断言点：VA `0xfffffff007464438` = `_ml_set_decrementer`
  - `0x7464438: mrs x8, daif`
  - `0x746443c..: tbz w8, #7, 0x7464464`（I 位为 0 才不跳）
  - `0x7464464`: panic 块；`0x7464480: bl 0x7aed1a0`（panic）
  - 文件串 `machine_routines.c` @VA `0x7098668`（payload 偏移 `0x94688`），行号 2168（`mov w1, #0x878`），表达式串 @VA `0x706591c`（payload `0x6193c`）。
- 调用者 BL 扫描（payload 反汇编）：`_rtclock_intr+0xe8`（0x74688cc）、`_setPop+0x50`（0x7468ac8）、`_SetIdlePop+0x70`（0x7468b4c）。
- fix2 日志符号化的触发链：`fleh_irq+0x3c → sleh_irq+0x48 → gic_irq_handler+0xc4 → timer_intr+0xe8 → timer_resync_deadlines+0x8c → rtclock_intr+0xe8 → ml_set_decrementer+0x4c → panic`。
- 语义：`ml_set_decrementer` 是定时器中断处理链上的函数，要求 EL1 上 DAIF.I=1（中断屏蔽）；断言失败说明该函数运行时 I=0。

## 3. 证据表

### A. 2168 的历史命中（全部 pre-67505ad 构建）
| 日志 | 时间 | 大小 | 构建 |
|---|---|---|---|
| `/data3/xlt-logs/t254/ring/serial.log` | 2026-12-08 05:19:33 | 21,576 B | 诊断 QEMU（ring buffer 版），C3 代码（无 67505ad） |
| `/data3/xlt-logs/t258/serial-t258C2.log` | 2026-12-08 04:00:57 | 22,867 B | C2 树二进制，`config-host.mak` 的 `SRC_PATH=/data2/xlt-work/t253/qemu/qemu-8.2.2-xlt`（实际 C3 代码，无 67505ad） |
| `/data3/xlt-logs/t254/fix2/serial.log` | 2026-12-08 06:03:33 | 21,560 B | 最终修复前二进制（`67505ad` 前的 D3599 构建） |

命中出现位置均紧接 `No POST boot-arg set.`（内核早期初始化、定时器中断首次投递阶段），不在 launchd 之后。

### B. HEAD 复跑（含 67505ad）
QEMU `74b5d09fd7f5ba395f57a810e3ef93979051e8240b99aec1361e09838a311739`（HEAD `b43eb4c`，`/data3/xlt-work/t260/qemu/...`）
| run | 时间 | 串口 | 结束状态 | 2168 |
|---|---|---|---|---|
| `t261 head1`（`-name t261h1`，timeout 900） | 07:49–08:04 | 9,766 B | 用户态 memorystatus 循环 | 0 |
| `t261 head2`（`-name t261h2`，timeout 700） | 07:52–08:03 | 9,106 B | 用户态 memorystatus 循环 | 0 |
| t260 `a1`（同一 HEAD 二进制） | 07:44–07:58 | — | 到 mac@70.2s，bench rc=247（采集侧，与本断言无关） | 0 |
| t254 `fixA`/`fixB`（cf1b6aba，post-67505ad） | 06:27 | 9,766 B ×2 | 用户态 memorystatus 循环 | 0 |

HEAD 运行 0 次 panic；均停在 `memory: free 1763 ...` 循环（launchd 未完成，属已知后续项，与断言无关）。

### C. pre-fix 自建复跑（`3599e50`，无 67505ad；QEMU `1e1ec1498907bb9cb02946c9c9dbeea9933ba3c19edc5020e1805f5b1b623705`）
| run | 串口 | 结束状态 |
|---|---|---|
| `pre1` | 22,858 B | `Invalid kernel stack pointer (probable corruption)`，pc 0x745a8d4、lr 0x745abac、sp=0、cpsr 0x604003c4 |
| `pre2` | 22,703 B | `Kernel instruction fetch abort at pc 0x0000000010624dd3, lr 同址`，cpsr 0x00400204 |
| `pre3` | 22,750 B | `Kernel instruction fetch abort at pc 0x0000125ac8616aed, lr 同址` |

pre-fix 3/3 失败，均为 SP 损坏家族的 panic（invalid SP / 跳垃圾地址），2168 未再出现（更罕见的表现形式，仅在历史 3 次日志中捕获）。

## 4. 机理
- 正常路径：IRQ 到达时 `take_irq` 保存 `SPSR_EL1/ELR_EL1`，置 `pstate=0x3c5`（DAIF 全屏蔽），`save_active_sp()/load_active_sp()` 经 `SP_EL1` bank 切换 handler 栈；handler 内 `MRS DAIF` 读到 I=1；`ERET` 恢复 `SPSR`（用户/被中断上下文的 I=0）——全程自洽。
- pre-fix C3：JIT 块内 `sub sp, sp, #N`、`mov sp, xM` 等只写块内 alloca（`regs->sp` 在块出口才落盘），`sp_el0/sp_el1` bank 停留在块入口前的旧值。IRQ 在块中途到达 → `take_irq` 把陈旧 SP 存回 bank → handler 以陈旧 SP 为栈 → handler 的 `stp/ldp` 覆盖被中断上下文的栈帧（含保存的 `SPSR/ELR`）→ `ERET` 从错误位置恢复 `PSTATE`/`ELR`，返回后的内核代码 DAIF.I=0 → `rtclock_intr → ml_set_decrementer` 断言命中。同一根因的其它表现：`sp=0` 的 invalid-kernel-stack-pointer、`pc=lr=0x10624dd3/0x125ac8…` 的 instruction fetch abort。
- 67505ad 修复：`emitFlushHotRegs()` 在 `sp_written` 时调用 `xlt_sp_write(cur_sp)`（同步 `regs->sp` 与活跃 bank）后再裸写 `CpuRegs.sp`；块出口与异常入口的 bank 一致 → 家族症状消失。

## 5. 结论与判定
- 判定：**非 HEAD 残留，关闭**。
- 依据链：(1) HEAD 5/5 实跑 0 次 2168 且 0 次 panic；(2) 历史 3 次 2168 全在 pre-67505ad 构建（含一次二进制污染样本）；(3) pre-fix 自建复跑 3/3 出现同族 SP 损坏 panic；(4) `make -C xlt test` 32/32 PASS；(5) 代码路径与 t254 报告 `reports/xlt-p3-sp-bank-desync.md` 一致。
- 限定：HEAD 的 7G 仍停在用户态 memorystatus 循环（launchd 未完成），属独立后续项；本结论仅覆盖 2168 断言。

## 6. 复现配方与产物
- HEAD 7G：`/data3/xlt-work/t260/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 -name t261hN -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none -drive if=pflash,format=raw,readonly=on,file=/data3/xlt-work/p2-fixtures/boot/images/efi64.fd -drive if=pflash,format=raw,file=<fresh vars> -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 -device virtio-blk-device,drive=esp0 -device loader,file=/data3/xlt-work/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on -display none -monitor none -no-reboot -serial file:<log>`（vars 取自 `/data2/xlt-work/t145/vars-t145-7g.fd` 的副本，避免写共享）。
- pre-fix：`git worktree add --detach /data3/xlt-work/t261/pre-tree 3599e50`；`QEMU_WORK_DIR=/data3/xlt-work/t261/preqa xlt/qemu/build-xlt.sh`（`qemu-8.2.2` 指向 `/data2/xlt-work/qemu-8.2.2`）。
- 产物：HEAD QEMU sha256 `74b5d09f…`；pre-fix QEMU sha256 `1e1ec1498907bb9cb02946c9c9dbeea9933ba3c19edc5020e1805f5b1b623705`；日志 `/data3/xlt-logs/t261/{head1,head2,pre1,pre2,pre3}.*`。
- 建议 hardening（本次未改仓，避免未提交测试变更）：在 `xlt/tests/fixtures/p2/irq/gic.c` 的 IRQ handler 里加 `if ((SYSREG_READ(DAIF) & 0x80) == 0) g_bad_daif++;` 并在 main 的成功条件里要求 `g_bad_daif==0`；或在 `p2_irq_test.cpp` 加「handler 内 MRS DAIF 的 I 位必须为 1」的断言。这样可在引擎层直接锁住"异常入口必须屏蔽 DAIF"的不变量。
