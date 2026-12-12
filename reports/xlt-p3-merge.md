# XLT P3 (P3.1 + P3.2 + P3.3) Merge & Verification Report (`t231`)

## 1. Merge Summary

- **Branch**: `feat/xlt-translator`
- **Base commit**: `571c6a2ddac9c147f70c9a24ddc724a47929a056` (`fix(xlt): handle SIMD scalar add/sub and lane FMOV`)
- **Merged commit**: `822fb5578e0589f34a21f2ad466e775a026fa573`
- **Subject**: `feat(xlt): add the P3 JIT-MMU, code cache and SoftTLB fast path`
- **Author / Committer**: `lshan99q <lshan99q@users.noreply.github.com>`
- **Remote push**: `571c6a2..822fb55 feat/xlt-translator -> feat/xlt-translator` (`git ls-remote origin refs/heads/feat/xlt-translator` matches `822fb5578e0589f34a21f2ad466e775a026fa573`)
- **Source patch**: `/data2/xlt-work/p31/p33.patch` (3,904 lines, sha256 `0531604077f12c8f18867964eb974c369682089edac965f74ae0355392881485`, `git apply --check` clean, exact `+/-` line match)
- **Diffstat**: 10 files changed, `+3120 / -145`:
  - `xlt/src/engine.cpp` (`+34`)
  - `xlt/src/jit.cpp` (`+320` net diff lines)
  - `xlt/src/jit.h` (`+11`)
  - `xlt/src/libxlt.cpp` (`+419`)
  - `xlt/src/libxlt.h` (`+32`)
  - `xlt/src/lift.cpp` (`+430`)
  - `xlt/src/lift.h` (`+26`)
  - `xlt/src/p2.cpp` (`+539`)
  - `xlt/src/p2.h` (`+75`)
  - `xlt/tests/jit_mmu_test.cpp` (`+1379`, new)

### Included Capabilities (Cumulative P3.1–P3.3)

1. **P3.1 (JIT-MMU Safety Net + `DC ZVA`)**: Unified `PendingFault` + `kStepInP2` single-step fallback channel (preserving full `CpuRegs`/SP/NZCV into `P2Engine::take_exception()`), `AT`/`ERET`/`WFI`/`WFE`/unlisted-insn `kStepInP2` handoff, `DC ZVA` implementation, intra-page backward-edge IRQ budget (`16384`), and decoupling `gic_active` from forcing P2.
2. **P3.2 (Per-Page Block Splitting + Keyed Code Cache)**: 4 KiB page-boundary region splitting, 2-level keyed code cache `(va, pa, mmu_mode, code_epoch)`, LLVM ORC `ResourceTracker` per-epoch reclamation, `AF==0` Access Flag Fault (`0x08 + level`) fix, and `XLT_JIT_MMU=1` enabled by default (`XLT_JIT_MMU=0` opt-out preserved).
3. **P3.3 (Inline SoftTLB + PA Exclusive Monitor + Cold/Hot Tiering)**: 3-table 2,048-entry inline SoftTLB (`read`/`write`/`fetch`, O(1) `tlb_epoch++` flush, branchless cross-page fold, `xlt_excl_active == 0` folded into store fast path), PA-keyed exclusive monitor across JIT and P2, and dual-`LLJIT` cold/hot tiering (`CodeGenOptLevel::None` FastISel + `Promote/EarlyCSE/DCE/SimplifyCFG` cold tier, promoting to `O2` hot tier at `64` region entries).

---

## 2. Build & Binary Artifacts

Commands run in `/home/lshan/iosvm&o` on `571c6a2 + p33.patch`:

```bash
git apply --check /data2/xlt-work/p31/p33.patch && git apply /data2/xlt-work/p31/p33.patch
make -C xlt clean && /usr/bin/time -p make -C xlt -j16
rm -rf xlt/build/qemu /home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64
/usr/bin/time -p bash xlt/qemu/build-xlt.sh
```

| Artifact | Size | Build Wall | Compiler Warnings (`xlt/src/`) | SHA-256 |
| --- | ---: | ---: | ---: | --- |
| `xlt/build/xlt` | — | 18.67 s | 0 | `f38036f80633f9aaec5402083fe26b9950df21dbaa6c771132d94d7966f2b8c4` |
| `xlt/build/qemu/libxlt.a` | 21,445,838 B | (incl. in QEMU) | 0 | `9c5ad411ec20e320a5536ced7dee685027672154c41c2391ea92999e630146de` |
| `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64` | 114,412,056 B | 73.68 s | 0 (1 upstream `xltm.c` shadow) | `7ac1e48279cdcdf01c89b739f1f4df19d92f882df71950f9886b3d560f19241b` |
| `xlt/build/bench/bench.a64.elf` | 69,224 B | — | — | `d28c71ecd46ccd5ed9b0a24ddccdf407044900dc45d1618f52afd5e3fd643113` |

---

## 3. Verification Matrix

### 3.1 Unit & Engine Tests (Default vs Opt-Out)

| Suite | Mode | Command | Result | Wall |
| --- | --- | --- | --- | ---: |
| `make -C xlt test` | Default (`XLT_JIT_MMU=1`) | `make -C xlt test` | **PASS 29/29** (`decode_test` 1498/1498, `exclusive_test` 36/36, `jit_mmu_test` **124/124**, `p2_idregs_test` 69/69, `p2_irq_test` 79/79, all 24 engine tests incl. `fpscalar2_engine_test`) | 30.19 s |
| `run_tests.sh` | Opt-out (`XLT_JIT_MMU=0`) | `XLT_JIT_MMU=0 bash xlt/tests/run_tests.sh` | **PASS 29/29** (`jit_mmu_test` **124/124**) | 23.84 s |
| `pan_engine_test` & `atpar_engine_test` | Rebuilt QEMU `-M xlt` | `bash xlt/tests/pan_engine_test && bash xlt/tests/atpar_engine_test` | **PASS** (both P2 + `-M xlt`) | < 2 s |

`jit_mmu_test` embedded MMU microbench measurements on shared tree:

- **L1/L2 conflict cache microbench**: `lookups=8008 l1=3998 l2=3998 misses=12 recompiles=0 hit_rate=99.85% live_mods=16`
- **64 KiB MMU bench** (600,000 accesses):
  - `P2-interp`: `wall=2339.4 ms`, `mips=0.9`, `ptw_walks=18`
  - `P3.2-slowpath`: `wall=70.9 ms` (`compile=38.6 ms`, `exec=32.3 ms`), `mips=68.1`, `stlb_misses=600000`
  - `P3.3-stlb+stats`: `wall=55.1 ms` (`compile=48.1 ms`, `exec=7.1 ms`), `mips=310.9`, `stlb_hits=599984`, `stlb_misses=16` (`99.997%`)
  - `P3.3-stlb-fast`: `wall=55.7 ms` (`compile=48.9 ms`, `exec=6.8 ms`), `mips=324.8`, `stlb_misses=16`
- **4 MiB working-set bench** (1,024 pages > `p2.tlb[512]`):
  - `P3.2-slowpath`: `exec=17.1 ms`, `mips=53.7`, `ptw_walks=102,425`
  - `P3.3-stlb`: `exec=5.4 ms`, `mips=171.3`, `ptw_walks=1,026` (**99.8× PTW reduction**), `stlb_hits=203,776`, `stlb_misses=1,024` (`99.50%`)

### 3.2 QEMU P1 & P2 Parity Suites

Commands:

```bash
XLT_TCG_QEMU=/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
XLT_XLT_QEMU=/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
bash xlt/qemu/p2/run.sh --engine xlt

XLT_JIT_MMU=0 \
XLT_TCG_QEMU=/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
XLT_XLT_QEMU=/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
bash xlt/qemu/p2/run.sh --engine xlt

QEMU=/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
bash xlt/qemu/p1/run.sh
```

| Suite | Mode | Result | Wall |
| --- | --- | --- | ---: |
| QEMU P2 (`p2/run.sh --engine xlt`) | Default (`XLT_JIT_MMU=1`) | **5/5 PASS**: `p2-mmu` 259 B, `p2-semihost` 19 B, `p2-exc` 419 B, `p2-irq` 316 B, `p2-exc-off` 26 B | 1.79 s |
| QEMU P2 (`p2/run.sh --engine xlt`) | Opt-out (`XLT_JIT_MMU=0`) | **5/5 PASS**: identical byte counts (259 / 19 / 419 / 316 / 26 B) | 0.77 s |
| QEMU P1 (`p1/run.sh`) | Default (`XLT_JIT_MMU=1`) | **PASS**: `fixture1`, `fixture2`, `qemu-smoke` deterministic & TCG-identical + 4 negative-path checks (`rc=1`) | 1.38 s |

### 3.3 `mmu16k` & `atpar` Six-Path Byte Parity

Six execution paths compared:
1. Pristine TCG QEMU (`-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg`, `-m 512M` for `mmu16k` / `-m 256M` for `atpar`)
2. CLI `./xlt/build/xlt run` default (`XLT_JIT_MMU=1`)
3. CLI `./xlt/build/xlt run` with `XLT_JIT_MMU=0`
4. CLI `./xlt/build/xlt run` with `XLT_P2_FORCE=1`
5. Rebuilt QEMU `-M xlt -accel xlt` default (`XLT_JIT_MMU=1`)
6. Rebuilt QEMU `-M xlt -accel xlt` with `XLT_JIT_MMU=0`

| Fixture | Bytes | Unique SHAs (6 paths) | Canonical SHA-256 | CLI Default `XLT_CACHE_STATS=1` |
| --- | ---: | ---: | --- | --- |
| `mmu16k` | 470 B | **1 / 6** | `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` | `wall=247.5 ms`, `opt+jit=221.6 ms`, `regions=32`, `page_splits=2`, `sync_faults=1`, `ptw_walks=15`, `stlb_fills=6` |
| `atpar` | 832 B | **1 / 6** | `5fe2f402afad1e5e52abde0f52a7b5c45e663b24ec2b8428dfd33d4b177b3898` | `wall=102.5 ms`, `opt+jit=88.7 ms`, `regions=41`, `hit_rate=36.92%`, `p2_steps=13`, `ptw_walks=18`, `stlb_fills=1` |

*(Note: `mmu16k` maps `HIGH_BLOCK_PA = 0x48000000`, so QEMU must be invoked with `-m 512M` per `xlt/tests/fixtures/p2/mmu16k/README.md`.)*

### 3.4 Bare-Metal `bench.a64.elf` (MMU-Off)

Commands:

```bash
XLT_CACHE_STATS=1 ./xlt/build/xlt run xlt/build/bench/bench.a64.elf
XLT_JIT_MMU=0 XLT_CACHE_STATS=1 ./xlt/build/xlt run xlt/build/bench/bench.a64.elf
```

| Mode | Wall (xlt) | Real (time) | `opt+jit` | Regions | `tiers` | Cache Hit Rate | Recompiles | `sink` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Default (`XLT_JIT_MMU=1`, run 1) | 4.085 s | 4.27 s | 1,188.2 ms | 25 | 17 | 100.00% (`16,079,230 / 16,079,255`) | 0 | `0x0000006a1365d0c6` |
| Default (`XLT_JIT_MMU=1`, run 2) | 4.012 s | 4.20 s | 1,193.0 ms | 25 | 17 | 100.00% (`16,079,230 / 16,079,255`) | 0 | `0x0000006a1365d0c6` |
| Opt-out (`XLT_JIT_MMU=0`, flat JIT) | 1.219 s | 1.41 s | 251.7 ms | 11 | 0 | N/A (flat map) | 0 | `0x0000006a1365d0c6` |

All five kernel checksums (`alu64=0x067a3bf250fa984e`, `memcpy=0x13fbe40bf4180000`, `hash=0x0000006a1365d0c6`, `ptrchase=0x000003d094fd9544`, `indcall=0xc2a86d1e196c073f`) match identically across all runs; default P3.3 matches `t228` (~3.96–4.08 s, 0 recompiles, 100.00% hit rate) with zero regression. The wall gap vs `XLT_JIT_MMU=0` (4.01 s vs 1.22 s) is explained in §4.3 below.

---

## 4. Known Risks (7G / OS-Guest & Windows-Class Workloads)

1. **ORC `ResourceTracker` Reclamation Granularity (`code_epoch`)**:
   - Compiled modules are tracked per `code_epoch` and reclaimed when `IC IALLU` / `IC IVAU` / `SCTLR`/`TCR` epoch bumps trigger old-epoch cleanup.
   - **Risk**: Under long-running OS boots or workloads that compile thousands of one-shot blocks within a *single* `code_epoch` (without IC invalidation), `live_mods` grows monotonically until an epoch bump or capacity eviction; additionally, cold→hot promotion currently keeps the cold `ResourceTracker` alive until the next epoch reclamation (`bench.a64.elf` shows `regions=25, tiers=17, live_mods=42`). Track `live_mods` and `reclaimed_mods` in `t232` (`XLT_CACHE_STATS=1`).
2. **SoftTLB Whole-Table Flush on `TLBI VAE1` (`stlb_flushes` / `tlb_epoch++`)**:
   - Every `TLBI` (including single-VA `TLBI VAE1` / `TLBI VALE1` and `TTBR0` switches) performs an O(1) `tlb_epoch++`, invalidating all 2,048 entries in the 3 inline SoftTLB tables simultaneously (with `uint32_t` wrap handling).
   - **Risk**: In OS kernels (XNU 7G, Windows ARM64, Linux) that perform frequent per-page `TLBI VAE1` during VM mapping/demand-paging or frequent user/kernel `TTBR0`/ASID switches, whole-table invalidation can cause cold-TLB bursts (`stlb_misses` and `ptw_walks` spikes) across untouched kernel text/data mappings. If `t232` shows `stlb_hit_rate < 90%` or high `stlb_flushes`, follow up with selective VA-indexed slot invalidation for `TLBI VAE1` and/or ASID-tagged entries (and consider expanding `p2.tlb[512]` used for I-TLB/PTW).
3. **Cold/Hot Tiering Threshold (`kHotThreshold = 64` Region Entries) & Single-Entry Hot Loops**:
   - Promotion from FastISel cold tier to `O2` hot tier triggers on the 64th *region entry* (`exec_count == 64`), not on intra-region backward-branch iteration count.
   - **Risk (already visible in `bench.a64.elf`)**: Tight single-entry loops (e.g. `alu64`, `memcpy`, `hash`, kernel decompression/checksum/zeroing loops, or Windows/XNU spin-waits that fit inside a single 4 KiB page) execute with `exec_count == 1` and stay in FastISel cold code for their entire duration (accounting for the 4.01 s vs 1.22 s gap on `bench.a64.elf`, alongside intra-page backward-edge IRQ budget checks and `1.19 s` of `O2` promotion on 17 `indcall` regions). Conversely, if `kHotThreshold` is set too low (e.g. `<= 8`), boot-time loops that run ~10–30 times will pay `O2` LLVM compile latency unnecessarily. If `t232` shows high execution time in cold single-entry loops, promoting on backward-edge IRQ-budget exit (`kIrqBudget = 16384`) is a clean follow-up.
4. **Instruction-Fetch Translation (`p2.tlb[512]`) & Multi-Page Dispatch**:
   - Inline SoftTLB accelerates guest data loads/stores inside JIT code; instruction fetch and region lookup still consult `p2.tlb[512]` and the C++ dispatcher L1/L2 cache on every 4 KiB page crossing or indirect branch. Workloads with >512 hot code pages or heavy cross-page call density may see dispatcher/I-TLB overhead in `t232`.
5. **RAM Bounds Assumption in `P2Engine::write_phys` / `read_phys`**:
   - During 6-path verification, running `mmu16k` (which accesses `PA = 0x48000000`) with `-m 128M` caused `write_phys` to index `host->ram` using compile-time `kRamSize` rather than actual guest RAM size. QEMU invocations must size `-m` to cover the guest's physical RAM map (e.g. `-m 512M` for `mmu16k`, `-m 4G`/`7G` for OS guests); passing runtime `ram_size` into `HostCallbacks` is worth hardening in a follow-up.
