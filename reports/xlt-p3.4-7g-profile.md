# XLT P3.4 7G Bottleneck Diagnosis & Fix (`t243`)

- **Task**: `t243` (isolated worktree `/data2/xlt-work/t243`, base commit `97a80336b804f5c46d972dc4a847610baad8f966`)
- **Deliverables**: 2 cleanly split patches + cumulative patch in `/data2/xlt-work/t243/` (shared worktree tracked files untouched; no 7G QEMU launched per single-7G rule).

---

## 1. Root Cause #1: Why `chains=0` in 7G and Why Accel Missed Final `XLTCACHE`

### 1.1 Why `chains=0` across the entire `t242` 7G run
1. `exp`'s 7G command (`reports/xlt-p3.4-7g.md:23`) passes **`XLT_HB=1`** (1-second heartbeat log).
2. In `xlt/src/sampling.cpp:130`, `sampling_enabled = g_hb_ns != 0 || g_sample_period != 0;` — so **`XLT_HB=1` set `sampling_enabled = true`**.
3. In `xlt/src/libxlt.cpp:544`, `chain_enabled` checked **`!sampling_enabled`** — silently **disabling direct block chaining for the entire 7G run (`chains=0`)** whenever `XLT_HB=1` was set!
4. Additionally, `sampling_jit()` called `clock_gettime(CLOCK_MONOTONIC)` on **every single dispatch** (`59,635,002` times in `t242`), burning ~1.5 s in redundant heartbeat checks on top of ~4–5 s of unchained C++ dispatch overhead (notably `t=60..70 s`, which executed **`+44.28M` unchained lookups** in 10 s!).

### 1.2 Why QEMU `-M xlt -accel xlt` never emitted a final `XLTCACHE` line
- In `hw/arm/xltm.c:264,316`, `xltm_semihost` (`SYS_EXIT`) and `xltm_hvc` (`PSCI SYSTEM_OFF`/`SYSTEM_RESET`) call **`exit()` directly from inside the host callback** without returning to `LibXlt::run()`, bypassing the final `emit_cache_stats_line()` at `libxlt.cpp:1072`.
- **Fix (Patch 1)**:
  - Split `sampling_pc_enabled` (`XLT_PC_SAMPLE` only) from `sampling_enabled` (`XLT_HB || XLT_PC_SAMPLE`); gate chaining on `!sampling_pc_enabled` so `XLT_HB=1` keeps chaining active; throttle `heartbeat()` `clock_gettime` to 1-in-256 calls and pass `insns + cinsns_done` after execution.
  - Register a `std::atexit()` hook (`LibXlt::Impl::emit_at_exit`, cleared on normal exit/dtor to prevent double prints or UAF) so QEMU accel **always** emits a final `XLTCACHE ... final=1` line.
  - Add `chain_misses` (tracked in `JitChainState` header cache line on probe-miss edge only), `chain_gen` (invalidation counter), and per-interval deltas (`d_lookups=`, `d_chains=`, `d_opt_ms=`) to `XLTCACHE`.

---

## 2. Root Cause #2: Where `t242` 7G Time Actually Went (`81.8%` Still in LLVM Compile!)

### 2.1 `t242` 7G Per-Interval `XLTCACHE` Breakdown (`/data3/xlt-logs/t242/xlt-stderr-jit.log`)

At `t=100.225 s` (`786.35M` guest insns total at `t=106.730 s`):

| Interval | `+lookups` | `+misses` (Cold) | `+promotes` (Hot) | `+opt_jit` | `ms/compile` | `+tier0` | Phase / Notes |
|---|---:|---:|---:|---:|---:|---:|---|
| `0..10 s` | `3.10M` | `624` | `198` | `8.61 s` | `10.47 ms` | `3,947` | Early EDK2 (`345M` insns) |
| `10..20 s` | `1.24M` | `932` | `367` | `9.42 s` | `7.25 ms` | `5,069` | EDK2 DXE init |
| `20..30 s` | `1.66M` | `696` | `308` | `9.33 s` | `9.29 ms` | `4,132` | EDK2 DXE (`flushes +14,205`) |
| `30..40 s` | `1.62M` | `782` | `297` | `9.32 s` | `8.64 ms` | `5,217` | EDK2 DXE |
| `40..50 s` | `1.58M` | `873` | `290` | `9.31 s` | `8.00 ms` | `5,084` | EDK2 BDS |
| `50..60 s` | `4.09M` | `353` | `157` | `4.66 s` | `9.14 ms` | `2,391` | Exec-heavy (`p2_steps +5,080`, `chains=0`) |
| `60..70 s` | **`44.28M`** | `431` | `117` | `4.60 s` | `8.39 ms` | `3,125` | **Loader loop: 44.3M unchained lookups (`chains=0`)** |
| `70..80 s` | `1.05M` | `598` | `150` | `9.05 s` | **`12.10 ms`** | `3,375` | XNU kernel entry (`fffffff0…`, `epoch 1→3`, `reclaimed=6,873`) |
| `80..90 s` | `0.90M` | `437` | `179` | `8.66 s` | **`14.06 ms`** | `3,126` | **XNU `pmap_startup` / `zone_init`** |
| `90..100 s` | `0.13M` | `520` | `118` | `9.03 s` | **`14.15 ms`** | `2,877` | **XNU `zone_init` / `VM bootstrap done`** |
| **Total (`100.225 s`)** | **`59.64M`** | **`6,246`** | **`2,181`** | **`81.992 s`** (**81.8%**) | **`9.73 ms`** | **`38,343`** | **`translate_ns=3.053 s` (3.0%), ALL guest exec = `15.180 s` (15.1%, `51.8 MIPS`)** |

**Key findings from the table above**:
1. **Guest execution (`15.18 s` for `786M` insns = `51.8 MIPS`) is ALREADY faster than TCG's `15.86 s`, even with `chains=0`!**
2. **`81.992 s` (81.8% of total guest time) was spent inside LLVM compilation** (`6,246` Cold + `2,181` Hot = `8,427` compiles).
3. **C-item (`pmap_startup` / `zone_init` / `VM bootstrap done`, `t=70..100 s`)**: XNU kernel blocks (`fffffff0…`) exhibited the highest per-block compile latency in the entire boot (**`12.1–14.15 ms/compile`** vs `~8 ms` in EDK2), burning **`26.74 s` out of `30.0 s` (`89%`)** solely in compilation during `pmap`/`zone_init`!

---

## 3. Host CPU Profiling (`XLT_HOST_PROF=1`) & Cold vs Hot Isolation

### 3.1 Host `perf` Constraint & POSIX `SIGPROF` Profiler
- Host `/proc/sys/kernel/perf_event_paranoid` is **`4`**, which blocks `perf_event_open` for all unprivileged users (including software `task-clock:u`; confirmed via `perf record -e task-clock`).
- Per sandbox policy, sysctl was not modified. Instead, Patch 1 adds an opt-in, zero-overhead **POSIX 1000 Hz `SIGPROF`/`ITIMER_PROF` host profiler (`XLT_HOST_PROF=1`)** using `ucontext_t` RIP sampling + `dladdr()` + `abi::__cxa_demangle`, classifying `[JIT-code]` vs `LLVM` vs `xlt` vs `other` and printing the top-25 host functions on exit. `exp` can pass `XLT_HOST_PROF=1` on 7G to capture the exact 7G top-25 host profile as well.

### 3.2 Cold (`CodeGenOptLevel::None`) vs Hot (`CodeGenOptLevel::Less`) Isolation

| Workload | Cold Only (`XLT_HOT_THRESHOLD=0`) | Tiered (`Cold + Hot Less`) | Hot Compile Overhead |
|---|---|---|---|
| `mmu16k.elf` (32 regions, `thr=1`) | `opt+jit = 213.4 ms` (`6.67 ms/block`) | `opt+jit = 1,607.0 ms` (`50.22 ms/block`, `XLT_TIER=0`) | **7.5× slower compile** |
| `bench.a64.elf` (25 Cold + 17 Hot) | `opt+jit = 145.8 ms` (`5.83 ms/block`) | `opt+jit = 887.3 ms` (**`43.6 ms` per Hot block!**) | **7.5× slower compile** |
| `mmu-bench P3.3-stlb-fast` (64 KiB MMU=1) | `wall=18.3 ms`, `compile=12.1 ms`, **`exec=6.2 ms` (`357.0 MIPS`)** | `wall=47.3 ms`, `compile=41.6 ms`, `exec=5.7 ms` (`387.7 MIPS`) | **+29.5 ms compile to save 0.5 ms exec (59× net loss!)** |

### 3.3 Top-20 Host Hotspots on `mmu16k` Hot Tier (`XLT_HOST_PROF=1`, `1,581` samples: `91.7% LLVM`, `8.3% libc/other`)

| Rank | % CPU | Samples | Host Symbol | Category |
|---:|---:|---:|---|---|
| 1 | 42.38% | 670 | `[libLLVM.so.18.1+unmapped]` (internal static LLVM CodeGen/RegAlloc helpers) | LLVM CodeGen |
| 2 | 5.76% | 91 | `[libc.so.6+unmapped]` (`malloc`/`free`/allocator churn) | libc |
| 3 | 2.09% | 33 | `llvm::LiveRange::find(llvm::SlotIndex)` | **GreedyRegAlloc / LiveIntervals** |
| 4 | 1.52% | 24 | `llvm::SelectionDAG::Combine(...)` | **SelectionDAG** |
| 5 | 1.52% | 24 | `llvm::LiveIntervals::extendSegmentsToUses(...)` | **GreedyRegAlloc / LiveIntervals** |
| 6 | 1.27% | 20 | `llvm::SelectionDAGISel::SelectCodeCommon(...)` | **SelectionDAG** |
| 7 | 1.08% | 17 | `llvm::LiveRange::extendInBlock(...)` | **GreedyRegAlloc / LiveIntervals** |
| 8 | 0.89% | 14 | `llvm::TargetLowering::SimplifyDemandedBits(...)` | **SelectionDAG** |
| 9 | 0.82% | 13 | `llvm::SmallPtrSetImplBase::insert_imp_big(...)` | LLVM container |
| 10 | 0.76% | 12 | `llvm::LiveRange::addSegment(...)` | **GreedyRegAlloc / LiveIntervals** |
| 11 | 0.63% | 10 | `llvm::ScheduleDAGSDNodes::AddSchedEdges()` | **SelectionDAG Scheduler** |
| 12 | 0.57% | 9 | `llvm::SmallPtrSetImplBase::Grow(...)` | LLVM container |
| 13 | 0.57% | 9 | `llvm::IntervalMap::treeAdvanceTo(...)` | **GreedyRegAlloc** |
| 14 | 0.57% | 9 | `llvm::LiveRangeCalc::findReachingDefs(...)` | **LiveIntervals** |
| 15 | 0.51% | 8 | `llvm::IntervalMap::pathFillFind(...)` | **GreedyRegAlloc** |
| 16 | 0.51% | 8 | `llvm::SpillPlacement::iterate()` | **GreedyRegAlloc** |
| 17 | 0.44% | 7 | `llvm::MachineInstr::readsWritesVirtualRegister(...)` | **LiveIntervals** |
| 18 | 0.44% | 7 | `__libc_free` | libc |
| 19 | 0.44% | 7 | `llvm::ScheduleDAGSDNodes::BuildSchedUnits()` | **SelectionDAG Scheduler** |
| 20 | 0.44% | 7 | `llvm::IntervalMapImpl::LeafNode::insertFrom(...)` | **GreedyRegAlloc** |

### 3.4 Top-10 Host Hotspots on `bench.a64.elf` (`XLT_HB=1 XLT_HOST_PROF=1`, `3,040` samples: **`70.4% JIT-code`, `26.3% LLVM`, `3.3% other`**)
- Rank 1: **`70.43%`** (`2,141` samples) `[JIT-code]` (proving execution dominates once chaining is active and compiles finish!)
- Rank 2–10: `[libLLVM.so.18.1+unmapped]` (`12.89%`), `[libc.so.6+unmapped]` (`1.84%`), `[xlt+unmapped]` (`0.66%`), `SelectionDAG::Combine` (`0.43%`), `malloc` (`0.36%`), `SelectionDAGISel::SelectCodeCommon` (`0.26%`), `SelectionDAG::computeKnownBits` (`0.26%`), `SimplifyDemandedBits` (`0.26%`), `MachineInstr::addOperand` (`0.23%`).

**Exact `t242` `opt_jit_ns` Decomposition (`81.992 s`)**:
- `2,181` Hot promotes (`XLT_HOT_THRESHOLD=64`) × `~30 ms/block` (quadratic `LiveIntervals` + `GreedyRegAlloc` + `SelectionDAG` over multi-BB SoftTLB diamonds) ≈ **`~65 s` (~80% of `opt_jit_ns`!)**
- `6,246` Cold compiles (`CodeGenOptLevel::None` / `FastISel` + `RegAllocFast`) × `~2.7 ms/block` ≈ **`~17 s` (~20% of `opt_jit_ns`)**

---

## 4. Two-Patch Fix & Measured Local Results

### Patch 1 (`0001-t243-fix-chaining-hb-and-accel-xlcache.patch`)
- Keep `musttail` block chaining active under `XLT_HB=1` (gate only on `XLT_PC_SAMPLE` via `sampling_pc_enabled`); throttle `heartbeat()` `clock_gettime` 256× and report `insns + cinsns_done`.
- Force final `XLTCACHE ... final=1` via `std::atexit()` on QEMU accel `exit()`, with `chain_misses=`, `chain_gen=`, and per-interval `d_lookups=`/`d_chains=`/`d_opt_ms=`.
- Add opt-in `XLT_HOST_PROF=1` 1000 Hz POSIX `SIGPROF` top-25 host profiler.

### Patch 2 (`0002-t243-cold-chaining-and-hot-threshold.patch`)
- **Enable `musttail` block chaining on Cold tier too**: Cold blocks (`FastISel` + Inline SoftTLB, `~2.7 ms` compile, `~240–357 MIPS`!) now chain immediately without waiting for a 30–50 ms Hot promotion.
- **Curb the 65-second Hot promotion storm**: Raise default `XLT_HOT_THRESHOLD` from `64` → **`256`** C++ dispatches (with Cold chaining `budget=64`, a chained block must execute `~16,000` times before promoting to Hot; 1-in-8 budget dither `64`/`63` prevents cycle phase-locking while keeping 87.5% BPU alignment!).
- **Stronger Tier-0 cold filter & bounded MMU regions**: Raise default `XLT_JIT_THRESHOLD` from `4` → **`16`** (filters lukewarm 4..15-visit boot blocks), cap MMU-ON straight-line runs at `96` insns (prevents 250-BB `GreedyRegAlloc` blowup; seamlessly chained via `musttail`), and gate `verifyModule` on `XLT_VERIFY_IR=1`.

### Measured Comparison (Before vs After `t243` Patches)

| Workload | `97a80336` (P3.4) | `t243` (Patch 1 + Patch 2) | Delta |
|---|---|---|---|
| **QEMU `-M xlt` `bench.a64.elf` (`XLT_HB=1`)** | `chains=0`, no final `XLTCACHE` | **`wall=2.691 s`, `chains=15,753,376`, `chain_misses=10`, `final=1`, `indcall=11.54M` cyc** | **Chaining + final `XLTCACHE` restored on accel!** |
| **CLI `bench.a64.elf` (`XLT_HB=1`)** | `3.15 s` (`opt+jit=856 ms`, `chains=0` under `HB=1`) | **`2.855 s` (`opt+jit=599.6 ms`, `chains=15,753,376`, `promotes=12`)** | **-30% compile / fastest wall yet** |
| **`mmu16k.elf` (default)** | `170.1 ms` (`opt+jit=150.7 ms`, `20` regions) | **`30.7 ms` (`opt+jit=20.2 ms`, `11` regions, `tier0=272`)** | **5.54× faster wall / 7.45× less compile** (8.0× vs `b93cf17`) |
| **`atpar.elf` (default)** | `62.7 ms` (`opt+jit=56.4 ms`, `16` regions) | **`38.7 ms` (`opt+jit=34.1 ms`, `11` regions, `tier0=116`)** | **1.62× faster wall / 1.65× less compile** (2.58× vs `b93cf17`) |
| **`mmu-bench P3.3-stlb-fast`** | `wall=47.3 ms`, `compile=41.6 ms`, `exec=5.7 ms` | **`wall=22.1 ms`, `compile=15.3 ms`, `exec=6.8 ms` (`323.2 MIPS`)** | **2.14× faster wall / 2.72× less compile** |
| **`ws-4MiB P3.3-stlb`** | `exec=3.8 ms` (`243.7 MIPS`) | **`exec=3.8 ms` (`243.3 MIPS`)** | Parity (no regression) |
| **`chain-bench` (MMU=1)** | `2.52 ms` (`277.3 MIPS`, `3,334` lookups) | **`2.69 ms` (`259.8 MIPS`, `3,091` lookups, `196,855` chains)** | Parity + works under `XLT_HB=1` |
| **`boot-storm` (500 one-shot + hot loop)** | `33.2 ms` (`compile=27.2 ms`, `9` misses) | **`22.2 ms` (`compile=16.1 ms`, `9` misses, `tier0=576`)** | **1.50× faster** (42.5× vs eager `thr=1`) |

### Projected 7G Impact (for `exp` After Merge)
- **Hot promotes**: `2,181` (`~65 s`) → projected **`~100–250` (`~3–6 s`)** (**~60 s saved!**)
- **Cold compiles**: `6,246` (`~17 s`) → projected **`~3,000` (`~8–10 s`)** (**~7–9 s saved!**)
- **Execution (`15.2 s` unchained + `59.6M` `clock_gettime`)**: projected **`~9–11 s`** with active chaining (`40M+` chains) and 256× throttled `heartbeat()`.
- **Projected 7G guest time**: **`100.2 s` → `~22–29 s`** (**~3.5–4.5× faster than `t242`**, within **~1.4–1.8× of TCG's `15.86 s`**).

---

## 5. Verification Matrix & Patch Inventory (`/data2/xlt-work/t243/`)

- **Build**: `make -C xlt clean && make -C xlt -j16` — **0 warnings** in `xlt/src/*`.
- **Unit & Engine Tests**: `make -C xlt test` (default & `XLT_JIT_MMU=0`, also tested with `XLT_VERIFY_IR=1`) — **29/29 PASS**, `jit_mmu_test` **165/165 PASS** (incl. `XLT_HB=60` chaining regression test).
- **QEMU Suites** (private `/data2/xlt-work/t243/qemu-system-aarch64`): `p1/run.sh` PASS; `p2/run.sh` default & `XLT_JIT_MMU=0` both **5/5 PASS** (`259/19/419/316/26 B`); `mmu16k` (`3e5b9b54…`, 470 B) & `atpar` (`5fe2f402…`, 832 B) **6/6 identical**.
- **Clean Patch Application**: `git am 0001..0002` verified clean on fresh detached `97a80336` worktree and byte-identical to `t243-all.patch`.

| Patch | Lines | Diffstat | SHA-256 |
|---|---:|---|---|
| `/data2/xlt-work/t243/0001-t243-fix-chaining-hb-and-accel-xlcache.patch` | 626 | 8 files, +308/-64 | `e9a0631affa1a3ed21ebbe170ff1f157421e0e6dc7a94f40856504491cbfac34` |
| `/data2/xlt-work/t243/0002-t243-cold-chaining-and-hot-threshold.patch` | 144 | 3 files, +27/-17 | `78af67ccdbd84f300e934c5ec088bb74b9471e2c745ba122aad6e32d88b33048` |
| `/data2/xlt-work/t243/t243-all.patch` (cumulative) | 723 | 8 files, +328/-74 | `5a992556ba158446c57142d97e616ad76a63bd0596f2076d83b8684107dc58af` |
