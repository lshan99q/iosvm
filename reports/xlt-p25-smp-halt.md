# xlt `-M xlt` SMP：PSCI CPU_ON / CPU_OFF / `failed to halt -5` 归因（t358，2026-12-10）

基线：`a31aeb3`（MPIDR 修复后）+ `xlt/qemu/patches/0004-hw-arm-xlt-cooperative-smp.patch`（coop 调度 + PSCI）。
实验：`/data3/xlt-logs/t358/`（rep7=12G smp4，rep8/rep9=7G smp4，tcg7g-smp4 / tcg12g-smp4=TCG oracle）。
观测手段：引擎侧临时诊断（`XLT_SMP_DIAG=1`，仅 `/data3/xlt-work/t358/wt` 工作树，未提交仓库）——`xml_engine_run_vcpu` 的 slice reason、`reset_vcpu`/`stop_vcpu` 日志。

## 0. 结论（TL;DR）

1. **"PSCI CPU_ON 从未被调用" 在当前基线已不成立。** 三次运行各记录到 3 次 `XLTSMP cpu_on idx=1/2/3`，随后 `GenericARMPE: 4 of 4 processors are running`，AP 进入 `_cpu_idle`（`0xfffffff00744f358`/`0x…f3e4`，`_cpu_idle+0x1e4/+0x270`）并在 `wfi`/`halt` 之间轮转。旧行为（`mpidr & ~0xff` 过滤器 + 硬编码 MPIDR）已由 a31aeb3 修掉。
2. **`cpu N failed to halt with error -5` 与 CPU_OFF/WFI 无关，是 panic 同步路径缺少 Coresight 建模。** `-5 = DBGWRAP_ERR_UNSUPPORTED`；`ml_dbgwrap_halt_cpu` 在 `coresight_base[CORESIGHT_UTT]==0` 时直接返回。xlt 机器 FDT 没有 `reg-private`/`coresight-reg`，故恒为 0。后果只有：panic dump 里 `CORE 1..3: PC=LR=FP=0`（读不到状态），**不是** SMP 起不来的原因。
3. **CPU_OFF 语义正确且有实测通过路径**：rep9 记录 `XLTSMP cpu_off idx=1 pc=fffffff007474008`（符号 `_psci_smp_cpu_off+0x54`，XNU panic 的 halt-all 路径），下一 slice `reason=cpu_off` → 机器置 `cpu->off=true`。coop 循环按 `reason==3` 处理，符合 PSCI"停自己"语义。
4. **真正挡住 `-smp 4` 的是内核态数据/控制流被破坏**，7G smp4 两次运行分别命中：
   - rep8：`Kernel instruction fetch abort at pc 0xfffffff51bce8800`（该地址在 zone **GEN1** 数据区），`esr=0x8600000f`（EC=0x21 同级 EL 指令 abort，IFSC=0x0f permission fault L3），`cpsr=0x80400204`（EL1h），`pc==lr`，backtrace 末帧 `0xfffffff6e82f1180`（zone GEN2 数据），panic caller `_sleh_synchronous_sp1`——即内核从数据页取指/返回地址链已被写成 zone 指针；
   - rep9：`panic(cpu 1 …): ipc_hash.c:286 Assertion failed: entry == &table[index]`（在 `hakios: exec pid=1 path=/sbin/launchd` 之后）。
   同配方 TCG 7G/12G smp4 都跑到 launchd（`exec pid=1`），只死在 fixture 缺 `/usr/lib/libSystem.B.dylib` 的 initproc panic；**TCG 既无 fetch abort 也无 ipc_hash 断言**。
5. **12G smp4 的另一道门是"全核 idle 后丢唤醒"**：rep7 停在 `MiniIOMobileFramebuffer: painting a 1125x240 band`，随后 400 s 无进展；引擎日志显示 cpu0 在 `_cpu_idle`、cpu1..3 在 `_cpu_idle`（beat 持续），即 BSP 在等一个不会再来的唤醒/中断。

## 1. 证据时间线

### 1.1 CPU_ON 与 AP 运行（rep7/8/9）

```
XLTSMP cpu_on idx=1 pc=0 ctx=0        # 机器 xltm_psci_cpu_on: regs.pc=entry, x0=context
XLTSMP cpu_on idx=2 ...
XLTSMP cpu_on idx=3 ...
XLTSMP slice cpu=1 reason=halt pc=fffffff00787a3dc sp=…   # _putchar
XLTSMP slice cpu=1 reason=wfi  pc=fffffff00787a9fc sp=…   # _vprintf_log_locked
XLTSMP beat cpu=2 slices=60000 pc=fffffff00744f3e4        # _cpu_idle
```
说明：`xlt_engine_reset_vcpu` 被调用、AP 从 `entry` 起跑、进 idle；`GenericARMPE: 4 of 4` 之后 4 核都在跑（不是 DT 枚举假象）。

### 1.2 CPU_OFF 实测（rep9）

```
XLTSMP cpu_off idx=1 pc=fffffff007474008   # _psci_smp_cpu_off+0x54
XLTSMP slice cpu=1 reason=cpu_off pc=fffffff007474028 sp=…
```
来自 XNU panic 的 halt-all（`_psci_smp_cpu_off`），机器返回 0，下一块边界停核并标记 `off`；后续 `AFFINITY_INFO(cpu1)` 应为 1（off）。t357 12g-smp4 里 `psci: cpu 1 did not stop` 是 guest loader 在 panic 返回后自己做的探测（该字符串在 payload.bin 内），当 CPU_OFF 未被该路径触发时它会误报；本实验证明机器侧 CPU_OFF 正常。**结论：不需要改 PSCI CPU_OFF。**

### 1.3 `-5` 源码链

- `osfmk/arm/model_dep.c:1047` `ml_dbgwrap_halt_cpu(cpu, 0)`（panic 同步每核调用）；
- `osfmk/arm64/dbgwrap.c:104` `if ((cdp == NULL) || (cdp->coresight_base[CORESIGHT_UTT] == 0)) return DBGWRAP_ERR_UNSUPPORTED;`
- `osfmk/arm64/cpu.c:255-300` `configure_coresight_registers()`：仅当 DT 提供 `reg-private` 或 `coresight-reg` 才 `ml_io_map` 填 `coresight_base[]`；
- `osfmk/arm/dbgwrap.h`: `DBGWRAP_ERR_UNSUPPORTED = -5`（文案 "halt not supported for this configuration"）。
- xlt 机器 FDT（patch 0002/0004 的 `xltm_build_fdt`）只生成 `cpu@n` 的 reg/enable-method/enable-method，没有 Coresight 节点 → 恒 -5。
- 修点（可选、非阻塞）：在 FDT 加一个 `arm,coresight-cpu-debug` 兼容节点并在 `xltm` 里给 per-CPU UTT 寄存器做负偏移/存根，或让 `ml_dbgwrap_halt_cpu` 走 PSCI CPU_OFF 兜底，使 panic dump 能读 AP PC。**不要**把 -5 当 SMP 门来修。

### 1.4 7G smp4 的内核破坏（rep8/rep9）

rep8（serial `/data3/xlt-logs/t358/rep8/serial.log`）：
```
hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development
AVM Swap Subsystem is ON
... cpu 1/2/3 failed to halt ... Debugger synchronization timed out; waited 4800000 nanoseconds
panic(cpu 0 caller 0xfffffff007af7224): Kernel instruction fetch abort at pc 0xfffffff51bce8800, lr 0xfffffff51bce8800
  esr: 0x8600000f far: 0xfffffff51bce8800 cpsr: 0x80400204
  x19=x21=0xfffffff2ffd3c000 x20=x23=0x44000 x8=0xfffffff2ffd3c010
  fp: 0xfffffff6e82f7230  sp: 0xfffffff90a1c7b30
backtrace: lr 0xfffffff0072cfaac … lr 0xfffffff007aed1a0 lr 0xfffffff51bce8800 lr 0xfffffff6e82f1180
```
`0xfffffff51bce8800` 在 `Zone info` 的 **GEN1**（`0xfffffff51b9bc000-0xfffffff601e24000`）内；`0xfffffff6e82f1180` 在 GEN2。`pc==lr` 且帧链里出现 zone 地址 → 内核把数据当代码执行（坏 continuation/返回地址/函数指针），不是合法的 kernel text（0xfffffff007000000 起）。

rep9（`/data3/xlt-logs/t358/rep9/serial.log`）：
```
hakios: exec pid=1 path=/sbin/launchd
panic(cpu 1 caller 0xfffffff007aed1c0): ipc_hash.c:286 Assertion failed: entry == &table[index]
```
两次运行的失败点不同（fetch abort vs ipc_hash assert），说明是概率性内存/控制流破坏，不是单一确定 bug；共同点是都在 `exec pid=1` 附近、4 vCPU。

### 1.5 TCG oracle（同镜像/固件/参数）

- 7G smp4（`/data3/xlt-logs/t358/tcg7g-smp4/serial.log`，67,927 B）：`4 of 4` → `BSD root: md0` → `hakios: exec pid=1` → 启动 launchd → `initproc failed to start … Library not loaded: /usr/lib/libSystem.B.dylib`（fixture 根缺库，guest 侧问题）→ initproc panic。**无 fetch abort、无 ipc_hash、无 halt -5。**
- 12G smp4（`/data3/xlt-logs/t358/tcg12g-smp4/serial.log`，60,788 B）：同样到 launchd，`exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`（TCG 下 md0 无该文件路径）→ panic。
- 结论：xlt 的 smp4 内核破坏是**引擎特有**，不是 XNU/TCG 同配方行为。

## 2. 归因（给 code5 的修点）

| 现象 | 归因 | 优先级 |
|---|---|---|
| `cpu N failed to halt -5`，CORE1..3 PC=0 | 无 Coresight UTT 建模（panic 同步路径） | 低（可文档化；或加 coresight 存根） |
| CPU_OFF "did not stop"（loader 文案） | loader 自检；机器 CPU_OFF 实测正确 | 低（不改） |
| 7G/12G smp4：execve 阶段内核 fetch abort 到 zone 数据 / ipc_hash 断言 | 引擎在 4 vCPU 下破坏 guest 内核数据/返回地址链（JIT 或 P2 的 RPM/原子/栈访问语义） | **高** |
| 12G smp4：framebuffer painting 后全核 idle 不再醒 | 丢唤醒：coop `all_idle` + `g_usleep(200)` 与 timer/IRQ/SGI 唤醒路径 | **高** |

建议的下一步（成本低 → 高）：
1. **JIT vs P2 对照**：rep8/9 走的是默认 `XLT_JIT_MMU=1`（JIT path，见 `xlt/src/p2.cpp:2901` 附近的默认逻辑）。实测 `XLT_JIT_MMU=0`（纯 P2 全 MMU）在 7G 下 150 s 仅 1.5 KB serial（约慢 50×，见 `/data3/xlt-logs/t358/rep10`），不适合整机对照；应改为小 fixture（smp4 + execve/ipc_hash 最小场景）或直接在 JIT 侧加断言区分。
2. **写坏点定位**：在引擎侧对 `ret`/`br`/`blr` 目标做"必须落在 kernel text（0xfffffff007004000..+kernel size）或用户 EL0 映射"的断言（env 开关），首次越界即 dump 源寄存器/栈；对 `stp/str` 的 PA 落点做 guard（抓 zone 元数据被写）。
3. **ipc_hash 定点**：`XLT_IPC_DIAG` 探针在 rep5/9 一条未触发（lift 未命中 pc），需改为在 P2/JIT 的 `blr/ret` 处按 LR 值触发或直接 gdbstub 断在 `0xfffffff0072a1118`，确认 `entry` 与 `table[index]` 的实际值（复用 t358 的 `libxlt.a.bak-t358` 备份可回退）。
4. **丢唤醒**：检查 `all_idle` 睡眠期间 timer 到期是否被 `timer_update()` 重新拉高中断；对 WFI 核在 `g_usleep` 返回后强制一次 `gic_set_line(27/30)` 重算；确认 SGI router 在 WFI 下的注入（`inject_sgi` 是否置 pending 并唤醒 slice）。

## 3. 复现

```bash
# 7G smp4（fixtures）
Q=/data2/xlt-work/t356/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64
timeout 300 $Q -M xlt -accel xlt -smp 4 -m 7G \
  -drive file=fat:rw:<esp>,if=none,id=esp0,format=raw \
  -device virtio-blk-device,drive=esp0,bus=virtio-mmio-bus.0 \
  -device virtio-tablet-device -device virtio-keyboard-device -device ramfb \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=<vars.fd> \
  -device loader,file=/home/lshan/xlt/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
  -object memory-backend-file,id=ram,size=7516192768,mem-path=/home/lshan/xlt/p2-fixtures/boot/ram.img,share=on \
  -machine memory-backend=ram -display none -serial file:serial.log -monitor none -no-reboot
```

- 12G：`truncate -s 12G img; dd if=.../userland/system.apfs of=img bs=1M seek=3072 conv=notrunc,sparse; truncate -s 12G img`，`-m 12G`，mem-path 指向该 img，ESP 用 `/data3/xlt-work/t349/esp`。
- TCG oracle：把 `-M xlt -accel xlt` 换成 `-M virt,gic-version=3 -accel tcg,tb-size=384 -cpu cortex-a76`。
- 诊断开关：`XLT_SMP_DIAG=1`（本报告的引擎侧日志，工作树 `/data3/xlt-work/t358/wt`，**未提交**）。提交前回退：`cp libxlt.a.bak-t358 libxlt.a` 或从仓库重建；仓库内 `xlt/src`、`xlt/qemu` 未改。

## 4. 交付物与日志

- 本报告 `reports/xlt-p25-smp-halt.md`
- `/data3/xlt-logs/t358/rep{7,8,9}/`（serial + qemu.err + 引擎 XLTSMP 日志）
- `/data3/xlt-logs/t358/tcg{7g,12g}-smp4/serial.log`（TCG 对照）
- 引擎诊断改动仅在 `/data3/xlt-work/t358/wt`（不含仓库提交）
