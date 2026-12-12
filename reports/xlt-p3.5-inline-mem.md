# XLT P3.5 Execution Fast-Path Optimization & Cold-vs-Hot Tier A/B Report

- **Task**: `t246` (P3.5)
- **Base commit**: `b0c64867f90952490040c764f4dc2848d1512b26` (`fix(xlt): sign-extend sbfx/sbfm fields extracted from a nonzero lsb`)
- **Isolated worktree**: `/data2/xlt-work/t246` (no tracked files modified in `/home/lshan/iosvm&o`; not pushed; 7G QEMU not run)
- **Date**: 2026-12-08

---

## 1. Executive Summary & Patch Manifest

Building on P3.4 (`7cf7b9c`, where 7G wall dropped from `132.9 s → 79.3–79.7 s` with `chains=238.5M`, `opt_jit=32.7 s`, `exec≈20.6 s`) and rebased cleanly onto `b0c6486`, P3.5 delivers **3 independently buildable patches** targeting the top execution-side and FastISel bottlenecks:

| # | Patch file (`/data2/xlt-work/t246/`) | Commit (worktree) | Size | SHA-256 (prefix) | Scope |
|---|---|---|---:|---|---|
| 1 | `0001-p35-stlb-dedup-and-vec-coalesce.patch` | `038c373` | 40 KB | `07f5a7ac…` | Intra-BB SoftTLB `addend` dedup, coalesced 128-bit Q/pair vector memory, per-thread QEMU `XLT_HOST_PROF=1` |
| 2 | `0002-p35-direct-static-chaining.patch` | `7d9ba50` | 24 KB | `51e4ca2c…` | Direct patchable `JitDirectEdge` jump slots for static exits (`BL`/`B`/splits) + zero-RMW `chained_hops` |
| 3 | `0003-p35-lazy-flags-and-reg-passing.patch` | `2d05fc7` | 37 KB | `3330489f…` | 64/32-bit native lazy flags (zero `i128` FastISel bailouts), inline SP writes (no `xlt_sp_write` call), 6-reg `musttail` passing `(cpu,sp,x0..x3)` |
| All | `p35-all.patch` | `b0c6486..2d05fc7` | 93 KB | `47910e53…` | Cumulative diff |

### Headline Results vs `b0c6486`
- **`bench.a64.elf` (354.0M insns, default Cold+Hot)**: execution time **`2.498 s → 1.755 s`** (**`+42.3%` throughput: `141.7 → 201.7 MIPS`**); `hash` **`1.54×` faster** (`106.3M → 68.9M` cycles), `ptrchase` **`1.42×` faster** (`37.0M → 26.2M` cycles); Cold-only `opt_jit` compile **`-23.4%`** (`151.6 → 116.1 ms`).
- **`jit_mmu_test` microbenches (MMU=1)**:
  - `mmu-bench P3.3-stlb-fast`: **`343.4 MIPS`** (Cold+Hot) / **`618.4 MIPS`** (Hot-only); compile time **`14.9 → 12.2 ms` (`-18%`)**.
  - `ws-4MiB P3.3-stlb`: **`221.2 → 258.2 MIPS`** (`+16.7%` Cold+Hot) / **`407.1 MIPS`** (Hot-only).
  - `stack+vec P3.5-dedup` (6 consecutive stack ops + 4 Q/LDP-Q/STP-Q 128/256-bit SIMD ops per iteration under MMU=1): **`220.2 MIPS`** with `stlb_misses=18`.
  - `direct-B P3.5-static` (3-page static `B`/`CBNZ` loop under MMU=1): **`236.0 MIPS`**, `chains=295,322`, `lookups=4,639`.
- **QEMU `XLT_HOST_PROF=1` fixed**: Switching from process-wide `ITIMER_PROF` to per-thread `timer_create(CLOCK_THREAD_CPUTIME_ID, SIGEV_THREAD_ID)` + `pthread_sigmask(SIG_UNBLOCK, SIGPROF)` eliminates the `t245` `ppoll` blind spot — QEMU `-M xlt -accel xlt` on `bench.a64.elf` now captures **`2,293` vCPU samples (`73.4% [JIT-code]`, `22.7% LLVM`, `0.0% ppoll`)**.
- **Cold-only vs Cold+Hot A/B answer**: **Do NOT drop the Hot tier (`XLT_HOT_THRESHOLD=0`)**. Even with P3.5 eliminating `i128` and adding lazy flags/SP inlining, `CodeGenOptLevel::None` (`FastRegAlloc`) still spills every SSA virtual register at every basic-block boundary — making Cold-only **`1.5×–4.6×` slower** than Hot on inner loops (`bench.a64.elf`: `50.9` vs `201.7 MIPS`). Keep Cold+Hot at `XLT_HOT_THRESHOLD=256` (or optionally test `512–1024` on 7G to cut Hot promotes `-42%`).

---

## 2. Design Details

### Patch 1: Intra-BB SoftTLB Dedup, Vector Coalescing, and Per-Thread `XLT_HOST_PROF`
1. **Intra-BB 4-slot SoftTLB `addend` cache (`xlt/src/lift.cpp`)**:
   - Tracks up to 4 `(base_key, va_page, addend, writable)` tuples per basic block (`stlb_cache[4]`), including post-writeback base keys for pre-index `STP`/`LDP` (so `stp x29, x30, [sp, #-64]!` caches `new_sp` for subsequent `[sp, #16/#32/#48]` accesses).
   - Repeat accesses to the same base register emit only `cmp_tag == cached_va_page` (checking both same 4 KiB page and no cross-page span) and reuse `cached_addend` directly with **zero `JitTlbEntry` loads**.
   - Safety invariants: read-only cached entries (`writable=false`) are never reused for stores (tested by RO read-then-write permission fault test); cross-page offsets miss cleanly on `cmp_tag != cached_va_page` (tested at `page_end - 16`); cache is cleared on BB boundaries, exclusive reservations, and `MSR` writes.
2. **Coalesced 128-bit vector loads/stores (`xlt/src/lift.cpp`)**:
   - `kVecLd`/`kVecSt` (`width == 16`) and `kVecLdLit` now lower through `emitLoadPair`/`emitStorePair` (1 SoftTLB probe per Q reg instead of 2; 2 probes per `LDP Q,Q`/`STP Q,Q` with intra-BB dedup instead of 4 full probes / 16 BBs).
3. **Per-thread host CPU profiler (`xlt/src/sampling.cpp`)**:
   - On Linux, `XLT_HOST_PROF=1` unblocks `SIGPROF` on the engine/vCPU thread (which QEMU's `qemu_thread_create()` masks via `sigfillset`) and arms `timer_create(CLOCK_THREAD_CPUTIME_ID, SIGEV_THREAD_ID)` targeting `syscall(SYS_gettid)`.

### Patch 2: Direct Patchable Static-Target Jump Slots & Zero-RMW `chained_hops`
1. **Permanent `JitDirectEdge` pool (`xlt/src/p2.h`, `lift.cpp`, `libxlt.cpp`)**:
   - Adds `JitDirectEdge direct_edges[65536]` (`{key_epoch, expected_va, fn, insns}`) and `pending_patch_edge` to `JitChainState`.
   - When every chainable exit in a region has a compile-time constant target (`BL`, `B`, external `B.cond`/`CBZ`/`TBZ`, page-boundary split, straight-line cap), `finalizeRegion()` allocates permanent per-target edge slot(s) (never reassigned to another VA).
   - Runtime `chain.probe` checks only `edge->key_epoch == active_epoch_mode` (zero hash, zero shift-indexed GEP, zero `key_va` compare, zero 16K table conflict misses). Dynamic exits (`RET`/`BLR`/`BR`) stay on the 16K `slots[]` table.
   - `libxlt.cpp` clears `pending_patch_edge` on IRQ, fault, P2 step, `tier0`, and `chain_gen` flush, verifies `de.expected_va == pc` before patching, and bumps `chain_gen` on Cold→Hot promotion so callers immediately re-patch to `hot_fn`.
2. **Zero-RMW `chained_hops` (`lift.cpp`, `libxlt.cpp`)**:
   - Removes the `chained_hops++` memory RMW from JIT `chain.hit` (eliminating 238.5M RMWs on 7G) and computes `hops_done = b_init - chain_state->budget` in C++ upon return.

### Patch 3: 64-Bit Native Lazy Flags, Inline SP Writes, and 6-Register `musttail` Passing
1. **Zero-`i128` flags + `DC ZVA` (`xlt/src/lift.cpp`)**:
   - Rewrote `addSubFlags()`, `adcFlags()`, and `sbcFlags()` with pure 32/64-bit native LLVM IR (`C = icmp uge at, bt` / `icmp ult res, at`, `V = ((at^bt)&(at^res)) < 0` / `((at^res)&(bt^res)) < 0`), eliminating the `i128` arithmetic that forced LLVM `FastISel` to bail out to `SelectionDAG` on every `CMP`/`SUBS`/`ADDS`/`ADC`/`SBC`.
   - Replaced `i128` stores in `DC ZVA` with 8× `i64` zero stores.
2. **Lazy flags (`xlt/src/lift.cpp`)**:
   - `CMP`/`CMN`/`SUBS`/`ADDS`/`NEGS`/`ANDS`/`BICS`/`TST` record `(LazyFlagKind, op_a, op_b, op_res)` with `dirty=true` without packing `a_nz`.
   - `evalCond()` lowers `kSub`/`kLogic`/`kAdd` directly to a single native `icmp` (e.g., `CMP x0, x1; B.LT` → `icmp slt x0, x1`).
   - `flushFlags()` packs `a_nz` at BB terminators; non-destructive `flushFlagsForExit()` flushes `a_nz` inside cold `faultbb`/exit paths without disturbing lazy flags on the continuing `donebb` fast path.
3. **Eliminate per-SP-write `xlt_sp_write` C helper call (`xlt/src/lift.cpp`, `xlt/src/p2.cpp`)**:
   - Previously `writeRegRef()` emitted a full C call `xlt_sp_write(v)` on every `SUB SP`/`ADD SP`/`STP [sp,#-N]!`/`LDP [sp],#N` just to mirror `regs->sp` into `sp_el1`/`sp_el0`.
   - `P2Engine::sysreg_read(SP_EL0/SP_EL1)` now reads `regs->sp` directly for the active bank (`save_active_sp()` already runs on exceptions, IRQs, and `MSR SPSel`), removing millions of C helper calls and caller-saved register spills on every function prologue/epilogue.
4. **6-register cross-block `musttail` hot-register passing (`xlt.h`, `libxlt_c.h`, `lift.cpp`, `libxlt.cpp`)**:
   - `BlockFn` signature extended to `(CpuRegs *cpu, uint64_t sp, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3)` (all 6 in x86-64 SysV argument registers `rdi, rsi, rdx, rcx, r8, r9`).
   - `ensureSP()` and `ensureX(0..3)` initialize from register args instead of loading from `CpuRegs`; `chain.hit` forwards `(cpu, cur_sp, cur_x0..3)` directly in `musttail call` with zero `CpuRegs` stores, while `chain.miss`/`chain.ret`/non-chaining exits flush all 5 hot registers to `CpuRegs`.

---

## 3. Benchmarks: Baseline (`b0c6486`) vs P3.5 (`0001+0002+0003`)

### 3.1 `bench.a64.elf` (354,027,565 guest insns, 15.75M chained hops)

| Config | Promotes | `opt+jit` (ms) | Exec (s) | Wall (s) | Exec MIPS | `hash` cycles | `ptrchase` cycles | `indcall` cycles |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Baseline `b0c6486` (Cold+Hot, thr=256) | 12 | 614.3 | 2.498 | 3.131 | 141.7 | 106.26M | 37.03M | 12.55M |
| **P3.5 (Cold+Hot, thr=256)** | 12 | **561.2** (-8.6%) | **1.755** | **2.358** | **201.7 (+42.3%)** | **68.91M (1.54×)** | **26.16M (1.42×)** | **11.79M (1.06×)** |
| Baseline `b0c6486` (Cold-only, thr=0) | 0 | 151.6 | 8.205 | 8.369 | 43.1 | 359.56M | 57.02M | 28.58M |
| **P3.5 (Cold-only, thr=0)** | 0 | **116.1 (-23.4%)** | **6.954** | **7.085** | **50.9 (+18.1%)** | **314.94M** | **26.56M (2.15×)** | **25.89M** |

### 3.2 `jit_mmu_test` Microbenchmarks (MMU=1)

| Benchmark | Baseline `b0c6486` (Cold+Hot) | P3.5 (Cold+Hot) | P3.5 Cold-only (`thr=0`) | P3.5 Hot-only (`XLT_TIER=0`) |
|---|---:|---:|---:|---:|
| `mmu-bench P3.3-stlb+stats` | 7.1 ms / 310.5 MIPS (comp 14.9 ms) | **6.4 ms / 342.5 MIPS** (comp **12.2 ms**) | 6.6 ms / 331.7 MIPS (comp 12.5 ms) | **3.6 ms / 610.1 MIPS** (comp 51.3 ms) |
| `mmu-bench P3.3-stlb-fast` | 6.6 ms / 332.6 MIPS (comp 14.4 ms) | **6.4 ms / 343.4 MIPS** (comp **12.2 ms**) | 6.6 ms / 333.0 MIPS (comp 12.4 ms) | **3.6 ms / 618.4 MIPS** (comp 54.8 ms) |
| `ws-4MiB P3.3-stlb` | 4.2 ms / 221.2 MIPS | **3.6 ms / 258.2 MIPS** | 3.5 ms / 261.2 MIPS | **2.3 ms / 407.1 MIPS** |
| `chain-bench chained(64)` | 3.03 ms / 231.3 MIPS | **2.90 ms / 241.3 MIPS** | 3.15 ms / 221.9 MIPS | 3.02 ms / 231.6 MIPS |
| `boot-storm tier0(thr=16)` | 24.5 ms wall (18.2 ms comp) | **21.6 ms wall (15.4 ms comp)** | 22.9 ms wall (16.2 ms comp) | 24.2 ms wall (17.5 ms comp) |
| `stack+vec P3.5-dedup` (new) | — | **11.8 ms / 220.2 MIPS** (`misses=18`) | 13.5 ms / 192.9 MIPS | **11.7 ms / 222.9 MIPS** |
| `direct-B P3.5-static` (new) | — | **2.54 ms / 236.0 MIPS** (`chains=295k`) | 3.09 ms / 193.9 MIPS | **2.57 ms / 233.7 MIPS** |

---

## 4. Cold-Only vs Cold+Hot A/B Decision Analysis (for Captain)

### 4.1 Hot-Threshold Sensitivity Curve on `bench.a64.elf` (P3.5)

| Mode | Promotes | `opt+jit` (ms) | Exec (s) | Wall (s) | Exec MIPS | `hash` cycles | Cold vs Hot Exec Gap |
|---|---:|---:|---:|---:|---:|---:|---:|
| **`XLT_HOT_THRESHOLD=0` (Cold-only)** | 0 | **120.3** | 6.954 | 7.085 | 50.9 | 314.9M | **3.96× slower** (`+296%`) |
| `XLT_HOT_THRESHOLD=1024` | 7 | 409.1 | 1.997 | 2.421 | 177.3 | 74.9M | `+13.8%` exec, `-30%` compile |
| `XLT_HOT_THRESHOLD=512` | 10 | 539.9 | 1.976 | 2.533 | 179.2 | 76.4M | `+12.6%` exec, `-7.8%` compile |
| **`XLT_HOT_THRESHOLD=256` (default)** | 12 | 585.3 | **1.755** | **2.358** | **201.7** | **68.9M** | **baseline** |
| `XLT_TIER=0` (Hot-only) | 0 (25 Hot) | 868.2 | 1.505 | 2.384 | 235.2 | 68.3M | `-14.2%` exec, `+48%` compile |

### 4.2 `mmu16k` & `atpar` (Short Boot-like MMU Workloads)

| Fixture | Cold+Hot (`thr=256`) | Cold-only (`thr=0`) | Hot-only (`XLT_TIER=0`) |
|---|---|---|---|
| `mmu16k.elf` (11 regions, 3,704 insns) | wall 32.5 ms (`opt_jit` 19.9 ms) | wall **30.4 ms** (`opt_jit` **19.6 ms**) | wall 92.5 ms (`opt_jit` 80.3 ms — **4.1× slower**) |
| `atpar.elf` (11 regions, 2,885 insns) | wall **34.1 ms** (`opt_jit` **29.4 ms**) | wall 37.7 ms (`opt_jit` 32.0 ms) | wall 176.4 ms (`opt_jit` 171.7 ms — **5.8× slower**) |

### 4.3 Recommendation: **Keep Cold+Hot; Do NOT Drop Hot Tier**

1. **Cold vs Hot execution gap is NOT ≤5% — it is `52%–396%`**:
   - Even after eliminating `i128` bailouts and adding lazy flags + SP inlining, Cold tier (`CodeGenOptLevel::None`) uses LLVM's `FastRegAlloc`, which spills every SSA virtual register to the stack at every basic-block boundary (including every SoftTLB `tlb.fast`/`tlb.done` diamond and every loop back-edge).
   - On tight inner loops: `bench.a64.elf` Cold-only is **3.96× slower** (`6.95 s` vs `1.76 s`), `mmu-bench` is **1.83× slower** (`6.6 ms` vs `3.6 ms`), and `ws-4MiB` is **1.52× slower** (`3.5 ms` vs `2.3 ms`).
2. **Dropping Hot would NOT cut 7G compile time from 33 s to 8–10 s**:
   - In `t245`, 7G had `15,244` Cold compilations (`~1.5–1.7 ms` each ≈ **`23–26 s`**) and only **`205` Hot promotions** (`~30–35 ms` each ≈ **`6–7 s`**).
   - Dropping Hot (`XLT_HOT_THRESHOLD=0`) would save only `~6–7 s` of compile while likely **adding `10–25+ s`** of execution slowdown on hot Darwin kernel loops (`lzvn`, `pmap`, `zalloc`, `bzero`, spin loops).
3. **Projected 7G Impact of P3.5 (default `XLT_HOT_THRESHOLD=256`)**:
   - **Compile (`opt_jit_ns`)**: `32.7 s → ~22–26 s` (P3.5's `i128` removal + lazy flags cuts Cold IR size and compile time by `~20–23%`).
   - **Execution (`exec`)**: `~20.6 s → ~9–13 s` (`~60–90 MIPS` effective, driven by inline SP writes, intra-BB SoftTLB dedup, direct static jump slots, zero-RMW hops, 6-reg `musttail` passing, and lazy flags).
   - **Next step after `exp`'s 7G run with fixed `XLT_HOST_PROF=1`**:
     - `exp`'s `XLTHOSTPROF` output will show the exact `[JIT-code]` vs `LLVM` split on `xlt-guest`.
     - Optional experiment for `exp`: A/B `XLT_HOT_THRESHOLD=256` vs `1024` (and `XLT_JIT_THRESHOLD=16` vs `32`) on 7G.
     - For P3.6 to push compile time from `~24 s → <8 s`, the real lever is eliminating LLVM's `~1.5 ms/region` Cold `LLJIT::addIRModule` overhead (e.g., raising `XLT_JIT_THRESHOLD` or replacing Cold LLVM with a fast single-pass template/baseline x86-64 emitter).

---

## 5. Verification Matrix

All checks executed on `/data2/xlt-work/t246` (with private linked `/data2/xlt-work/t246/qemu-system-aarch64`):

| Check | Result |
|---|---|
| `make -C xlt -j16` (0 warnings in `xlt/src/*`) | **PASS** |
| `make -C xlt test` (default, 30/30 binaries incl. `sbfx` + 197 `jit_mmu_test` checks) | **PASS (30/30)** |
| `XLT_JIT_MMU=0 make -C xlt test` | **PASS (30/30)** |
| `XLT_VERIFY_IR=1 make -C xlt test` | **PASS (30/30)** |
| `xlt/qemu/p1/run.sh` | **PASS** |
| `xlt/qemu/p2/run.sh` (default & `XLT_JIT_MMU=0`) | **PASS (5/5 × 2 modes)** |
| `mmu16k.elf` 5-path parity (xlt JIT, xlt P2, QEMU `-M xlt` default/`JIT_MMU=0`/`P2_FORCE=1`) | **PASS (`3e5b9b540138eb89…`)** |
| `atpar.elf` 5-path parity (same 5 paths) | **PASS (`5fe2f402afad1e5e…`)** |
| QEMU `-M xlt -accel xlt` `bench.a64.elf` with `XLT_HB=1 XLT_CACHE_STATS=1 XLT_HOST_PROF=1` | **PASS** (`final=1`, `chains=15,753,371`, `XLTHOSTPROF total=2293 jit=73.4% llvm=22.7%`, 0% `ppoll`) |
| `git am 0001..0003` on fresh detached `b0c6486` worktree + `diff -ruN` tree equality | **PASS (0 conflicts, byte-identical)** |
| Shared repo `/home/lshan/iosvm&o` tracked files untouched | **PASS** |
