# XLT P3.3 Default-JIT 7G Collapse (2.2 kIPS) Root Cause & Fix Report (`t236`)

## 1. Executive Summary

The P3.3 default-JIT 7G collapse (`2.2–2.3 kIPS`, 78 B UEFI banner only) on `822fb55` was diagnosed with newly added runtime diagnostics (`XLTCACHE` periodic stats, `SIGUSR1`/`SIGTERM` clean halt rc 70, `XLT_STOP_PC`, and `XLT_JIT_DEBUG_MISS`) and resolved in an isolated worktree (`/data2/xlt-work/t236`, base `26c42c3`, clean-apply verified on both `26c42c3` and `822fb55`).

**Three compounding defects were found and fixed:**

1. **Primary collapse (300×–2,000× slowdown): `IC IVAU, Xt` global `code_epoch++` storm** — EDK2's `InvalidateInstructionCacheRange` (`0x11df0..0x11dfc` → `0x13280: ic ivau, x0; 0x13284: ret` in SEC/PEI, and `0x47720018/0x4772001c` in DxeCore) executes `ic ivau` for every 64-byte cache line of freshly loaded PE/COFF drivers. `lift.cpp:1006` lowered every `Opcode::kIc` to an unconditional `xlt_ic_invalidate()` (`code_epoch++`) + region exit, wiping the entire L1/L2 cache and reclaiming all ORC modules on every 64-byte line — forcing LLVM to recompile the 3-block `ic ivau` loop itself tens of thousands of times (~2.2 kIPS).
2. **Secondary compile bottleneck: heavyweight `O2` hot-tier pipeline on Inline SoftTLB CFGs** — Once `IC IVAU` was fixed, `XLTCACHE` showed `93.7%` of wall time (`14.0 s / 14.96 s`) in `opt_jit_ns`, with `O2` hot promotions costing **33–170 ms per block** on regions expanded by Inline SoftTLB diamonds.
3. **Timer IRQ starvation under JIT compile pauses: `timer_rearm()` lost-IRQ race** — During EDK2 `ArmTimerDxe` initialization, when a JIT cold-compile pause (>10 ms) occurred between `MRS CNTVCT` and `MSR CNTV_CVAL_EL0`, the newly programmed deadline was already `<= now`. Because `gic_line[27]` was still `1` while `gic_line_armed[27]` had been cleared to `0` by `gic_ack()`, `gic_set_line(27, true)` never saw a `0 → 1` edge and permanently killed timer IRQ 27, stalling EDK2 BDS in `WFI` at `0x1ffaa2604`.

*(Also fixed `sampling_jit(pc, insns)` in `libxlt.cpp` so `XLTHB` accounts for cache hits, not only misses; and restricted `invalidate_tlb()` in `p2.cpp:4161` to `Opcode::kTlbi` only, not `kDc`/`kIc`.)*

### Headline Before / After (7G EDK2 → Darwin Kernel)

| Metric | Broken `822fb55` Default JIT | P2 Baseline (`t218`, `XLT_JIT_MMU=0`) | Fixed `t236` Default JIT | Fixed `t236` (`XLT_SOFTTLB=0 XLT_HOT_THRESHOLD=0`) |
| --- | ---: | ---: | ---: | ---: |
| Guest rate (overall avg) | **2.28 kIPS** (714k @ 313 s) | 0.474 MIPS avg (0.66–0.69 early) | **4.59 MIPS** (**2,013×** vs broken, **7–9.7×** vs P2) | **8.50 MIPS** |
| Wall to `pmap_startup` + `zone_init` | Never (stalled @ 78 B) | 1,762.8 s | **132 s** (**13.4×** faster than P2) | **72 s** (**24.5×** faster than P2) |
| `pmap_startup()` kernel time | N/A | 264.18 s (`264,182,519 µs`) | **0.502 s** (`502,220 µs`, **526×** faster) | 1.224 s (`1,224,207 µs`) |
| Code cache hit rate | Thrashing (`346` flushes in 8 s) | N/A | **99.95%** (`4` epoch flushes, `281` recompiles) | **99.96%** (`3` epoch flushes, `0` recompiles) |
| SoftTLB hit rate / PTW walks | N/A | 48.3M PTW walks | **98.94%** / **188,783** (**256×** fewer PTWs) | 0% / 415,828 |
| Engine traps | 0 | 0 | **0** | **0** |

---

## 2. Diagnostic Instrumentation Implemented (R1–R4)

Satisfies all four diagnostic requirements from `t236` and `/data2/xlt-work/t232/diag-requirements.md` in both `xlt run` and QEMU `-M xlt -accel xlt` (stderr only, never touching stdout/serial):

- **R1 — Periodic & Final `XLTCACHE`**: `XLT_CACHE_STATS=1` + `XLT_STATS_INTERVAL=<seconds>` (float, e.g. `0.5` or `10`; optional `XLT_STATS_FILE=<path>`, default `stderr`) emits:
  `XLTCACHE t=<s.ms> pc=<hex> lookups= l1_hits= l2_hits= misses= recompiles= promotes= epoch_flushes= live= reclaimed= translate_ns= opt_jit_ns= softtlb_hits= softtlb_misses= fills= flushes= ptw= p2_steps= sync_faults=`
- **R2 — Signal-Driven Halt + Dump (`rc 70`)**: `LibXlt::run()` installs an RAII `SIGUSR1`/`SIGTERM` handler (`SignalHaltGuard`, unblocking both on the guest thread) and exports `xlt_request_halt()` in `libxlt_c.h`/`libxlt_c.cpp`. Checked at top of both JIT and P2 loops; prints final `XLTCACHE`, flushes `stderr`, exits with `kDiagHaltExitCode = 70`.
- **R3 — `XLT_STOP_PC` in CLI & Accel**: Checked before `XLT_P2_AFTER_PC` (`XLT_STOP_PC` wins) in P3 JIT, legacy JIT, and `P2Engine::run()`. Verified `XLT_STOP_PC=0x13280` halts in `4.25 s` with `rc=70` and full `XLTCACHE`.
- **R4 — First-N Dispatch Debug (`XLT_JIT_DEBUG_MISS=N`)**: Prints `XLTDBG #<n> va= pa= mmu_mode= code_epoch= level=l1hit|l2hit|miss compile_ns= block_insns= slot_idx= [evicted_key=...]` for the first `N` dispatches.

---

## 3. Root-Cause Evidence (Stage 1 Baseline Diagnosis Before Fix)

### 3.1 Disassembly of `efi64.fd` at Hot Heartbeat PCs (`0x11dfc`, `0x13280`)

```asm
0x00011df0: mov  x0, x19
0x00011df4: add  x19, x19, x21
0x00011df8: bl   #0x13280        ; ArmInvalidateInstructionCacheEntryToPoU
0x00011dfc: b    #0x11dc4

0x00013280: ic   ivau, x0        ; <-- triggered global code_epoch++ + emitExit!
0x00013284: ret
```

### 3.2 Stage 1 `XLTCACHE` Measurements (Unfixed `822fb55` Logic on 7G, 15 s + `kill -USR1`)

| Time | PC | Lookups | Misses | Recompiles | `epoch_flushes` | Reclaimed | `opt_jit_ns` | Notes |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 2.00 s | `0x11e5c` | 54,308 | 263 | 0 | 1 | 7 | 1.86 s | Early SEC/PEI |
| 4.01 s | `0x12168` | 116,791 | 577 | 0 | 1 | 7 | 3.71 s | Just before `0x13280` |
| 6.01 s | `0x150d0` | 119,705 | 1,245 | **568** | **140** | **1,102** | 5.50 s | `IC IVAU` storm starts! |
| 8.02 s | `0x47ff4024` | 224,184 | 2,038 | **1,209** | **346** | **2,142** | 7.29 s | 206 global wipes in 2 s |
| 12.44 s | `0x47ff1dd4` | 233,473 | 2,211 | 1,293 | 346 | 2,142 | 11.56 s | 14 `O2` promotes = **2.11 s** (**151 ms/block**) |
| 14.96 s | `0x47ff19d4` | 321,024 | 2,215 | 1,293 | 346 | 2,142 | **14.01 s** | `rc=70` via `SIGUSR1`; 93.7% in `opt_jit` |

- `XLT_JIT_DEBUG_MISS=32` ruled out hypotheses (a) MMU-off `pa` instability and (d) cross-page 1-insn splitting: `va == pa` stayed stable, and L1 hit cleanly until `IC IVAU` churned `code_epoch`.
- After `t=17 s`, EDK2 entered the multi-MB `InvalidateInstructionCacheRange` loop at `0x13280` and `0x47720018`, flushing and recompiling all 3 loop blocks every 64 bytes (~4 insns / 1.8 ms = **2.2 kIPS**; with `XLT_OPT=1`, ~4 insns / 5 ms = **0.79 kIPS**).

### 3.3 Root Cause of Post-Fix BDS Stall (`0x1ffaa2604`)

With `IC IVAU` fixed, EDK2 reached BDS (`136 B` serial) in ~45–55 s and stalled in `WFI` (`0x1ffaa2604`). `XLT_IRQ_LIFE=1` + `P2TIMER` logging revealed:

```text
P2IRQLIFE seq=1 event=deliver id=27 ... line=1
P2IRQLIFE seq=1 event=iar     id=27 ... active=1  (gic_line_armed[27] = 0)
P2IRQLIFE seq=1 event=eoi     id=27 ... active=0 line=1
P2TIMER   #7    cntv_cval=... diff=+161024 (2.5 ms) ...
```

When a JIT cold compile took >10 ms between `MRS CNTVCT` and `MSR CNTV_CVAL_EL0`, the new deadline was already `<= now` (`diff <= 0`). `timer_rearm()` called `timer_update()` → `gic_set_line(27, true)` while `gic_line[27]` was already `1`, failing the `0 → 1` edge check and leaving `gic_line_armed[27] == 0` forever.

---

## 4. Fixes Implemented

Patch artifact: `/data2/xlt-work/t236/t236-p33-fix.patch` (**1,131 lines**, 10 files `+699 / -20`, sha256 `9324eb98cc58344f63bba049eac19a56c0d2cbdb82173ef36890c4ebd4079b85`, `git apply --check` clean on both `26c42c3` and `822fb55`).

1. **Selective Per-Page `IC IVAU, Xt` Invalidation (`p2.h/cpp`, `lift.h/cpp`, `libxlt.h/cpp`, `jit.cpp`)**:
   - Track compiled 4 KiB VA and PA pages in `P2Engine` via a 4096-bit Bloom filter + exact `unordered_set<uint64_t>` (`p2_register_compiled_page` called during `translate_region`).
   - Lift `IC IVAU, Xt` (`(raw & 0xffffffe0) == 0xd50b7520`) as a call to `xlt_ic_ivau(va)` with a conditional exit (`ic.exit` / `ic.cont`).
   - When neither `va_page` nor its translated `pa_page` holds compiled code (99.99% of EDK2/XNU loader flushes): returns `0`, zero `code_epoch++`, zero cache flush, **stays inline in JIT**.
   - When a compiled VA or PA-alias page IS targeted (reused pool page or true SMC): removes that page from the presence sets, pushes `(va_page, pa_page)` to `pending_invalid_pages`, exits region, and `LibXlt::run()` evicts **only** matching L1/L2 entries (falling back to a global `code_epoch++` + ORC reclaim only after 4,096 orphaned evictions).
   - `IC IALLU` / `IC IALLUIS` still bumps `code_epoch++` when compiled pages are present, preserving full SMC + ORC reclamation semantics.
   - `p2.cpp:4161`: only `Opcode::kTlbi` calls `invalidate_tlb()` (not `kDc`/`kIc`).
2. **Fast Targeted Hot-Tier JIT Pipeline (`jit.cpp`)**:
   - Replaced default P3 hot-tier `OptimizationLevel::O2` + `CodeGenOptLevel::Default` (~150 ms/block on SoftTLB CFGs) with a targeted scalar `FunctionPassManager` (`PromotePass`, `EarlyCSEPass(false)`, `InstCombinePass`, `SimplifyCFGPass`, `ADCEPass`) + `CodeGenOptLevel::Less` (~19 ms/block, **~8× faster compile**; explicit `XLT_OPT=0/1/2/3` and legacy flat-JIT behavior unchanged).
3. **Timer Rearm Past-Deadline Fix (`p2.cpp`)**:
   - `timer_rearm(unsigned intid)` resets `gic_line[intid] = 0; gic_line_armed[intid] = 0;` before `timer_update()` so explicitly reprogramming `CNTV_*`/`CNTP_*` with an already-elapsed deadline always triggers a fresh `0 → 1` assertion.
4. **Diagnostics R1–R4 + Heartbeat Hit Accounting (`libxlt.h/cpp`, `libxlt_c.h/cpp`, `p2.cpp`)**:
   - Implemented `XLTCACHE`, `XLT_STATS_INTERVAL`, `XLT_STATS_FILE`, `SIGUSR1`/`SIGTERM` + `xlt_request_halt()`, `XLT_STOP_PC`, and `XLT_JIT_DEBUG_MISS`, plus moved `sampling_jit(pc, insns)` to fire on every dispatch.

---

## 5. Verification Results

All builds and tests run in isolated worktree `/data2/xlt-work/t236` (shared repo `/home/lshan/iosvm&o` untouched):

| Verification | Command / Config | Result | Details |
| --- | --- | --- | --- |
| Clean `xlt` build | `make -C xlt clean && make -C xlt -j16` | **PASS** | 0 `xlt/src` warnings; `xlt/build/xlt` sha256 `faa65033…` |
| Unit + engine tests (default) | `make -C xlt test` (`XLT_JIT_MMU=1`) | **29/29 PASS** (24.75 s) | `jit_mmu_test` **140/140** (+16 new checks: `IC IVAU` uncompiled loop 0 flushes/recompiles, VA + PA-alias SMC, past-deadline timer rearm, `XLT_STOP_PC` rc 70) |
| Unit + engine tests (opt-out) | `XLT_JIT_MMU=0 bash xlt/tests/run_tests.sh` | **29/29 PASS** (23.85 s) | `jit_mmu_test` **140/140** |
| Microbench 64 KiB MMU | `jit_mmu_test` (`P3.3-stlb-fast` / `+stats`) | **No regression** | **293.8–316.3 MIPS** (`99.997%` SoftTLB hit, `compile=36.5–37.6 ms` down from 48 ms, `tiers=2`) |
| Microbench 4 MiB WS | `jit_mmu_test` (`ws-4MiB`) | **No regression** | **163.0 MIPS** (`99.50%` SoftTLB hit, `ptw_walks=1,026` vs `102,425` = **99.8× drop**) |
| `bench.a64.elf` (MMU-off) | `XLT_CACHE_STATS=1 ./xlt/build/xlt run ...` | **Improved** | **3.68 s** wall (`opt+jit=791 ms`, improved from `4.01–4.09 s` / `1,193 ms`), `100.00%` hit, `0` recompiles, `17` tiers |
| QEMU P2 suite (dual-mode) | `p2/run.sh --engine xlt` (`=1` and `=0`) | **5/5 PASS** (both) | 259 / 19 / 419 / 316 / 26 B byte-identical to TCG |
| QEMU P1 suite | `p1/run.sh` | **PASS** | `fixture1`, `fixture2`, `qemu-smoke` + 4 negative checks |
| `mmu16k` & `atpar` 6-path | TCG / CLI(`=1`,`=0`,`P2`) / QEMU(`=1`,`=0`) | **1/6 unique sha** (both) | `mmu16k` 470 B `3e5b9b54…`; `atpar` 832 B `5fe2f402…` |
| Diagnostics R1–R4 on 7G | `XLTCACHE` + `kill -USR1` + `XLT_STOP_PC=0x13280` + `DEBUG_MISS=32` | **PASS** | Periodic lines emitted; `SIGUSR1` & `STOP_PC=0x13280` exit `rc=70` with final stats; `XLTDBG` prints keys |
| 7G default JIT end-to-end | Default config + `vars-base.fd` | **4.59 MIPS / 132 s** | Reaches `jumping to f745d4a8`, `Darwin Kernel Version 22.5.0`, `pmap_startup()` (`502,220 µs`), `vm_page_bootstrap` (`110393 free / 159943 wired`), `zone_init`; 0 engine traps |

---

## 6. Follow-Up Findings for Next Stage

1. **XNU Post-`zone_init` Kernel Assertion (First-Ever JIT Kernel Execution)**:
   - Both default JIT (`132 s`) and `XLT_SOFTTLB=0 XLT_HOT_THRESHOLD=0` (`72 s`) pass `pmap_startup()`, `vm_page_bootstrap`, and all 12 `zone_init` ranges with 0 engine traps, then hit `panic(cpu 0 caller 0xfffffff007aed1c0): vm_kern.c:1259 Assertion failed: pe_result == KERN_SUCCESS`.
   - Because it reproduces identically with `XLT_SOFTTLB=0` and `XLT_HOT_THRESHOLD=0`, it is independent of Inline SoftTLB and hot tiering, pointing to a semantic parity difference between `lift.cpp` and `p2.cpp` in the kernel `pmap_enter_options` path (worth a dedicated follow-up task after `t232` re-run).
2. **Remaining Compile-Time Headroom (`opt_jit_ns`)**:
   - In the 134 s default run, `opt_jit_ns` accounted for `109.7 s` (`11,899` cold + `2,208` hot blocks), whereas `XLT_SOFTTLB=0 XLT_HOT_THRESHOLD=0` spent only `27.4 s` in `opt_jit_ns` and reached `zone_init` in **72 s** (`8.50 MIPS`). Making Inline SoftTLB hot-tier-only (or adding a low-threshold interpreter-first Tier 0 for 1-shot UEFI init blocks) can cut 7G boot wall time further to ~35–45 s in P3.4.

## 7. Artifacts

- Isolated worktree: `/data2/xlt-work/t236` (base `26c42c3`)
- Clean cumulative fix patch: `/data2/xlt-work/t236/t236-p33-fix.patch` (1,131 lines, 10 files `+699/-20`, sha256 `9324eb98cc58344f63bba049eac19a56c0d2cbdb82173ef36890c4ebd4079b85`)
- Shared repository `/home/lshan/iosvm&o`: tracked files completely untouched.
