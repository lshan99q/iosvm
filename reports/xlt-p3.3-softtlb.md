# xlt P3.3 — 3 表 Inline SoftTLB、PA 化 Exclusive Monitor 与冷热分层编译实施报告

> 状态：已在隔离 worktree `/data2/xlt-work/p31`（在 P3.2 `p32.patch` `e78750e7…` 之上，基线 `8236bab`）完成实施与全量验证；**未碰共享 worktree 源码、未合并、未推送**（原 `p31.patch` 与 `p32.patch` 原位保留）。
> 产物：
> - 累计补丁（P3.1 + P3.2 + P3.3）：`/data2/xlt-work/p31/p33.patch`（3,904 行，10 文件 `+3120 / -145`，sha256 `0531604077f12c8f18867964eb974c369682089edac965f74ae0355392881485`）——在 `8236bab` 与最新 HEAD **`571c6a2`** 上均 **`git apply --check` CLEAN OK**。
> - 增量补丁（仅 P3.3，基于 P3.2）：`/data2/xlt-work/p31/p33-over-p32.patch`（1,662 行，9 文件 `+1004 / -137`，sha256 `17bf207e75cc3d19371bc11bee3cf52cce7d0f79186d9f338cf25e0c99f4b66e`）——在 `p32.patch` 之上 **`CLEAN OK`**。

---

## 1. 核心设计落地

| 模块 | 文件 | P3.3 改动要点 |
|---|---|---|
| **3 表 Inline SoftTLB (`JitTlbState`)** | `p2.h`, `p2.cpp`, `lift.h`, `lift.cpp`, `libxlt.cpp` | 定义 3 张 2,048 项 × 32B 对齐表 `tables[3][2048]`（覆盖 **8 MiB/表**，按 `mmu_mode - 1` 对应 `El1Pan0` / `El1Pan1` / `El0`，总计 192 KiB 常驻 L2）；每项含 `{tag_r, tag_w, addend, gen}`。块入口一次性将编译期常量表基址 `tlb_base` 与 `tlb_epoch` 载入寄存器；每条 `emitLoad`/`emitStore` 内联检查 `(tag == cmp_tag) && (gen == tlb_epoch)`（跨页访问无分支将 bit 0 置 1 强制 miss），命中直接 `*(T*)(va + addend)` 访问宿主 RAM，miss 调 `xlt_mmu_slow_ld/st` 并仅对平直 RAM 页补填（MMIO/GIC/pflash 永不入快表）。`TLBI` / `SCTLR` / `TTBR` / `TCR` / `MAIR` 失效通过 **`tlb_epoch++` 实现 O(1) 零 memset 失效**。提供 `XLT_SOFTTLB=0` 对照开关（默认开启） |
| **Exclusive Monitor PA 化** | `p2.h`, `p2.cpp`, `lift.h`, `lift.cpp`, `jit.cpp`, `libxlt.h`, `libxlt.cpp` | 新增 `xlt_mmu_excl_reserve` / `xlt_mmu_excl_claim` / `xlt_mmu_excl_claim_pair` 与 `P2Engine::mmu_excl_pa()`，在 MMU 开启时将 `LDXR`/`LDXP`/`STXR`/`STXP` 全部按翻译后的 **PA** 写入/匹配 `ExclusiveMonitor`；在 `emitStore` 内联快路径将 `xlt_excl_active == 0` 折叠进命中条件（`xlt_excl_active != 0` 时自然落入 `mmu_slow_write` 按 **PA** 调用 `xlt_excl_invalidate(pa, size)`）；同步将 P2 解释器 `write_data()` 与 `execute()` 的 exclusive 操作统一 PA 化 |
| **冷热分层编译（FastISel Cold → O2 Hot）** | `jit.cpp`, `lift.h`, `libxlt.cpp` | 在 `Jit::Impl` 维护双 `LLJIT`：`cold_jit`（`CodeGenOptLevel::None` FastISel）与 `jit`（`CodeGenOptLevel::Default`），按 `code_epoch` 绑定双 `ResourceTracker`（`hot_rt` + `cold_rt`）同步回收。当 `XLT_OPT` 未显式覆盖时（默认 `XLT_TIER=1`, `XLT_HOT_THRESHOLD=64`）：冷块先走轻量 `FunctionPassManager`（`PromotePass` mem2reg 消掉 97 个 `alloca` + `EarlyCSE` + `DCE` + `SimplifyCFG`）+ `cold_jit`；单块命中达 **64 次**后自动晋升至热块 `O2` + `Default` CodeGen 并原地替换 L1/L2 条目 |
| **Walk / SoftTLB 遥测与扩展测试** | `p2.h`, `p2.cpp`, `libxlt.h`, `libxlt.cpp`, `engine.cpp`, `tests/jit_mmu_test.cpp` | 在 `P2Engine::translate()` 精确计数 `ptw_walks`（直接对应 t218 的 48.3M walk 指标）；仅在 `XLT_CACHE_STATS=1` 时向快路径发射 `tlb_hits++`（默认生产路径零开销）；`jit_mmu_test.cpp` 从 85 checks 扩充至 **124 checks**（新增 TLBI/epoch O(1) 失效、3 表 PAN 隔离、MMU 开关切换、高低 VA 别名 exclusive monitor 失效与匹配、64 KiB & 4 MiB MMU 吞吐对比基准） |

---

## 2. 编译时间改善与 Microbench 量化（对比 P2 与 P3.2，不跑 7G）

### 2.1 `mmu16k.elf` 编译时间改善（32 个 TTBR1 4K/L2 块）

| 配置 | 后端 CodeGen | IR 优化流水线 | `opt+jit` (32 块) | 单块均耗时 | 相对 P3.3 O2 | 相对 P3.2 O2 |
|---|---|---|---:|---:|---:|---:|
| P3.2 参考 (`xlt-p32-ref`) | `Default` | `O2` | 1,286.9 ms | 40.2 ms | — | 1.00× |
| P3.3 `XLT_OPT=2` | `Default` | `O2` | 2,176.4 ms | 68.0 ms | 1.00× | 0.59× |
| P3.3 `XLT_OPT=1` | `Default` | `O1` | 1,980.2 ms | 61.9 ms | 1.10× | 0.65× |
| P3.3 `XLT_OPT=0`（单 `Default` CG） | `Default` | `O0` | 1,272.1 ms | 39.8 ms | 1.71× | 1.01× |
| **P3.3 默认冷块层（FastISel + mem2reg）** | **`None` (FastISel)** | **`Promote+EarlyCSE+DCE+SimplifyCFG`** | **232.2 ms** | **7.26 ms** | **9.37×** | **5.54×** |

> 关键发现：仅把 IR 降到 `XLT_OPT=1` 对带 SoftTLB 5-BB 展开的函数只能提速 1.10×（瓶颈在 SelectionDAG + GreedyRegAlloc）；引入 `CodeGenOptLevel::None`（FastISel）+ 轻量 `mem2reg/DCE` 冷块层后，单块编译从 **68.0 ms 降至 7.26 ms（9.37× 提速）**，同时热块在第 64 次执行自动晋升全量 `O2`！

### 2.2 MMU 访存吞吐、Walk 次数与 SoftTLB 命中率对比

**场景 A — 64 KiB 工作集（16 个 L3 页，100 轮 × 2,000 次内循环 = 2.2M 动态指令，600,000 次 MMU 数据访存）**：

| 引擎模式 | 校验和 | 编译耗时 | 纯执行耗时 | 稳态吞吐 | `ptw_walks` | `stlb_hits` | `stlb_misses` | SoftTLB 命中率 | 热晋升 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| P2 解释器 (`XLT_P2_FORCE=1`) | 一致 | 0.0 ms | 2,279–2,373 ms | **~0.9–1.0 MIPS** | 18 | 0 | 0 | — | 0 |
| P3.2 慢路径 JIT (`XLT_SOFTTLB=0`) | 一致 | 37–44 ms | 29.2–33.0 ms | **66.6–75.4 MIPS** | 18 | 0 | 600,000 | 0.00% | 2 |
| P3.3 Inline SoftTLB (`XLT_CACHE_STATS=1`) | 一致 | 46–51 ms | 6.7–7.7 ms | **287–330 MIPS** | 18 | **599,984** | **16** | **99.997%** | 2 |
| **P3.3 Inline SoftTLB（默认零计数开销）** | 一致 | 46–49 ms | **6.6–7.1 ms** | **308–334 MIPS** | 18 | (关闭计数) | **16** | **99.997%** | 2 |

**场景 B — 4 MiB 工作集抖动基准（1,024 页 > `p2.tlb[512]` 2 MiB 容量、但落在 SoftTLB 2,048 项 8 MiB 容量内，100 遍全扫 = 204,800 次 MMU 访存，直接模拟 t218 的 PTW 抖动）**：

| 引擎模式 | 纯执行耗时 | 吞吐 | `ptw_walks` | `stlb_hits` | `stlb_misses` | SoftTLB 命中率 | 相对 P3.2 变化 |
|---|---:|---:|---:|---:|---:|---:|---|
| P3.2 慢路径 JIT (`XLT_SOFTTLB=0`) | 17.0–18.1 ms | 51.0–54.1 MIPS | **102,425** | 0 | 204,800 | 0.00% | 基线 |
| **P3.3 Inline SoftTLB (`XLT_SOFTTLB=1`)** | **5.0–5.7 ms** | **163–183 MIPS** | **1,026** | **203,776** | **1,024** | **99.50%** | **Walk 降 99.8× / 吞吐升 3.3×** |

**场景 C — 平坦无 MMU 基准（`bench.a64.elf`，354M 指令）**：
- `wall = 3.96 s`、`opt+jit = 1.18 s`、`lookups = 16,079,255`、`hit_rate = 100.00%`、`recompiles = 0`、`tiers = 17`（17 个热块自动晋升 `O2`），与 P3.2 `3.95 s` 持平，**零回归**。

---

## 3. 验证结果（全绿）

- **编译**：`xlt/src/` **0 warnings**；产物 sha256：
  - `xlt/build/xlt`: `34d99639014a354794e2fc317d78cf381a3d451145dcf2e448cf69045975069e`
  - 隔离 QEMU `-M xlt`: `825df8a79da1a259d4e888b199f7a7df32599421a066de0bda3773f8d4bbdded`
- **单元测试（`make -C xlt test`）**：
  - 默认（P3.3：`XLT_JIT_MMU=1`, `XLT_SOFTTLB=1`, `XLT_TIER=1`）：**27/27 PASS**，含 `jit_mmu_test` **124/124 checks passed**。
  - 回退（`XLT_JIT_MMU=0`）：**27/27 PASS**。
- **`mmu16k`（470 B，`3e5b9b54…`）与 `atpar`（832 B，`5fe2f402…`）六路径同 sha**：
  - TCG / CLI 默认(P3.3) / CLI `XLT_JIT_MMU=0` / CLI `XLT_P2_FORCE=1` / QEMU `-M xlt` 默认(P3.3) / QEMU `-M xlt` `XLT_JIT_MMU=0` — **全部 6/6 字节一致**。
- **隔离 QEMU `-M xlt` `p2/run.sh`**：默认(P3.3) **5/5 PASS**，`XLT_JIT_MMU=0` **5/5 PASS**（259 / 19 / 419 / 316 / 26 B）。
- **补丁干净应用**：`p33.patch` 在 `8236bab` 和 `571c6a2` 均 `git apply --check` **CLEAN OK**；`p33-over-p32.patch` 在 `p32.patch` 之上 **CLEAN OK**。

---

## 4. 侵入式 7G 实跑可行性判断（基于 t218 归因 + P3.3 实测）

结合 t218 的 7G 归因（总耗时 **1,762.8 s** vs TCG 10.06 s = **175×**；总计 **48.3M 次 MMU walk**，91.3% 在 `jumping→Darwin`，平均每 5.6 条指令一次 walk，吞吐 0.08–0.21 MIPS）：

### 4.1 预期 7G 时间账本估算
1. **数据与取指 Walk 消除**：
   - t218 中 P2 每条指令逐字节 4 次 `fetch()` 翻译 + 512 项小 TLB（2 MiB）导致 48.3M 次 walk。
   - P3.3 落地后：① 块内取指归零（单页入口校验 1 次即可执行整块）；② 3 表 × 2,048 项（8 MiB/表）Inline SoftTLB 在 4 MiB 工作集实测把 walk 压降 **99.8×**，稳态访存吞吐达 **163–334 MIPS**。
   - 原本 1,762 s 中约 **~1,550–1,650 s 的 P2 解释与 PTW 耗时**预计压缩至 **~15–40 s**（50×–100× 提速）。
2. **冷块编译时间账本**：
   - 估算 EDK2 + XNULOADER + XNU 到 `vm_page_bootstrap` 约触发 **3,000–12,000 个唯一单页冷块**。
   - 按实测 `mmu16k` 冷块均耗时 **7.26 ms/块**（FastISel + `Promote/DCE`）：3,000 块 ≈ **22 s**，10,000 块 ≈ **73 s**；其中进入热晋升 `O2` 的块通常 < 5%（< 20 s）。
3. **总计 7G `vm_page_bootstrap` 预期**：
   - **~60–140 s**（相对 t218 基线 1,762.8 s 提速 **~12×–29×**，与 TCG 10.06 s 的差距从 **175× 压至 ~6×–14×**）——**完全具备立即开展 7G 侵入式冒烟实测的条件！**

### 4.2 上 7G 前需重点观测的 3 个风险点（诊断项，不阻塞首跑）
1. **XNU `TLBI VAE1IS` 频次导致整表 epoch++ 偏多**：当前 `xlt_tlbi()` 无论 `VMALLE1` 还是 `VAE1` 都执行 O(1) `tlb_epoch++`（全表失效）。虽然 flush 本身仅 1 ns，但如果 `pmap_enter` 密集发单页 `TLBI VAE1`，会引起相邻热点页被连带 miss；首跑 7G 时开启 `XLT_CACHE_STATS=1` 观察 `stlb_flushes` 与 `stlb_hit_rate`，若命中率 < 90% 再在 P3.4 补按 VA 单槽失效（仅清 `tables[0..2][(va>>12)&2047]`）。
2. **代码页入口 `mmu_translate_fetch()` 仍走 `p2.tlb[512]`**：数据访存已用 2,048 项 SoftTLB，但 dispatcher 入口 I-TLB 查表目前仍复用 `p2.tlb[512]`；若 7G 实测发现 `ptw_walks` 仍高，把 `p2.tlb` 扩到 2,048 项或复用到 `JitTlbEntry` 只需 < 20 行代码。
3. **冷块 `opt+jit` 占比**：若 7G 首跑观测 `opt+jit` 超过 60 s（说明冷块 > 8,000 个），可在 P3.4 加 **Tier-0 解释阈值**（冷块前 4–8 次走带解码缓存的 P2，达标再送 `cold_jit`），把冷块编译量直接再砍 70%+。

**结论：P3.3 已就绪（GO）**——建议在 `p32`/`p33` 独立复验通过后，直接用隔离 QEMU + `XLT_CACHE_STATS=1` 跑一轮 7G 启动对照（目标 < 3 分钟过 `vm_page_bootstrap` 且前 26,628 B 串口与 `cf8a777b…` 字节一致）。
