# 默认关闭热循环 O2 晋升（t380）

日期：2026-12-10 · 基线 `2741580` · 提交见 §5 · 日志 `/data3/xlt-logs/t378/{t378-run1,t380-7g,t380-7g-mmu0}`

## 1. 改动

```diff
--- a/xlt/src/libxlt.cpp
+++ b/xlt/src/libxlt.cpp
-        const uint32_t loop_hot = loop_hot_env != nullptr ? ... : 2u;
+        const uint32_t loop_hot = loop_hot_env != nullptr ? ... : 0u;
```

- `XLT_LOOP_HOT` 默认 `2 → 0`：**默认不再根据回边次数把块晋升到 O2**；`XLT_LOOP_HOT=<n>` 仍可 opt-in。
- 源码注释写明依据：7G 冷启动 4,999 vs 418 次晋升、wall 276.3 → 121.9 s，执行侧计数不变。
- `docs/xlt-translator.md` 分层段落同步：晋升阈值写 256（与代码一致），新增一段说明“热循环晋升默认关、冷启动优先、按需 opt-in”，并链到本报告与 `xlt-p3-perf-breakdown.md`。

## 2. 7G 复测（smp1，fresh vars，默认参数）

| 指标 | t378 默认(=2) | t378 A/B(=0) | **t380 默认(=0, 本次)** |
|---|---|---|---|
| wall | 276.31 s | 121.94 s | **121.33 s** |
| `jumping to` | 71.68 | 37.24 | **34.84** |
| `Darwin Kernel` | 78.08 | 39.84 | **37.44** |
| `pmap_startup` | 80.89 | 41.45 | **39.04** |
| `launchd` | 151.77 | 71.08 | **68.88** |
| `errno 8` | 176.60 | 84.29 | **82.69** |
| `promotes` | 4,999 | 418 | **423** |
| `opt_jit_ns` | 163.14 s | 52.64 s | **53.31 s** |
| `translate_ns` | 3.79 s | 2.46 s | **2.49 s** |
| `chains` | 269.6M | 263.3M | **269.6M** |
| `softtlb_hits/misses` | 587.3M / 130.4M | 577.3M / 129.4M | **577.9M / 128.8M** |
| 引擎线程 CPU | 194.0 s | 84.3 s | **85.8 s**（llvm 57.0% / JIT 12.6%） |
| 结果 | panic errno 8 | panic errno 8 | **panic errno 8**（guest 72.57 s） |

复跑（rebase 到 `296e936` 后的最终二进制，机器上另有一个 TCG 12G 跑，wall 略高属噪声）：
wall **122.33 s**、pmap **39.44 s**、promotes **428**、`opt_jit` **53.88 s**、`translate` 2.49 s。

与 A/B 一致（wall 差 0.6 s、opt_jit 差 0.7 s，属噪声）。**TCG 同机 7G = 15.86 s**（t258/t368 数据）→ xlt 从 17.4× 降到 **7.65×**。

## 3. 追加 A/B：`XLT_JIT_MMU`（captain 要求）

- **默认值**：`XLT_JIT_MMU=1`（`xlt/src/p2.cpp:3076-3083`；显式 `=0` 或 legacy `XLT_MMU_JIT` 才切 flat）。
- **mmu_on 的访存路径**：JIT 内联 —— `emitLoad/emitStore` 先比对 `tlb_epoch` + tag，命中直接取 `JitTlbEntry.addend` 加偏移（`xlt/src/lift.cpp:899-1035`）；只有 miss 才调用 C 函数 `xlt_mmu_slow_ld/st`（lift.cpp:1036-1051）。本轮 7G：**inline 命中 577.9M / 慢路径 128.8M = 81.8% / 18.2%**。
- **`XLT_JIT_MMU=0` 实跑**：400 s 预算内 serial 只有 78 B（`UEFI firmware …` 横幅），之后 >200 s 无进展，
  SIGPROF 每个符号只有 1 个样本（引擎线程近 0 CPU）→ **flat 模式跑不动 7G 固件，无法给出 wall/opt_jit 对比**。
  结论：默认必须保持 `1`；`=0` 只作回归对照开关。
- 因此 122 s 的“10 MIPS”**不是**慢路径导致的：JIT 代码执行只占引擎 CPU 12.6%（≈10.8 s），
  710M insns / 10.8 s ≈ **65 MIPS**；剩余 wall 是编译（53 s）+ 非引擎等待（≈36 s）。

## 4. 回归（全部用 t380 编译产物）

| 项 | 结果 |
|---|---|
| `make -C xlt test` | **39/39 PASS**（3m26s） |
| P1 | **PASS**（accel-needs-machine rc=1 等） |
| P2 `run.sh` | **PASS**（最终二进制复跑）：mmu 259 B、svccarry 109 B、pstate 1 B、semihost 19 B、exc 419 B、irq 316 B、exc-off 26 B、uaddlp 759 B，TCG/xlt 逐字节一致 |
| mmu16k | **470 B，sha256 `3e5b9b54…`**（与基线一致） |

## 5. 提交

- `perf(xlt): default hot-loop O2 promotion off for cold start`（仅 `xlt/src/libxlt.cpp`、`docs/xlt-translator.md`；author/committer lshan99q）
- 基于 rebase 后的远端 tip `296e936`；共享树 WIP 未触碰（只在隔离 worktree `/data3/xlt-work/t380` 操作）。

## 6. 复现

```bash
# 7G（fresh vars，默认参数）
XLT_CACHE=off XLT_CACHE_STATS=1 XLT_HOST_PROF=1 \
  python3 /data3/xlt-logs/t378/run7g-prof.py t380-7g \
  /data3/xlt-work/t378/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 /tmp/t380-7g.img 400
# mmu 对照
XLT_JIT_MMU=0 ... run7g-prof.py t380-7g-mmu0 ...
```
