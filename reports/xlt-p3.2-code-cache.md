# xlt P3.2 — 单页切分、Keyed Code Cache 与 LLVM `ResourceTracker` 回收实施报告

> 状态：已在隔离 worktree `/data2/xlt-work/p31`（在 P3.1 `479ecbd2…` 之上，基线 `8236bab`）完成实施与全量验证；**未碰共享 worktree 源码、未合并、未推送**。
> 产物：
> - 累计补丁（P3.1 + P3.2）：`/data2/xlt-work/p31/p32.patch`（2,713 行，10 文件 `+2156 / -48`，sha256 `e78750e7df4254fa12255cdf12b88ae54f458a45018adb5dffe928153fb864de`）——在 `8236bab` 与最新 HEAD `571c6a2` 上均 **`git apply --check` CLEAN OK**。
> - 增量补丁（仅 P3.2，基于 P3.1）：`/data2/xlt-work/p31/p32-over-p31.patch`（1,197 行，10 文件 `+754 / -75`，sha256 `e91827316c0b15cc907814886dcd8c62e1a92689a6a4e570db3fd1af0a692c61`）——在 `p31.patch` 之上 **`CLEAN OK`**（原 `p31.patch` `479ecbd2…` 原位未动）。

---

## 1. 交付改动汇总

默认开关：**P3.2 默认 `XLT_JIT_MMU=1`**（`XLT_JIT_MMU=0` 可一键回退至旧 P2 路径；显式设置旧开关 `XLT_MMU_JIT` 时亦自动保留旧语义；`XLT_P2_FORCE=1` / `XLT_P2_AFTER_PC` 仍经 `p2_forced()` 进入持久 P2 解释器）。

| 模块 | 文件 | P3.2 增量改动 |
|---|---|---|
| **单页边界切分** | `lift.h`, `lift.cpp` | 区域编译严格约束在 4 KiB 单页 `[page_base, page_end)` 内：① 顺序取指越页（`p >= page_end`）强制 `emitExit(p)`；② 直接分支越页（`B`/`B.cond`/`CBZ`/`TBZ`/`HLT` 续行）经 `branchTarget()` 生成出口 trampoline，避免编译期越界取指未映射/XN 页；③ PC 相对 literal（标量 `LDR literal` 与 `kVecLdrLit`）始终按运行时 VA 走 `emitLoad()`，跨页/跨边界 8B literal 自动经慢路径逐字节校验并翻译；④ 每次 BB 开始重置 `r.vvalid[32]` 消除多 BB 向量 SSA 支配隐患；⑤ 细化平坦模式 vs MMU 模式分界：`emitAlignFaultCheck`/`kLse`/`kUnsupported` 仅在 `r.mmu_on` 下交接 P2，保留平坦模式（MMU off）host-trap 契约，而 `kSvc`/`kBrk`/`kEret`/`kWfi`/`kWfe`/`kAt` 走 `kStepInP2` |
| **Keyed Code Cache** | `libxlt.h`, `libxlt.cpp`, `engine.cpp` | 从单层直映升级为 **L1（16,384 槽，`((va>>2)^(va>>16)) & 0x3fff`）+ L2 哈希表（`unordered_map<BlockKey, CachedBlock>`）**，键固定为 **`(va, pa, mmu_mode, code_epoch)`**；L1 冲突不再触发重编译；新增 `CodeCacheStats`（`lookups`/`l1_hits`/`l2_hits`/`misses`/`recompiles`/`page_splits`/`epoch_flushes`/`modules_reclaimed`/`live_modules`/`p2_steps`/`sync_faults`）及可选 `XLT_CACHE_STATS=1` 打印 |
| **Epoch 与 `ResourceTracker` 回收** | `jit.h`, `jit.cpp`, `libxlt.cpp` | `Jit::get()` 将每个 JIT 模块绑定到按 `code_epoch` 创建的 LLVM ORC `ResourceTrackerSP`（`addIRModule(rt, tsm)`）；`IC` 指令在块内仅递增 `code_epoch` 并退出，**在 `fn(regs)` 返回 C++ 后**由 dispatcher 统一清除 L1/L2 陈旧表项并调 `Jit::reclaim_before(cepoch)` 执行 `rt->remove()`，杜绝自卸载执行帧 UAF 与 ORC 内存泄漏 |
| **页属性变更与 Stale Cache** | `p2.h`, `p2.cpp` | ① 修复 `AF == 0` 故障码：从 Permission Fault（`0x0c+level`）修正为架构 **Access Flag Fault（`0x08+level`，L3=`0x0b`）**；② 入口取指强制经 `mmu_translate_fetch()` 校验 `AF`/`PXN`/`UXN`/`pa`——页改 XN 或清 AF + `TLBI` 后绝不执行 L1/L2 缓存块，而是精确投递 Instruction Abort；③ RO→RW 升级（即使省去 `TLBI`）经 `tlb_lookup()` 拒写后自动重走页表刷新权限；④ 拆分 `P2Engine::p2_forced()` 与 `enabled()`，确保 `p2_irq_test` 直接调 `P2Engine::run()` 不受 `XLT_JIT_MMU=1` 影响 |
| **扩展单元测试** | `tests/jit_mmu_test.cpp` | 从 43 checks 扩充至 **85 checks**，新增：① 非连续 PA 跨页顺序执行、跨页 literal、跨页跨界 8B literal、未映射跨页 literal abort 与跨页条件分支；② 12 轮自修改代码 + `IC IALLU` + `ResourceTracker` 回收断言（`reclaimed_mods >= 12`, `live_mods <= 16`）；③ 页属性变更（无 `TLBI` RO→RW 升级、VA→PA 重映射、`PXN=1` I-Abort `0x0f`、`AF=0` I-Abort/D-Abort `0x0b`）；④ L1 冲突微基准（验证 0 重编译、≥99% 命中率）；⑤ 默认开启与 `XLT_JIT_MMU=0` 回退护栏 |

---

## 2. 构建与验证结果

### 2.1 编译与 27 项测试套件（默认开启 & 回退关闭双全绿）
- `xlt/src/` 编译 **0 warnings**。
- 产物 sha256：
  - `xlt/build/xlt`: `0c43ff4b87d7366dc5ab48bcd7dc1c9a745575129d3104621187619993a2d9eb`
  - 隔离 QEMU `-M xlt`: `110e40591f756976d8e0f483e5efeb16edfdf465b0717c6418b7d96fe50f35a1`
- `bash xlt/tests/run_tests.sh`（默认 `XLT_JIT_MMU=1`）：**27/27 PASS**（含 `jit_mmu_test` **85/85 checks passed**）。
- `XLT_JIT_MMU=0 bash xlt/tests/run_tests.sh`（回退模式）：**27/27 PASS**。

### 2.2 `mmu16k` 与 `atpar` 六路径同 sha 校验

| Fixture | 字节数 | TCG Oracle | CLI 默认 (`=1`) | CLI `XLT_JIT_MMU=0` | CLI `XLT_P2_FORCE=1` | QEMU `-M xlt` 默认 (`=1`) | QEMU `-M xlt` `XLT_JIT_MMU=0` |
|---|---:|---|---|---|---|---|---|
| `mmu16k.elf` | 470 | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` |
| `atpar.elf` | 832 | `5fe2f402…` | `5fe2f402…` | `5fe2f402…` | `5fe2f402…` | `5fe2f402…` | `5fe2f402…` |

完整 sha256：
- `mmu16k`: `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`
- `atpar`: `5fe2f402afad1e5e52abde0f52a7b5c45e663b24ec2b8428dfd33d4b177b3898`

### 2.3 QEMU `-M xlt` `p2/run.sh` 冒烟
- 默认（`XLT_JIT_MMU=1`）：**5/5 PASS**（`p2-mmu` 259 B、`p2-semihost` 19 B、`p2-exc` 419 B、`p2-irq` 316 B、`p2-exc-off` 26 B）。
- 回退（`XLT_JIT_MMU=0`）：**5/5 PASS**（字节全同）。

---

## 3. Microbench 量化（重编译次数 / 命中率 / 回收 / 编译档位，不跑 7G）

在默认 `XLT_JIT_MMU=1` 下通过 `XLT_CACHE_STATS=1` 与 `jit_mmu_test` 采集实测数据：

| 负载 | Lookups | L1 Hits | L2 Hits | Misses | Recompiles | Hit Rate | Page Splits | Epoch Flushes / Reclaimed | Live Mods | 说明 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `bench.a64.elf` (354M insns) | 16,079,255 | 16,079,230 | 0 | 25 | **0** | **100.00%** | 0 | 0 / 0 | 25 | 稳态执行 2.80 s（~126 MIPS），含 4096 回边 IRQ 预算 |
| `jit_mmu_test` L1 冲突微基准 (MMU on, 2000 轮) | 8,008 | 3,998 | **3,998** | 12 | **0** | **99.85%** | 0 | 0 / 0 | 12 | 刻意构造 L1 槽 `0x0008` 冲突；P3.1 单层直映会触发 3,998 次重编译，P3.2 L2 彻底清零 |
| `jit_mmu_test` SMC 12 轮微基准 (MMU on, `IC IALLU`) | ≥24 | — | — | ≥12 | ≥11 | — | 0 | **≥12 / ≥12** | **≤16** | `ResourceTracker::remove()` 及时释放旧 epoch，活跃模块有界 |
| `mmu16k.elf` (TTBR1 4K 高 VA + 故障) | 32 | 0 | 0 | 32 | 0 | 0.00% | **2** | 0 / 0 | 32 | 单次冷启动；32 块 `opt+jit`：`O2` 1.36 s / `O1` 1.27 s / `O0` **0.67 s**（2× 编译提速） |
| `atpar.elf` (MMU + `AT S1E1R/W`) | 65 | 24 | 0 | 41 | 0 | 36.92% | 0 | 0 / 0 | 41 | `p2_steps=13`（AT/ERET 无缝单步） |
| `exc.elf` (EL0↔EL1 + 异常) | 79 | 39 | 0 | 40 | 0 | 49.37% | **5** | 0 / 0 | 40 | `p2_steps=9`, `sync_faults=1` |
| `irq.elf` (GICv3 + 定时器) | 39 | 15 | 0 | 24 | 0 | 38.46% | 0 | 0 / 0 | 24 | `p2_steps=5` |
| `pan.elf` (PAN 0↔1 切换) | 116 | 28 | 0 | 88 | **5** | 24.14% | 1 | 0 / 0 | 88 | 5 次重编译精确对应 `mmu_mode` 在 `PAN=0`/`PAN=1` 间切换 |

---

## 4. 关键风险与 P3.3（Inline SoftTLB）衔接

结合 t218 归因（7G 1762.8 s 中发生 **48.3M 次 MMU walk**，每 5.6 条指令一次 walk，91.3% 集中在 `jumping→Darwin`）：
1. **P3.2 已将 Code Cache Key 一次定型为 `(va, pa, mmu_mode, code_epoch)`**：P3.3 只需在 `emitLoad`/`emitStore` 的 `xlt_mmu_slow_ld/st` 之前插入 3 表 `JitTlbState`（`El1Pan0`/`El1Pan1`/`El0`）内联快路径，直接吃掉 48.3M 次数据 walk，同时复用同一套 `pa_page` 供 I-TLB 入口校验，无需再改 Code Cache 或 `ResourceTracker` 框架。
2. **默认 `XLT_OPT=2` 冷块编译偏重**：`mmu16k` 32 块在 `O2` 下编译 1.36 s（`O0` 0.67 s），实跑 7G/12G（数万冷块）前须在 P3.3/P3.4 结合实测决定默认 `XLT_OPT=0/1` 或加冷块热点阈值。
3. **跨页 `STP`/`ST1..4` 半写与 Exclusive Monitor PA 化**：P3.2 单次 `<=8B` 跨页写已先验全部字节再写；但 `STP`/16B `STR Q` 的两次 8B `emitStore` 仍独立校验，且 `xlt_excl_*` 仍按 VA 传参——两者排在 P3.3 Inline SoftTLB 时统一收口。
4. **合并就绪度**：`p32.patch` 已在当前 HEAD `571c6a2` 上实测 `git apply --check` 零冲突通过，可直接合入或交 exp 复验。
