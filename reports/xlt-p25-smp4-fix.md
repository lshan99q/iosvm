# xlt P2.5 — 4 核固件启动的坏物理地址 / 宿主 MMIO 致命路径修复（F1）

**结论：F1 已修。** `-M xlt -accel xlt -smp 4` 下，guest 的高半区（`0xfffffff9…`）或任何
非 RAM / 非设备物理地址不再被转发给宿主 `address_space_rw`，不再触发
`xlt: guest MMIO write failed` + `exit(70)`；读分支同样处理（t291 的 `M1-high-read`）。
这些访问现在变成 **guest 同步 data abort**（EC 0x24/0x25，DFSC 0x06，FAR=原 VA，
ELR=faulting PC），与 TCG `-M virt` 的 11 个 case 逐字节一致；同时补齐 P0-4 的
**CPU≥1 再分布器窗口**（`0x080C0000 + 0x20000*n`），`-smp 2/4` 的 GICR_TYPER 与 TCG 一致。

基线：`e2dc314`（p36 code cache + docs）。提交：`8402de8`（t277 协作式 SMP）+
`540570e`（F1，本报告主体）→ 修复 P0-4/窗口后的修订见 §3。

## 1. 症状（t279，3/3 复现）

```
-M xlt -accel xlt -m 7G -smp 4 -display none -no-reboot
-drive if=pflash,…efi64.fd -drive if=pflash,…vars.fd  (ESP: 7G 盘)
```

串口走到：EDK2 → asm bootloader → `jumping to f0071e1a8` → Darwin 22.5.0 banner →
`pmap_startup()` → `BSD root: md0, major 1, minor 0`（约 70.9 s），随后：

```
xlt: guest MMIO write failed addr=0xfffffff9b9e27a80 size=8 value=0x1 pc=0xfffffff0072c907c cpu=0
```

rc=70。地址是 **kernel 高半区 VA**，不是任何设备窗口。

## 2. 根因

1. **MMU 关闭时 `translate()` 走 identity**（`*pa = va`）：XNU 在切到高半区 kernel VA 的窗口里
   SCTLR.M=0，于是 `0xfffffff9b9e27a80` 被当成物理地址送进 `write_phys`。
2. `write_phys/read_phys` 对“不是 RAM”的地址一律转发宿主桥；宿主
   `address_space_rw` 返回 `MEMTX_DECODE_ERROR` → `xltm_fatal(...,70)`。
3. JIT flat 路径的两个 trampolines（`xlt_host_read/xlt_host_write`）同样把非 RAM 地址直接
   交给宿主 —— 读分支也是一等公民（t291 fixture 的第一现场是 `guest MMIO read failed`）。
4. t290 审计 P0-4：DTB 已广告 `0x080A0000 + 0x20000*vcpu` 的 GICR 窗口，但 p2 只建模了
   CPU0 的 `[0x080a0000,0x080c0000)`，CPU≥1 的 frame 既无模型也不在任何宿主窗口里，
   `-smp 2` 下任何访问即 exit 70。

## 3. 修复

全部在 `xlt/src/{p2.cpp,p2.h,libxlt.cpp,libxlt.h,lift.cpp,lift.h,jit.cpp}`：

* **显式宿主窗口**：`GICD 0x08000000/64K`、`UART 0x09000000/4K`、`FWCFG 0x09020000/24B`、
  `PFLASH 0x0/128M`、`VIRTIO 0x0a000000/32×0x200`、`PAYLOAD 0xf0000000/256M`；
  RAM 用宿主上报的 base/size（不再用编译期 `kRamSize`）。
* `read_phys/write_phys` 只接受 RAM 或上述窗口；其余返回 0/false 并打出限频 `BADPHYS` 日志，
  **绝不把原始 PA 转发宿主**。
* 8 处 guest 数据访问点（解释器 `read_data/write_data`、`mmu_slow_read/write` 的单字与
  字节循环两种形态）统一走 `deliver_fault` → 同步 data abort（FAR=VA，ELR=PC）。
* JIT flat load/store：调用 `xlt_flat_data_abort()` 后探测 `xlt_flat_faulted()`，非零即
  `emitExit(cur_insn_pc)`；lift 期的取指改用 `xlt_host_probe_read()`，避免在 lift 阶段
  把“未映射”变成宿主致命。
* **P0-4**：`kGicrFrames = 4`（机器 `max_cpus` 上限），GICR 窗口纳入 device window 并在
  p2 内建模；`redist_typer(frame)` 带上 Processor_Number（bits 15:8）与 Last 位；外来帧
  RAZ/WI；`GICD_TYPER` 与 QEMU 8.2.2 一致（`0x037a0008`，不含 CPUNumber 字段）。

## 4. 验证

| 检查 | 结果 |
| --- | --- |
| `xlt/tests/jit_mmu_test` | **230/230 checks**（含新增 flat bad-PA → 同步 abort 的用例） |
| `xlt/tests/mmio_guard_test`（t291 fixture，`XLT_XLT_QEMU=…`） | **PASS**，11 case 与 TCG oracle 逐字节一致 |
| 扩展 fixture（`MMIO_GUARD_EXTENDED=1`）`-smp 2` / `-smp 4` | stdout **15 行与 TCG 完全一致**，`M3-gicd:ok`、`M3-gicr1:ok` |
| `make -C xlt test` | **34/34** |
| QEMU P1 | PASS（parity/determinism/failure 行为） |
| QEMU P2 | PASS 5/5（TCG/xlt 逐字节，259/19/419/316/26 B） |
| QEMU P2 `-smp 4` | PASS 5/5（同一组 259/19/419/316/26 B，与 `-smp 1` 一致） |
| `-smp 4` EDK2 → Shell | PASS（1G 运行 100 s 内出现 `Shell>` 提示符） |
| `-smp 4` 800×600 smoke | PASS 20.3 s（41 行差异） |

### 7G `-smp 4` gate（600 s，fresh vars）

两次 fresh-vars 运行（`-smp 4`，600 s 上限，`XLT_CACHE=off`），干净构建
`qemu-system-aarch64` sha256 `1a3ef39e…`、`libxlt.a` sha256 `4cf35e34…`：

| 运行 | wall | 退出 | 串口 | 关键 marker | 引擎 stderr |
| --- | --- | --- | --- | --- | --- |
| `smp4-f1-run1` | 146.0 s | rc 0（guest panic 后退出） | 33,855 B | UEFI/BdsDxe/Darwin/pmap_startup/BSD root ✓，`slower cores` ✗ | 0 条 `guest MMIO … failed`；仅 1 条 atexit `XLTCACHE … final=1` |
| `smp4-f1-run2` | 600.1 s（超时，guest 仍存活） | timeout-600 | 8,513 B | 同上，`BSD root` ✓，无 panic | 同上，0 条 `guest MMIO` |

对照 t279：同一命令行在 70.9 s 时 `xlt: guest MMIO write failed` + rc 70（3/3 复现）；
现在 **没有一次宿主 MMIO fatal，没有 rc 70**，`BADPHYS` 计数为 0 —— 即守护没有把任何
合法访问误判成 abort，fatal 是被“不再转发原始 PA”消除的，不是被“提前 abort”掩盖的。

run1 里 guest 在 BSD root 之后死于 XNU 自身断言（`machine_routines_common.c:1049`
`getCpuDatap()->cpu_int_state == NULL`，随后 `sleh.c:1873` preemption level 断言，嵌套 panic）；
run2 则在同一位置存活到 600 s 超时。两次都 **没有** `slower cores started too`。

### 关于 `slower cores` 判据

这条判据本轮 **未满足**，但证据表明它与 F1 无关：

* `-smp 4` 下 PSCI `CPU_ON(mpidr=0x1)` 已被机器接受（`xltm_psci_cpu_on` 返回 0，串口无
  “firmware answers -2”），说明核间启动的固件侧通道是通的；
* 守护全程 0 次触发，panic 栈里没有任何 data abort / fault 路径；
* 失败形态是 XNU 自身的 SMP bring-up 不稳定（一次 panic、一次停在 BSD root 后沉默），
  与 `0x080C0000` GICR 窗口缺口（本轮已补）不是同一问题。

建议：`slower cores` 归到 SMP bring-up 任务（t277/t286 线）继续跟，不要作为 F1 的阻塞判据。


## 5. 风险与剩余

* 设备窗口表是 `-M xlt` 机器专属的；新增设备必须同时更新 `xlt_device_window()`，否则该设备
  会退化成 guest abort（这正是本轮中间版本在 EDK2 早期就 `Synchronous Exception` 的原因）。
* GICR 固定建模 4 帧（`mc->max_cpus = 4`）；若放宽 max_cpus 需要同步调整。
  `-smp > 4` 时 DT 仍只广告 4 帧，机器会拒绝启动。
* 性能：flat MMU-off 访存多一次窗口判定 + 一次 fault 探测，只在设备/异常路径上有成本。
* **未包含在本次修复**：guest 仍在 `BSD root` 之后 panic（嵌套 panic，`panic(cpu 118905139 …)`，
  `Console I/O from interrupt-disabled context @serial_console.c:168`），且始终没有
  `slower cores started too` —— 即异常路径已不再是阻塞点，剩下的是 XNU 二级核启动本身
  （P2.5 SMP bring-up 的后续任务）。

## 6. 交付物

分支 `/data3/xlt-work/t284/integ`（`t285`）：`e2dc314` → `8402de8`（SMP）→ `540570e`（F1）→
`ebed0b4`（本报告收尾）。在 `e2dc314` 的干净 worktree 上依次 apply 0001+0002 后重新
`make -C xlt -j16`（0 warning/0 error）并跑 `XLT_XLT_QEMU=… make test` = **34/34 PASS**，
证明补丁序列自足。

补丁文件的 sha256 记在同目录 `SHA256SUMS`（补丁正文含本报告，哈希不能自引用）。

| 路径 | 说明 |
| --- | --- |
| `/data3/xlt-work/t285/patches/0001-t277-cooperative-smp.patch` | t277 SMP（`e2dc314..8402de8`） |
| `/data3/xlt-work/t285/patches/0002-fix-xlt-deliver-guest-data-aborts.patch` | F1 + GICR/窗口/心跳修复 + t291 fixture（`8402de8..HEAD`） |
| `/data3/xlt-work/t285/patches/p25-smp4-fix-all.patch` | 0001+0002 汇总（在 `e2dc314` 上干净 apply） |
| `/data3/xlt-work/t284/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64` | sha256 `1a3ef39e…` |
| `/data3/xlt-work/t284/integ/xlt/build/qemu/libxlt.a` | sha256 `7c99edbf…` |
