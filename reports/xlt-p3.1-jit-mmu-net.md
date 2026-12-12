# xlt P3.1 — JIT-MMU 安全网、精确故障交接与 `DC ZVA` 实施报告

> 状态：已在隔离 worktree `/data2/xlt-work/p31`（基线 `8236bab`）完成实施与全套验证；**未触碰共享 worktree 源码、未合并、未推送**。
> 产物：可干净 apply 的补丁 `/data2/xlt-work/p31/p31.patch`（1,908 行，9 文件 `+1469 / -40`，sha256 `479ecbd2ffc1bb5559a4a32fd0ea75707909322f4b93eb9ee990e065ca47414c`）。

---

## 1. 交付改动汇总

灰度开关：**`XLT_JIT_MMU=1`**（默认关闭；关时走原有分支，行为与 HEAD `8236bab` 完全一致，仅额外修复了 flat JIT 长期漏掉的 `DC ZVA` 实现）。

| 文件 | 行数变化 | 关键改动 |
|---|---|---|
| `xlt/src/p2.h` / `xlt/src/p2.cpp` | +38 / +379 | 新增 `JitExitReason::{kNormal,kSyncFault,kStepInP2}`、`PendingFault` 字段、`mmu_slow_read/write()`（跨页先验全部字节再写、故障只记录不改寄存器）、`commit_pending_fault()`（清 local monitor 后调 `take_exception()`）、`step_one()`（精确单步 P2 解释执行）、`poll_irq()`（`timer_update` + `gic_irq_pending` → `take_irq`）、`mmu_mode()`、`code_epoch`/`tlbi()`；在 `XLT_JIT_MMU=1` 下解耦 `enabled()` 对 `SCTLR.M` 与 `gic_active` 的锁死 |
| `xlt/src/lift.h` / `xlt/src/lift.cpp` | +16 / +261 (-20) | 新增 `TranslateOptions` 与 `Region::{jit_mmu,mmu_on,page_base,page_end,pa_page,cur_insn_pc,a_slow_val,a_loop_budget}`；`emitLoad`/`emitStore` 在 `mmu_on` 下调慢路径并在故障时跳统一 `exit_bb` 刷全 `CpuRegs`/`SP`/`NZCV`；`emitAlignFaultCheck` 改为交接 DFSC `0x21`（区分 STXR/STXP 写标志）；`AT`/`ERET`/`WFI`/`WFE`/`SVC`/`BRK`/未 lift/未定义编码统一 `emitFallbackToP2` 走 `kStepInP2` 消除 `host_fatal`；补齐 **`DC ZVA`**（`0xd50b7420`，64B 对齐清零写）；补 `TLBI`/`IC`/`ISB` 钩子与 `MSR`/`MRS` `SP_ELx`/`SPSel` 预刷回；`branchTarget()` 实施 **4 KiB 单页切分 + 4096 次向后回边 IRQ 预算** |
| `xlt/src/jit.h` / `xlt/src/jit.cpp` | +4 / +20 (-8) | 透传 `TranslateOptions`，注册 7 个 P3.1 C helper 符号，在 `jit_mmu` 下用唯一符号名 `g<pc>_<serial>` 避免重译同 PC 冲突 |
| `xlt/src/libxlt.h` / `xlt/src/libxlt.cpp` | +7 / +218 | 新增 `xlt_mmu_slow_ld/st`、`xlt_record_sync_fault`、`xlt_record_align_fault`、`xlt_request_p2_step`、`xlt_tlbi`、`xlt_ic_invalidate`；在 `LibXlt::run()` 新增 `XLT_JIT_MMU=1` 独立调度循环（16K 槽 `(va, pa, mmu_mode, code_epoch)` Code Cache、块边界 `poll_irq()` + `has_illegal_state()`、I-TLB 取指异常投递 + fault-streak 防死循环、`kSyncFault`/`kStepInP2` 交接） |
| `xlt/tests/jit_mmu_test.cpp` | +566 | 新增自包含单元测试（43 项检查，覆盖 Data Abort 精确交接、寄存器/SP/NZCV 刷回、`DC ZVA`、`AT`/`SVC`/`0xe7ffdeff`/LSE 对齐 fault、20 ms 定时器打断 >4096 次回边紧循环、以及默认关闭回归护栏） |

补丁验证：`git archive 8236bab` 干净工作目录执行 `git apply --check /data2/xlt-work/p31/p31.patch` → **`CLEAN APPLY OK`**。

---

## 2. 构建与验证结果

### 2.1 编译与单元测试（`make -C xlt test`）
- `xlt/src/` 编译 **0 warnings**（全部 warning 仅来自 `/usr/lib/llvm-18` 系统头）。
- CLI 二进制：`/data2/xlt-work/p31/xlt/build/xlt`（sha256 `d67a6554331bc81e859712ed240b144c22a6fc49bd0a77dde1589a98cc67a2ff`）。
- 隔离 QEMU：`/data2/xlt-work/p31-qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`（sha256 `594dab8ef2bed8c552c37093dd2b3dcfd9e102d1082410c31c4ea95bc03eaa2b`）。
- `make -C /data2/xlt-work/p31/xlt test`：**27/27 测试二进制全部 PASS**，含新测试 `jit_mmu_test`（**43/43 checks passed**）。

### 2.2 `mmu16k` 与 `atpar` 六路径 / 四引擎同 sha 校验

| Fixture | 字节数 | TCG Oracle | CLI 默认 (off) | CLI `XLT_P2_FORCE=1` | CLI `XLT_JIT_MMU=1` | QEMU `-M xlt` 默认 | QEMU `-M xlt` `XLT_JIT_MMU=1` |
|---|---:|---|---|---|---|---|---|
| `mmu16k.elf` | 470 | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` |
| `atpar.elf` | 832 | `5fe2f402…` | `5fe2f402…` | `5fe2f402…` | `5fe2f402…` | `5fe2f402…` | `5fe2f402…` |

完整 sha256：
- `mmu16k`: `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`
- `atpar`: `5fe2f402afad1e5e52abde0f52a7b5c45e663b24ec2b8428dfd33d4b177b3898`

确认 `XLT_JIT_MMU=1` 确实走 JIT 执行（非隐式回退 P2）：
- `mmu16k.elf --stats`: `blocks-translated=32 blocks-executed=32 insns-translated=1933 insns-executed=1797 exit=0`
- `atpar.elf --stats`: `blocks-translated=41 blocks-executed=65 insns-translated=596 insns-executed=2197 exit=0`

### 2.3 QEMU `-M xlt` 冒烟与扩展 P2 套件对照

1. **`xlt/qemu/p2/run.sh --engine xlt`（与 TCG 逐字节比对）**：
   - 默认（关闭）：**5/5 PASS**（`p2-mmu` 259 B、`p2-semihost` 19 B、`p2-exc` 419 B、`p2-irq` 316 B、`p2-exc-off` 26 B）。
   - `XLT_JIT_MMU=1`：**5/5 PASS**（字节与内容全部一致）。
2. **额外 7 个 P2/异常/对齐/PAN fixture（`XLT_P2_FORCE=1` vs `XLT_JIT_MMU=1`）**：
   - `pan` (631 B, `2d36a670…`)、`undef` (255 B, `f4cc7b68…`)、`lsealign` (56 B, `d135960e…`)、`align2` (710 B, `c297701b…`)、`mmu` (259 B, `53c45c14…`)、`exc` (419 B, `b9eef314…`)、`irq` (316 B, `f1c4aa21…`) — **7/7 字节一致**。

---

## 3. 已知局限、风险与 P3.2/P3.3 衔接点

1. **当前仍是纯慢路径（尚未内联 SoftTLB）**：P3.1 重点是建立 100% 精确的异常/单步/单页/IRQ 安全网；目前 `emitLoad`/`emitStore` 在 `mmu_on` 下每次都调 `xlt_mmu_slow_ld/st`，且默认 `XLT_OPT=2` 编译开销较高（`mmu16k` 32 块 `opt+jit` 耗时 1.28 s）。**不要在 P3.1 上直接跑 7G/12G 性能对比**——吞吐跃升要等 P3.3（3 表 `JitTlbState` 内联快路径 + `XLT_OPT=1` / 热点分层）。
2. **ORC 模块暂未回收**：`jit.cpp` 用 `g<pc>_<serial>` 避免了重名冲突，但在 `IC` 频繁递增 `code_epoch` 的长跑场景下，仍需在 P3.2/P3.4 引入 LLVM ORC `ResourceTracker` 按 epoch 回收旧模块。
3. **Exclusive monitor 仍按 VA 传参**：`mmu_slow_write` 与 `lift.cpp` 中 `LDXR`/`STXR` 目前将 VA 传给 `xlt_excl_*`（与现有 `p2.cpp` 一致）；若后续 XNU 出现高低 VA 别名竞争同一锁，需在 P3.3 将 monitor 统一 PA 化。
4. **合并注意**：当前共享 worktree 中 `lift.cpp` 与 `p2.cpp` 有 code2 的未提交改动；合并 `p31.patch` 前请先落定或基于新 HEAD `git apply --3way`。
