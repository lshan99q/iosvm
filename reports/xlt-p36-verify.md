# P3.6 persistent code cache — independent verification (t274)

- Date: 2026-12-08
- Base: `2ea6fa6` (feat/xlt-translator), clean `git archive` snapshot at `/data2/xlt-work/t274/verify` (836 files)
- Patch series (applied with `git am`, zero fuzz): `779ca2bd…` → `aafa0bca…` → `468b522a…`; aggregate `p36-all.patch` `7222551d37d651a6d394af0ec55756cbb2e28fd8cb2a77b5ed7aadce2146253c`
- Snapshot commits: `8edbf17` `6105e8e` `6710d71`
- Verdict: **PASS** (independent verification; recommend merge with the two notes in §6)

## 1. Build and tests

| Item | Result |
|---|---|
| `make -C xlt` | rc 0, xlt sha256 `3c51b22057d5b12448f5e97c07a82257a860dc7b05418aee5731bf4f0154a146` |
| warnings | 187 total, **all from LLVM 18 headers** (`/usr/lib/llvm-18/include`); 0 from `xlt/src` |
| tests default (JIT-MMU=1) | 32/32 PASS |
| tests `XLT_JIT_MMU=0` | 32/32 PASS |
| tests `XLT_CACHE=off` | 32/32 PASS |
| QEMU `-M xlt` (build-xlt.sh) | 1971/1971; `qemu-system-aarch64` 117,640,240 B sha256 `cce49c4a58ff2ec3…` |
| P1 parity (`xlt/qemu/p1/run.sh`) | PASS — qemu-smoke TCG/xlt identical twice, 4 failure-path checks ok |
| P2 parity (`xlt/qemu/p2/run.sh`) | PASS — p2-mmu 259 B, semihost 19 B, exc 419 B, irq 316 B, exc-off 26 B all TCG/xlt identical |

## 2. bench.a64.elf cold/warm (cache dir `/data3/xlt-cache-t274`)
| Run | wall | opt_jit | disk_hits | disk_writes | promotes | sink |
|---|---|---|---|---|---|---|
| cold | 2.31 s | 456.7 ms | 0 | 37 | 12 | `0x0000006a1365d0c6` |
| warm-1 | 2.20 s | 6.48 ms | 25 | 0 | 0 | `0x0000006a1365d0c6` |
| warm-2 | 2.23 s | 7.55 ms | 25 | 0 | 0 | `0x0000006a1365d0c6` |

All five workload checksums are identical across the three runs (`alu64 0x067a3bf250fa984e`, `memcpy 0x13fbe40bf4180000`, `hash/sink 0x0000006a1365d0c6`, `ptrchase 0x000003d094fd9544`, `indcall 0xc2a86d1e196c073f`); only the per-workload `cycles=` counters (host-time dependent) differ. insns/checksums unchanged; only compile time moves — consistent with the p36 claim.

## 3. 7G runs (fresh vars each, `vars-base.fd`, ESP `/data2/xlt-work/t133/esp`, payload @ `0xF0000000`, 2700 s outer limit / 600 s harness timeout)

| Run | engine | rc | wall | serial | sha256 | markers (loader/jump/darwin/pages/mac) | stop |
|---|---|---|---|---|---|---|---|
| cold | p36 | 143 (harness timeout) | 600.2 s | 10,241 B | `2a615873…` | 34.9 / 37.5 / 41.9 / 43.6 / 71.6 s | launchd attempt + swap fail + memory-pressure loop; NO `vm_kern.c:1259` |
| baseline | 2ea6fa6 | 143 | 600.3 s | 10,241 B | `22b4f741…` | 33.1 / 34.2 / 37.5 / 39.2 / 68.6 s | same |
| warm-1 (extra) | p36 | 143 | 600.3 s | 10,240 B | `cfd758e5…` | 15.3 / 15.6 / 16.7 / 17.6 / 28.6 s | same; cache run, slightly contended by a lingering baseline process (see §6) |
| warm-2 | p36 | 143 | 600.2 s | 10,240 B | `06969625…` | 14.3 / 14.5 / 15.7 / 16.5 / 27.5 s | same; disk_hits 8,281, opt_jit 2.41 s |
| warm-3 | p36 | 143 | 598.3 s | 10,240 B | `386e5f2c…` | 14.0 / 14.3 / 15.4 / 16.2 / 27.5 s | same; disk_hits 8,292, opt_jit 2.37 s |

Notes: (a) all four p36 runs and the baseline end in the same state (launchd attempt + swap-file failure + `memory: free` pressure loop with `== END OF LOG ==`); none hits `vm_kern.c:1259`. (b) Serial sha256 values differ between runs even with identical behaviour because XNU randomizes the kernel slide per boot (KASLR; the `ipc_kernel_map`/`compressor` VM ranges printed in the boot banner differ) and because kernel timestamps are embedded; cold-vs-baseline normalized diffs are limited to those values. (c) warm-2/warm-3 serials are 10,240 B at the moment the harness killed QEMU; the `== END OF LOG ==` line appears only when QEMU is allowed to shut down itself (cold/baseline), which is a harness artifact, not a guest difference. (d) warm-1 ran while a previous baseline QEMU was still spinning in the pressure loop; its marker times are slightly inflated and it is kept as an extra data point.

## 4. code5 §5 anomaly (cold 7G not panicking at vm_kern.c:1259)

- Reproduced on the clean tree: cold p36 goes past `pmap_startup`, prints BSD root/launchd/swap failure and enters the memory-pressure loop; it does **not** hit `vm_kern.c:1259`.
- The **unpatched 2ea6fa6 baseline with the identical recipe does exactly the same thing** (same markers, same launchd attempt, same pressure loop, same 600 s harness timeout). Therefore this is **not a p36 behavior change**; the panic-vs-launchd difference between code5's cold run and its own reference is a recipe/flakiness difference (KASLR slide, vars image, or prior engine generation), not a p36 effect.
- Cold-vs-warm guest behavior is identical in markers and stop point; warm differs only in compile time (opt_jit 73.7 s → 2.2 s).

## 5. Cache/compile statistics

- cold: opt_jit 73.673 s, lookups 58,003,002, disk_hits 0, **disk_writes 9,648**, promotes 1,346, live 5,757, chain_misses 51,445,311, chain_gen 256,641, sync_faults 85,134; cache dir 76 MB.
- warm-1: opt_jit 2.224 s, disk_hits 8,228, disk_writes 9, promotes 3.
- warm-2: opt_jit 2.408 s, disk_hits 8,281, disk_writes 12, promotes 1.
- warm-3: opt_jit 2.369 s, disk_hits 8,292, disk_writes 9, promotes 1; cache dir 78 MB after three warm boots (no growth beyond a few extra records).

## 6. Notes / recommendations

- **Merge: yes.** Functional behavior (guest markers/stop) is unchanged vs the unpatched baseline; warm boot compile collapses from ~70 s to ~2 s; bench cold/warm compile 456.7 ms → 6.5 ms; tests and P1/P2 unaffected.
- The §5 anomaly should be tracked as a **pre-existing 2ea6fa6/7G-recipe characteristic**, not a p36 blocker; if the next gate requires the `vm_kern.c:1259` panic, the recipe/target needs alignment rather than a p36 fix.
- Cache has **no LRU/compaction**; single-image 7G cache is 76 MB, grows linearly with images (`XLT_CACHE_MAX_MB` stops writes only). Consider LRU before multi-image use (not a blocker for this merge).
- `-disable-lsr` is a global cl option (affects hot+cold); acceptable now, note for future per-tier tuning.

## 7. Evidence / artifacts

- Source snapshot: `/data2/xlt-work/t274/verify` (patched tree: commits `8edbf17`, `6105e8e`, `6710d71`); unpatched baseline tree `/data2/xlt-work/t274/base` (xlt sha `0806aa34…`).
- Patched QEMU: `/data3/xlt-work/t274/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64` (sha `cce49c4a58ff2ec3…`); baseline QEMU `/data3/xlt-work/t274/qemu-base/...` (sha `f3c1bf55047a6d2f…`).
- Runs/logs: `/data3/xlt-logs/t274/` (`run-cold-1`, `run-base-1`, `run-warm-{1,2,3}`, `xlt-stderr-*.log`, `attempts-*.tsv`, `bench-*-serial.log`); cache `/data3/xlt-cache-t274` (bench, 0.3 MB) and `/data3/xlt-cache-7g-t274` (7G, 78 MB).
- Gates in the working tree: `provenance-check.py` clean (836 tracked files); `check-links.py` 57 problems over 433 refs = unchanged main/branch baseline; this report untracked (no commit made — verification only, per task).
- Host caveat: 7G runs are sensitive to sibling QEMU activity; one earlier baseline QEMU lingered in the pressure loop during warm-1 (killed by explicit PID afterwards), so warm-2/warm-3 are the uncontended warm samples.
