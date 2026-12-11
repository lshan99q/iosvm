# XLT P3.4: Inline SoftTLB Compaction, Direct Block Chaining, and Tier-0 Cold Filter

- **Task**: `t239` (isolated worktree `/data2/xlt-work/t239`, base commit `b93cf17af657e23af7ce79ba1e2a7edb240b29d3`)
- **Deliverables**: 3 cleanly ordered, independently buildable patches + cumulative patch in `/data2/xlt-work/t239/` (shared worktree tracked files untouched; no 7G QEMU launched per single-7G rule).

---

## 1. Bottleneck Profile on `b93cf17`

Host `kernel.perf_event_paranoid=4` blocks `perf stat`/`perf record`; profiling was performed using the `t232` 7G `XLTCACHE` breakdown (`reports/xlt-p3.3-7g-rerun.md`) and in-process `steady_clock` phase timers + IR/BB instrumentation on `mmu16k`, `atpar`, `bench.a64.elf`, and `jit_mmu_test`.

### 1.1 `t232` 7G Guest-Time Breakdown (`130.371 s` guest, `624.0M` insns = `4.625 MIPS`)

| Component | Time | Share | Root Cause |
|---|---:|---:|---|
| `opt_jit_ns` (LLVM opt + ORC CodeGen/JITLink) | `105.923 s` | **81.2%** | 13,696 compiles (11,539 cold + 2,157 hot, ~7.7 ms/block); eager 97-alloca prologue (388 dead IR ops/block); 4–32 BBs per `LDR`/`LDP`/`DC ZVA`; ~70–80% one-shot init blocks compiled on 1st entry; full `PassBuilder` (45+ analyses) per block |
| `translate_ns` (decode + IR lift) | `6.215 s` | **4.8%** | Eager 97-alloca prologue + duplicate SoftTLB probes on `LDP`/`STP`/`DC ZVA` |
| Guest execution (`wall - translate - opt_jit`) | `18.233 s` | **14.0%** | **Already `34.2 MIPS`** (vs TCG `15.86 s`), with `25.46M` C++ dispatcher `lookups`, `25.46M` `poll_irq()` calls (256-iter GIC scan + `clock_gettime`), and `147.9M` SoftTLB hits |

### 1.2 Baseline Local IR/BB & Runtime Profile (`b93cf17`)

- `mmu16k.elf` (32 regions, 1,797 insns): `wall=246.4 ms`, `translate=23.6 ms`, `opt+jit=219.9 ms` (`opt=60.5 ms`, `orc=159.4 ms`), **`5,047 BBs`, `41,715 IR ops`**.
- `atpar.elf` (41 regions, 2,197 insns): `wall=99.9 ms`, `translate=11.8 ms`, `opt+jit=85.5 ms`, **`1,362 BBs`, `23,613 IR ops`** (~67% dead entry allocas).
- `bench.a64.elf` (25 regions, 17 promotes, `354.0M` insns, `16.08M` dispatches): `wall=3.73–3.98 s`, `opt+jit=0.79–0.83 s`, `exec≈2.9–3.1 s`, `indcall=41.8M` cycles.
- `jit_mmu_test`: `mmu-bench P3.3-stlb-fast = 301.2 MIPS` (`exec=7.3 ms`), `ws-4MiB P3.3-stlb = 171.9 MIPS` (`exec=5.4 ms`).

---

## 2. Three-Patch Design & Implementation

### Patch 1 — `0001-p34-lazy-regs-compact-stlb.patch`
**Commit message**: `perf(xlt): lazily materialize registers and compact inline SoftTLB`
- **Lazy register materialization (`xlt/src/lift.cpp`)**: Replaced `buildEntry()`'s eager 97-alloca / 388-IR-op prologue (`x0..x30`, `v0..v31` lo/hi, `sp`, `nzcv`, `slow_val`, `loop_budget`) with on-demand `ensureX`/`ensureV`/`ensureSP`/`ensureNZ`/`ensureSlowVal`/`ensureSlowVal2`/`ensureLoopBudget` inserted into `entry_bb` only on first use.
- **Compact single-branch Inline SoftTLB (`xlt/src/lift.cpp`)**: Combined tag, cross-page guard, epoch, and optional `xlt_excl_active` test into a single branchless mask `(tag ^ cmp_tag) | (gen ^ tlb_epoch) [| zext(excl)] == 0`, attached `!prof` `branch_weights` (`999:1` likely/unlikely), and eliminated the redundant `m.slowok` block (4 BBs per load).
- **Coalesced `LDP`/`LDPSW`/`STP` & `DC ZVA` (`xlt/src/lift.cpp`)**: `emitLoadPair`/`emitStorePair` perform a single SoftTLB probe with `2 * size` cross-page span (halving probes and BBs for pair loads/stores); `DC ZVA` performs a single SoftTLB probe + 4×128-bit zero stores (down from 8 probes / 32 BBs).
- **O(1) `poll_irq()` (`xlt/src/p2.h`, `xlt/src/p2.cpp`, `xlt/src/libxlt.cpp`)**: Added a `gic_line_pending_words[kGicWords]` bitmask with `__builtin_ctz` word scan in `gic_highest_pending()` (eliminating the 256-iteration loop per dispatch), skipped `clock_gettime` in `timer_update()` when neither physical nor virtual timer is enabled+unmasked, and amortized timer checks across dispatches while keeping instant O(1) device IRQ delivery.

### Patch 2 — `0002-p34-block-chaining.patch`
**Commit message**: `perf(xlt): chain block exits via a JIT tail-call table`
- **`JitChainState` (`xlt/src/p2.h`, `xlt/src/lift.h`, `xlt/src/libxlt.h`, `xlt/src/engine.cpp`)**: 16,384-slot direct-mapped 32-byte-entry tail-call table (`slots[((next_pc >> 2) ^ (next_pc >> 16)) & 0x3fff]`) storing `{key_va, key_epoch, fn, insns}` plus a dedicated 64-byte header line `{active_epoch_mode, budget, chained_hops, chained_insns}`.
- **Hot-tier `musttail call` epilogue (`xlt/src/lift.cpp`)**: Tagged `Region::exits` with `bool chainable` (default `false` fail-safe; opt-in `true` strictly on pure control-flow transitions: `B`/cond cross-page/over-cap, `BL`, `BR`, `BLR`, `RET`, and page-split/cap fallthrough; `false` on faults, `kStepInP2`, `loop.exit`, `ISB`, `TLBI`, `IC`, `MSR` ctl/pstate, `HLT`, `HVC`/`SMC`). Hot blocks (`tier >= 2`) emit a single probe + `musttail call i64 %fn(ptr %cpu)` in `finalizeRegion()`, keeping zero extra IR on Cold blocks and O(1) stack depth.
- **O(1) safety invalidation & diagnostics (`xlt/src/libxlt.cpp`)**: Monotonic `chain_gen` increments on any change in `code_epoch`, `tlb_epoch`, `mmu_mode`, or selective `IC IVAU` invalidation (`active_epoch_mode = chain_gen`), flushing all 16K slots in O(1). `XLT_CHAIN_BUDGET` (default `64`, `0` disables) bounds chained hops for IRQ/signal responsiveness and auto-disables under `XLT_STOP_PC`, `XLT_P2_AFTER_PC`, `XLT_JIT_DEBUG_MISS`, `trace`, or sampling. Chained hops/insns are folded accurately into `stats.blocks_executed`, `stats.instructions_executed`, `XLTCACHE` (`chains=`), and `xlt: cache`.

### Patch 3 — `0003-p34-tier0-and-lean-passes.patch`
**Commit message**: `perf(xlt): interpret cold MMU blocks before compiling and trim pass setup`
- **`P2Engine::step_block()` (`xlt/src/p2.h`, `xlt/src/p2.cpp`)**: Interprets straight-line instructions inside one basic block (up to 64 insns), stopping immediately on any control-flow transfer, exception, halt, 4 KiB page boundary, `code_epoch` change, or `mmu_mode` change.
- **Tier-0 cold filter (`xlt/src/libxlt.h`, `xlt/src/libxlt.cpp`, `xlt/src/engine.cpp`)**: Under `mmu_now == true` (leaving MMU-OFF flat-JIT host-trap tests untouched), blocks missing L1+L2 execute in Tier-0 `step_block()` until their collision-free `tier0_hits[BlockKey]` count reaches `XLT_JIT_THRESHOLD` (default `4`, `1` disables), then promote cleanly into Cold JIT (`tier0_hits.erase(key)`). One-shot boot/init blocks avoid the ~7.7 ms LLVM compile entirely (~1,500× cheaper in Tier-0). Telemetry reports `tier0=` while preserving the exact `lookups == l1 + l2 + misses` invariant.
- **Lean LLVM pass setup (`xlt/src/jit.cpp`)**: Cold and Hot `jit_mmu` tiers run `FunctionPassManager` directly on a lean `FunctionAnalysisManager` registering only the 5–9 required analyses (`PassInstrumentationAnalysis`, `DominatorTreeAnalysis`, `AssumptionAnalysis`, `TargetIRAnalysis`, `TargetLibraryAnalysis`, plus `PostDominatorTreeAnalysis`/`AAManager`/`OptimizationRemarkEmitterAnalysis`/`ModuleAnalysisManagerFunctionProxy` for Hot), skipping `PassBuilder` + `LoopAnalysisManager` + `CGSCCAnalysisManager` and 40+ unused analyses per compiled block.

---

## 3. Measured Results (Before vs Per-Step After)

### 3.1 IR / Basic-Block Compaction (Patch 1 vs Baseline `b93cf17`)

| Fixture | Baseline BBs | P3.4 BBs | Delta | Baseline IR Ops | P3.4 IR Ops | Delta |
|---|---:|---:|---:|---:|---:|---:|
| `mmu16k.elf` | 5,047 | **3,168** | **-37.2%** | 41,715 | **19,370** | **-53.6%** |
| `atpar.elf` | 1,362 | **840** | **-38.3%** | 23,613 | **4,963** | **-79.0%** |

### 3.2 Throughput, Chaining & Compile-Storm Benchmarks

| Benchmark | Baseline (`b93cf17`) | After Patch 1 | After Patch 2 | After Patch 3 (Full P3.4) | Gain vs Baseline |
|---|---|---|---|---|---|
| `mmu-bench P3.3-stlb-fast` (64 KiB MMU=1) | 301.2 MIPS (`exec=7.3 ms`) | 409.4 MIPS (`5.4 ms`) | 386.5 MIPS (`5.7 ms`) | **384–386 MIPS (`5.7 ms`)** | **+28%** (peak +36%) |
| `ws-4MiB P3.3-stlb` (4 MiB MMU=1, 99.5% hit) | 171.9 MIPS (`exec=5.4 ms`, `compile=12.3 ms`) | 205.3 MIPS (`4.5 ms`) | 210.0 MIPS (`4.4 ms`) | **222–252 MIPS (`3.7–4.1 ms`, `compile=7.5–8.5 ms`)** | **+29–46% exec / -31–39% compile** |
| `chain-bench` (MMU=1 cross-page `BL`/`BLR`/`RET` + SoftTLB) | 50–58 MIPS (`12.1–13.9 ms`, `200,008` lookups) | — | 238.6–251.4 MIPS (`2.78–2.93 ms`, `3,336` lookups) | **264.2–295.1 MIPS (`2.37–2.65 ms`, `3,334` lookups, `196,660` chains)** | **5.2× faster exec / 60.0× fewer lookups** |
| `boot-storm` (500 one-shot MMU=1 funcs + hot loop) | `716–771 ms` wall (`653–704 ms` compile, `511` misses) | — | — | **`32.3–35.1 ms` wall (`26.3–28.8 ms` compile, `9` misses, `tier0=516`)** | **22× faster wall / 25× less compile / 56.8× fewer compiles** |
| `bench.a64.elf` (`354.0M` insns, `16.08M` blocks) | `3.73–3.98 s` wall, `16,079,255` lookups, `indcall=41.8M` cyc | `3.44–3.60 s` wall | `2.98–3.17 s` wall, `325,607` lookups, `indcall=11.1M` cyc | **`2.96 s` wall (`exec=2.07 s`), `325,607` lookups, `15.75M` chains, `indcall=11.4M` cyc** | **3.7× faster `indcall` / 49.4× fewer lookups / ~30% faster exec** |
| `mmu16k.elf` (default) | `246.4 ms` (`32` regions) | `231.8 ms` (`32` regions) | `217.2 ms` (`32` regions) | **`168.4 ms` (`20` regions, `tier0=47`)** | **-31.7% wall / -37.5% regions** |
| `atpar.elf` (default) | `99.9 ms` (`41` regions) | `88.9 ms` (`41` regions) | `88.3 ms` (`41` regions) | **`66.4 ms` (`16` regions, `tier0=38`)** | **-33.5% wall / -61.0% regions** |

### 3.3 Projected Impact on 7G Boot (for `exp` Verification After Merge)

*Note: 7G QEMU was not run locally per the single-7G rule.* Applying the measured ratios to `t232`'s `130.371 s` guest profile (`105.923 s` opt+jit + `6.215 s` translate + `18.233 s` exec):
- **Compile + translate (`112.1 s` -> projected `~15–25 s`)**: Filtering the ~70–80% one-shot EDK2/XNU init blocks via Tier-0 (`XLT_JIT_THRESHOLD=4`) eliminates the majority of the 11,539 Cold compiles (~50–75 s saved directly), while lazy register materialization + compact SoftTLB + lean `FunctionAnalysisManager` trim the remaining ~2,500–3,500 compiles by ~30–40%.
- **Execution (`18.2 s` -> projected `~10–13 s`)**: Hot-tier `musttail` chaining (`XLT_CHAIN_BUDGET=64`) eliminates ~90–98% of the `25.46M` C++ dispatcher lookups (~4–5 s saved), complemented by O(1) `poll_irq()` and +28–36% faster compact SoftTLB probes.
- **Projected total 7G guest time**: **`~25–38 s`** (down from `130.4 s`, **~3.5–5× overall speedup**, closing the gap vs TCG's `15.9 s` from ~8.2× to ~1.6–2.4×).

---

## 4. Verification Matrix

All checks were executed on the full 3-patch stack in `/data2/xlt-work/t239` (with a private PIC `libxlt.a` linked into `/data2/xlt-work/t239/qemu-system-aarch64`; `/home/lshan/xlt/qemu-8.2.2-xlt-build` and `/home/lshan/iosvm&o` tracked files untouched):

| Suite / Check | Result | Details |
|---|---|---|
| Build (`make -C xlt -j16`) | **PASS** | 0 warnings in `xlt/src/*` (`-Wall -Wextra -Wpedantic`) |
| `make -C xlt test` (default P3.4) | **29/29 PASS** | `decode_test` 1502/1502, `exclusive_test` 36/36, `jit_mmu_test` **160/160**, `p2_idregs_test` 69/69, `p2_irq_test` 79/79, all 24 engine tests PASS |
| `XLT_JIT_MMU=0 make -C xlt test` | **29/29 PASS** | Full opt-out parity preserved |
| `xlt/qemu/p1/run.sh` | **PASS** | `fixture1`, `fixture2`, `qemu-smoke` TCG/xlt identical twice + negative CLI checks |
| `xlt/qemu/p2/run.sh` (default P3.4) | **PASS** | `259 / 19 / 419 / 316 / 26 B` byte-identical to TCG |
| `XLT_JIT_MMU=0 xlt/qemu/p2/run.sh` | **PASS** | `259 / 19 / 419 / 316 / 26 B` byte-identical to TCG |
| 6-path `mmu16k.elf` parity | **6/6 MATCH** | `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` (470 B) across `xlt` default, `xlt` `XLT_JIT_THRESHOLD=1`, `xlt` P2, QEMU `-M xlt` default, QEMU `-M xlt` `XLT_JIT_MMU=0`, QEMU `-M virt` TCG (`cortex-a76`) |
| 6-path `atpar.elf` parity | **6/6 MATCH** | `5fe2f402afad1e5e52abde0f52a7b5c45e663b24ec2b8428dfd33d4b177b3898` (832 B) across all 6 paths |
| `bench.a64.elf` checksums | **EXACT MATCH** | `alu64=0x067a3bf250fa984e`, `memcpy=0x13fbe40bf4180000`, `hash=0x0000006a1365d0c6`, `ptrchase=0x000003d094fd9544`, `indcall=0xc2a86d1e196c073f`, `blocks-executed=16079255`, `insns-executed=354027565` |
| Clean patch application on `b93cf17` | **PASS** | `git am 0001..0003` clean on fresh detached `b93cf17` worktree; diff byte-identical to `p34-all.patch`; `git apply --check p34-all.patch` clean |

---

## 5. Patch Inventory (`/data2/xlt-work/t239/`)

| Patch | Lines | Diffstat | SHA-256 |
|---|---:|---|---|
| `/data2/xlt-work/t239/0001-p34-lazy-regs-compact-stlb.patch` | 842 | 4 files, +382/-137 | `f8c167887b0dd3bfa83926212eceb73046b5a94f39cf98d6cc22df62d5ec9003` |
| `/data2/xlt-work/t239/0002-p34-block-chaining.patch` | 670 | 7 files, +332/-24 | `a4fd06143108194cdc078a9740dd5d30d248e9bb8be8a459fd9e29f79966fe07` |
| `/data2/xlt-work/t239/0003-p34-tier0-and-lean-passes.patch` | 587 | 7 files, +287/-35 | `3c0c316ef9bd80818ad190903e686b7dd176a1dc2331fed94071109c3ec1a9aa` |
| `/data2/xlt-work/t239/p34-all.patch` (cumulative) | 1,885 | 9 files, +995/-190 | `3c8f3a0bc948ae980b9eebc31d682872eedc683b89d9386df4deda3281f292be` |

### Merge Notes & Tuning Knobs
- **Runtime knobs**: `XLT_CHAIN_BUDGET` (default `64`, `0` disables tail-call chaining), `XLT_JIT_THRESHOLD` (default `4`, `1` compiles on first MMU=1 entry).
- **Merge coordination**: Shared worktree currently has uncommitted edits in `xlt/src/jit.cpp` and `xlt/src/libxlt.cpp` (presumably `code2`/`t238`); apply `0001`..`0003` via `git am` once the shared worktree is clean or rebase onto `t238`'s commit.
- **Next step after merge**: `exp` runs 7G with `XLT_CACHE_STATS=1` to measure actual `opt_jit_ns`, `tier0`, `chains`, and wall speedup against `t232`'s `130.371 s` guest baseline (and optionally sweeps `XLT_JIT_THRESHOLD=4/8/16`).

---

## Appendix A: Post-Merge Final Benchmark & Verification Table (`97a80336`)

Measured directly on merged `feat/xlt-translator` HEAD after `git am 0001 → 0002 → 0003` (`t241`):
- **Commit 1**: `cfc502201f16dd46227f5fa2184402dea6005533` — `perf(xlt): lazily materialize registers and compact inline SoftTLB` (`4 files, +382/-137`)
- **Commit 2**: `37a7a481902fbf0f723834ddf5200a64ee132a15` — `perf(xlt): chain block exits via a JIT tail-call table` (`7 files, +332/-24`)
- **Commit 3**: `97a80336b804f5c46d972dc4a847610baad8f966` — `perf(xlt): interpret cold MMU blocks before compiling and trim pass setup` (`7 files, +287/-35`)
- **Cumulative (`25dca56..97a80336`)**: `9 files changed, 995 insertions(+), 190 deletions(-)`
- **Merged binaries**: `xlt/build/xlt` (`eb50519c…`), `xlt/build/qemu/libxlt.a` (`9f318c35…`), `qemu-system-aarch64` (`8206bd75…`)

### A.1 Final `boot-storm`, `chain-bench`, IR/BB Compaction, Compile Time & Lookups (`97a80336`)

| Workload / Metric | Baseline (`b93cf17` / unchained / `thr=1`) | Merged P3.4 (`97a80336`) | Improvement |
|---|---:|---:|---:|
| **`boot-storm` wall** (500 one-shot MMU=1 funcs + hot loop) | `746.9 ms` (`thr=1`) | **`33.2 ms`** (`thr=4`) | **22.5× faster** |
| **`boot-storm` compile (`translate + opt + jit`)** | `682.1 ms` (`511` misses) | **`27.2 ms`** (`9` misses, `tier0=516`) | **25.1× less compile / 56.8× fewer compiles** |
| **`chain-bench` exec** (MMU=1 cross-page `BL`/`BLR`/`RET` + SoftTLB) | `12.91 ms` (`54.2 MIPS`) | **`2.52 ms`** (`277.3 MIPS`) | **5.12× faster** |
| **`chain-bench` C++ lookups / chained hops** | `199,994` lookups / `0` chains | **`3,334` lookups / `196,660` chains** (`98.3%`) | **60.0× fewer lookups** |
| **`mmu16k.elf` IR / BBs (`thr=1` -> default `thr=4`)** | `41,715` IR / `5,047` BBs (`32` funcs) | `19,370` IR / `3,168` BBs (`thr=1`) → **`12,296` IR / `2,066` BBs (`20` funcs, `tier0=47`)** | **-70.5% IR / -59.1% BBs** (`-53.6%/-37.2%` per-block) |
| **`mmu16k.elf` compile (`translate + opt + jit`) / wall** | `243.5 ms` compile / `246.4 ms` wall | **`164.4 ms` compile / `170.1 ms` wall** | **-32.5% compile / -31.0% wall** |
| **`atpar.elf` IR / BBs (`thr=1` -> default `thr=4`)** | `23,613` IR / `1,362` BBs (`41` funcs) | `4,963` IR / `840` BBs (`thr=1`) → **`4,080` IR / `661` BBs (`16` funcs, `tier0=38`)** | **-82.7% IR / -51.5% BBs** (`-79.0%/-38.3%` per-block) |
| **`atpar.elf` compile (`translate + opt + jit`) / wall** | `97.3 ms` compile / `99.9 ms` wall | **`60.8 ms` compile / `62.7 ms` wall** | **-37.5% compile / -37.2% wall** |
| **`bench.a64.elf` lookups / chains / `indcall`** | `16,079,255` lookups / `0` chains / `41.8M` cyc | **`325,607` lookups / `15,753,648` chains / `11.38M` cyc** (`wall=3.15 s`, `opt+jit=0.86 s`) | **49.4× fewer lookups / 3.67× faster `indcall`** |
| **`mmu-bench P3.3-stlb-fast`** (64 KiB MMU=1) | `301.2 MIPS` (`exec=7.3 ms`) | **`371.9 MIPS` (`exec=5.9 ms`)** | **+23.5%** |
| **`ws-4MiB P3.3-stlb`** (4 MiB MMU=1, 99.5% hit) | `171.9 MIPS` (`compile=12.3 ms`) | **`243.7 MIPS` (`exec=3.8 ms`, `compile=7.5–8.5 ms`)** | **+41.8% exec / -31–39% compile** |

### A.2 Post-Merge Per-Commit Verification Summary (`t241`)

- **Commit 1 (`cfc50220`)**: `make -C xlt clean && make -C xlt -j16` (0 warnings), `make -C xlt test` default 29/29 & `XLT_JIT_MMU=0` 29/29 (`jit_mmu_test` 140/140).
- **Commit 2 (`37a7a481`)**: `make -C xlt clean && make -C xlt -j16` (0 warnings), `make -C xlt test` default 29/29 & `XLT_JIT_MMU=0` 29/29 (`jit_mmu_test` 152/152).
- **Commit 3 (`97a80336`)**: `make -C xlt clean && make -C xlt -j16` (0 warnings), `make -C xlt test` default 29/29 & `XLT_JIT_MMU=0` 29/29 (`jit_mmu_test` 160/160).
- **QEMU P1/P2 & 6-path (`8206bd75…`)**: `p1/run.sh` PASS; `p2/run.sh` default & `XLT_JIT_MMU=0` both 5/5 PASS (`259/19/419/316/26 B`); `mmu16k` (`3e5b9b54…`, 470 B) & `atpar` (`5fe2f402…`, 832 B) 6/6 identical.

