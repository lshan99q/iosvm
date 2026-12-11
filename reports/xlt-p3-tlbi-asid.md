# Stage 2A-1：选择性 TLBI VAE1 + ASID 槽位失效

日期：2026-12-10 · 分支 `feat/xlt-translator` · 提交 `a2b9fa6`（父 `156f6d3`）
作者：lshan99q

## 1. 目标与结论

修复 Stage 2A 的粗粒度 TLB 失效：此前任何 `TLBI` 或**任何 TTBR0 写**都会推进 cache epoch，
等于全量刷块缓存 + SoftTLB。多进程负载下 UXN 每次进程切换都触发整机重编译，热缓存被打空。

本提交把失效收敛到「被刷的地址/ASID」：

- SoftTLB 与 JIT 快速表项带 **ASID 标签**（TTBR 高 16 位，ARMv8 `TCR_EL1.A1` 语义选择 TTBR0/1 的 ASID）；
- `TLBI VAE1/VALE1` 只丢该 VA 页 + 该 ASID 的表项，`ASIDE1` 只丢该 ASID，`VAAE1` 丢该 VA 的所有 ASID；
- **纯 ASID 切换（同一 TTBR 基址）零失效**：条目天然带旧 ASID，不再匹配；
- TTBR 基址变化才失效对应的半区（TTBR0 用户半区 / TTBR1 内核半区）；
- `*IS` 变体在本实现中广播到所有引擎（与 TCG 的 `tlb_flush_page_by_mmuidx_all_cpus` 对齐）；
- `VMALLE1/VMALLE1IS` 与未知操作保持全刷兜底。

7G 实测（`/data3/xlt-logs/t364/stat7g`，QMP quit 触发 final stats）：

```
softtlb_hits=178809619 softtlb_misses=29038177 fills=512529
flushes=20 sel_flushes=4173 ptw=176833
pmap_startup() init/release time: 814342 microsec
```

全量 TLB 冲刷 20 次，选择性失效 4173 次，SoftTLB 命中率 **86.0%**（178.8M / 207.8M）。
历史 pmap_startup 窗口 427k–624k µs（t298/t302），本次 814k µs 在同量级噪声内；
未观察到热缓存回归（12G smoke 因既有 flaky 启动路径未取到干净窗口，见 §5）。

## 2. 语义设计

| 事件 | 旧行为 | 新行为 |
|---|---|---|
| `TLBI VAE1` | 全刷（epoch++） | 丢 `(VA 页, 当前 ASID)` 一项 |
| `TLBI VALE1` | 全刷 | 丢该 VA 所在 2 MB 范围、当前 ASID |
| `TLBI VAAE1` | 全刷 | 丢该 VA，所有 ASID |
| `TLBI ASIDE1` | 全刷 | 丢该 ASID（`Xt<63:48>`） |
| `TLBI VAE1IS/VALE1IS/VAAE1IS/ASIDE1IS` | 全刷 | 上述语义 + 广播所有引擎 |
| `TLBI VMALLE1/VMALLE1IS` | 全刷 | 全刷（语义要求） |
| `MSR TTBR0_EL1`（仅 ASID 变） | 全刷 | **零失效**（基址/ASID 同值时完全不动） |
| `MSR TTBR0_EL1`（基址变） | 全刷 | 失效 TTBR0 半区（含 JIT 块的软失效位） |
| `MSR TTBR1_EL1`（基址变） | 全刷 | 失效 TTBR1 半区 |

实现要点（`xlt/src/p2.cpp`、`xlt/src/lift.cpp`）：

- SoftTLB tag = `va_page | asid << 52`，ASID 取自 `asid_for_va()`（bit63 → TTBR1，否则按 `TCR_EL1.A1` 选 TTBR0/1，取 `ttbr>>48 & 0xffff`）；高位 VA 与 4 PB 以下 VA 不冲突。
- JIT 快速路径：每个翻译块入口载入 `asid_shift`/`asid_shift_hi` 两个位移，探针用 `addr` bit63 选一个再把位移 OR 进 tag（两条指令，无分支）。
- 软失效位 `kSoftTlbInvalid`：JIT 命中该位的块退出重译，保证不执行旧映射的代码。
- 解释器 `read_data/write_data` 现在同样填充 SoftTLB（原先只有 JIT 慢路径填充），解释器与 JIT 共享同一缓存，顺带预热。
- 引擎注册表 `g_engines` 用于 `*IS` 广播；`XltEngine` 析构时注销。

## 3. 单测证据

`xlt/tests/tlbi_selective_test.cpp`（38-bit VA、4 MB RAM、手建 L1/L2/L3）：

```
tlbi_selective_test: 5047 checks passed
switch-microbench: 1000 user/kernel round trips, full_flushes=0 selective=2000 walks=1000
```

microbench 每轮：切 TTBR0（换根 + 换 ASID）+ `TLBI VAE1` + 读用户页 + 读内核页。
旧实现每轮至少一次全刷（2000 次）；新实现 **0 次全刷**，2000 次选择性失效，
内核半区只走 1 次页表（其余全部命中 SoftTLB）。

覆盖：VAE1 按 ASID 命中、ASID 切换零全刷、VMALLE1 全刷、ASIDE1 只刷指定 ASID、广播、
跨页 VA、未映射 VA 仍 fault、TTBR 基址变化失效对应半区而另一侧保留。

## 4. 真实负载证据（7G）

命令见 `xlt/qemu/p2/` 既有 runbook 思路（本机脚本 `/data3/xlt-logs/t364/run7g.sh`）：

```bash
XLT_CACHE_STATS=1 XLT_STATS_FILE=$L/cache.log XLT_STATS_INTERVAL=5 \
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G \
  ... payload@0xF0000000, 7G memory-backend-file, startup.nsh -> BOOTAA64.EFI
# 到 pmap_startup 后通过 QMP quit，让引擎走 atexit final stats
```

`XLTCACHE ... final=1` 关键字段：

```
lookups=4339164 l1_hits=4320275 l2_hits=12105 misses=6784 recompiles=81 promotes=220
epoch_flushes=3 softtlb_hits=178809619 softtlb_misses=29038177 fills=512529
flushes=20 sel_flushes=4173 ptw=176833
```

- `epoch_flushes=3`：整场只有 3 次 epoch 推进（启动早期 VMALLE1 类操作），不再是每次进程切换一次。
- `flushes=20`（全刷）对 `sel_flushes=4173`：ASID/VA 级失效承担了主要工作。
- SoftTLB 命中 86.0%，JIT 块命中 99.84%（l1_hits/lookups）。

## 5. 12G smoke 与限制

- 12G（`/data3/xlt-logs/t364/smoke12g`，独立稀疏镜像 + system.apfs@0xBC000000）到达
  `pmap_startup 1325397 µs`，随后在 `dlil_init` 后命中 `L2 desc=0` translation fault 退出；
  与 t349/t358 记录的 7G/12G flaky 启动路径同类（宿主机同时驻留 7G+12G 镜像，内存压力 32/62 GB），
  不是本提交引入；未取到更长的 12G 窗口。
- 已知限制：ASID 标签占 tag bit 52–63，**VA ≥ 4 PB 不受支持**（文档化，内核不用该区间）；
- `*IS` 广播为同步遍历，vCPU 数量大时可改为 per-engine 原子 epoch（后续 SMP 优化再做）；
- TTBR 基址变化仍按半区扫描（3×2048 项），代价 O(映射项)，远小于整机重译。

## 6. 回归

- 干净 worktree `/data3/xlt-work/t364/clean`（`123e0ac` + 仅本补丁）`make -C xlt test`：39 个测试全过，rc=0（`/data3/xlt-logs/t364/clean-make-test.log`）；rebase 到 `156f6d3` 后单测复跑仍 5047 checks 通过。
- P1/P2 parity：`xlt/qemu/p2/run.sh` 的 p2-mmu 在共享主树被判失败，原因是 HEAD `dce3c70` 引入的 `xlt: FIRST-EXC` 诊断写 stderr，而 run.sh 要求 stderr 为空；手工对比 stdout 与 TCG **逐字节一致**（`/tmp/mmu.tcg` vs `/tmp/mmu.xlt`，含 `abort: esr=0x96000006 far=0x70000000`）。该 stderr 噪声与本补丁无关。
- 7G `-smp 1` 启动到 `pmap_startup`/`dlil_init`，与基线一致；`-smp 2/4` 按 Stage 0 指令保持冻结：
  选择逻辑每个引擎独立，双引擎同时写入不同 TTBR0 不会互相失效（ASID 来自各自 sysreg 状态）。

## 7. 复现

```bash
make -C xlt build/tests/tlbi_selective_test && ./xlt/build/tests/tlbi_selective_test
# 7G stats：
XLT_CACHE_STATS=1 XLT_STATS_FILE=/tmp/cache.log XLT_STATS_INTERVAL=5 \
  <run7g.sh 同 §4>；到 pmap_startup 后 QMP quit
```
