# P3.1 + P3.2 cumulative patch (p32.patch) — independent verification

Task: t227. Status: **PASS**.

Every check below was done on a clean `git archive` snapshot of `571c6a2` with
`p32.patch` applied; the shared worktree was not used for building or running.
The patch itself was not modified during verification.

## 1. Patch identity and application

| Item | Value |
|---|---|
| Patch | `/data2/xlt-work/p31/p32.patch` |
| sha256 | `e78750e7df4254fa12255cdf12b88ae54f458a45018adb5dffe928153fb864de` |
| Size | 2,713 lines |
| Base | `571c6a2ddac9c147f70c9a24ddc724a47929a056` (`fix(xlt): handle SIMD scalar add/sub and lane FMOV`) |
| Files | 10: `xlt/src/{engine.cpp,jit.cpp,jit.h,libxlt.cpp,libxlt.h,lift.cpp,lift.h,p2.cpp,p2.h}`, `xlt/tests/jit_mmu_test.cpp` |
| Diff | 9 tracked files +1,145/−48, plus new `jit_mmu_test.cpp` 1,011 lines → 10 files +2,156/−48 |
| `git apply --check` on 571c6a2 | rc 0, no fuzz/reject |
| `git apply --check` on 8236bab | rc 0, no fuzz/reject (temp tree `/data2/xlt-work/t227/check8236`) |

The patch contains no absolute paths, no debug-only hooks, and only the
functional env vars `XLT_CACHE_STATS` (status output), `XLT_P2_FAULT`,
`XLT_P2_FORCE`, `XLT_JIT_MMU` and legacy `XLT_MMU_JIT`.

## 2. Build identity

Snapshot `/data2/xlt-work/t227/verify` (809 files, local git-init base commit).

| Artifact | Value |
|---|---|
| xlt | 12,340,976 B, sha256 `fbdb3277bde8e32e3179b25c89232e55e953741a79be3b202cca83f2815e23e0` |
| libxlt.o | `c1817cc40e33ea8028f744c6bce518f1ee70eb973ca0d229fb335895a98e9940` |
| Build | `make -C xlt -j16` 17.67 s, 159 warnings all from LLVM headers, 0 from xlt sources |
| QEMU | 113,941,312 B, sha256 `5ad509e4cc3c3d957bd0ae0c8725fbcbe03bc3a3c0d7c3b6f3b95e374bf23635` |
| QEMU build | pristine 8.2.2 + repo patches, 1,971/1,971 targets, dtc + keycodemapdb vendored (no network) |

Identity note: the code3 report lists xlt `0c43ff4b…` and QEMU `110e4059…`.
Those are not comparable with ours because `-g` embeds `DW_AT_comp_dir`; our
build ran in `/data2/xlt-work/t227/verify/xlt` (verified with
`readelf --debug-dump=info`). Functional behaviour is verified below, not
binary equality across build directories.

## 3. Tests — default ON vs forced OFF

| Mode | Result |
|---|---|
| default (`XLT_JIT_MMU` unset → 1) | `make test` PASS, 29/29 binaries; `jit_mmu_test: 85 checks passed` |
| `XLT_JIT_MMU=0` | `make test` PASS, 29/29 binaries; `jit_mmu_test: 85 checks passed` |

`jit_mmu_test` was also run directly: `85 checks passed`, microbench
`lookups=8008 l1=3998 l2=3998 misses=12 recompiles=0 hit_rate=99.85% live_mods=12`.
The default is confirmed in `xlt/src/p2.cpp:2119-2124`: `XLT_JIT_MMU` unset or
any value other than `0` enables JIT MMU; `0` forces flat; legacy
`XLT_MMU_JIT` is still honoured as a no-op compatibility alias.

The code3 report says 27/27 tests; the base `571c6a2` has 28 test binaries
(fpscalar2 was added at t223) and the patch adds `jit_mmu_test`, so 29/29 is
the correct count on this base. Non-functional doc inaccuracy.

## 4. Six-path parity (mmu16k, atpar)

Paths: TCG, xlt CLI default, xlt CLI `XLT_JIT_MMU=0`, xlt CLI
`XLT_P2_FORCE=1`, QEMU `-M xlt` default, QEMU `-M xlt XLT_JIT_MMU=0`.
CLI appends a trailing `xlt: wall=…` status line after guest exit, so the
comparison uses the TCG-sized guest prefix (470 B mmu16k, 832 B atpar).

| Fixture | TCG | CLI def | CLI off | CLI force | QEMU def | QEMU off |
|---|---|---|---|---|---|---|
| mmu16k | `3e5b9b540138eb89…` | same | same | same | same | same |
| atpar | `5fe2f402afad1e5e…` | same | same | same | same | same |

Raw logs: `/data3/xlt-logs/t227/fx/{mmu16k,atpar}-{tcg,cli-def,cli-off,cli-p2,mx-def,mx-off}.txt`.

`xlt/qemu/p2/run.sh` also PASSes both modes:
`P2.1 MMU/fault/ERET + semihosting, P2.2 exceptions and P2.3 GICv3/timer IRQ parity + pre-MMU SVC funnel`.

## 5. Code Cache spot checks

| Check | Evidence |
|---|---|
| Cross-page fetch / literal / branch | `jit_mmu_test test_cross_page`: non-contiguous PA mapping, cross-page literal, unmapped-literal abort and cross-page conditional branch all asserted; `85 checks passed` |
| SMC 12 rounds reclamation | `test_smc_reclaim`: `x12 == 78` (1+…+12), `epoch_flushes >= 12`, `modules_reclaimed >= 12`, `live_modules <= 16`, `recompiles >= 11` |
| AF=0 Access Flag Fault | `test_page_attribute_changes`: RO→RW DFSC `0x0f`; PXN I-Abort IFSC `0x0f`; AF=0 I-Abort IFSC `0x0b` and data abort DFSC `0x0b`; each repaired and re-executed |
| L1 conflict microbench | direct run: 8,008 lookups, 3,998 L1 + 3,998 L2, 12 misses, 0 recompiles, 99.85%, live 12 |
| bench.a64 16.08M lookups | `XLT_CACHE_STATS=1 xlt run bench.a64.elf`: `lookups=16079255 l1=16079230 l2=0 misses=25 recompiles=0 hit_rate=100.00% page_splits=0 live_mods=25` |
| mmu16k split stats | `lookups=32 misses=32 page_splits=2 sync_faults=1 live_mods=32` (single-page splitting exercised) |
| atpar stats | `lookups=65 l1=24 misses=41 p2_steps=13 hit_rate=36.92%` |
| Cold compile tiers (mmu16k) | O0 0.674–0.685 s, O1 1.257–1.313 s, O2 1.292–1.370 s (3 runs each), so O0 is fastest and O1 ≈ O2 |

## 6. Residual findings (none blocking)

1. Low — code3 report says "27/27 tests"; on `571c6a2` the suite is 29/29
   (28 base + `jit_mmu_test`). Documentation only.
2. Low — binary sha values in the code3 report differ from ours because
   `DW_AT_comp_dir` bakes the build path into `-g` binaries. Behaviour is
   identical; report should not use cross-directory binary hashes as identity.
3. Info — CLI appends a `xlt: wall=…` status line after the guest output, so
   parity work must compare the guest prefix, not the whole capture.

## 7. Limitations

- No 7G boot was run (out of scope for t227).
- QEMU build used vendored `dtc`/`keycodemapdb`; documented above.
- Compile-tier timings are single-host spot checks under shared load.

## Verdict

**PASS** — the cumulative P3.1+P3.2 patch applies cleanly to `571c6a2` and
`8236bab`, builds warning-clean from xlt sources, keeps default-on and forced-off
behaviour green (29/29, `jit_mmu_test` 85/85), preserves six-path parity for
mmu16k and atpar, and its Code Cache correctness claims reproduce (cross-page,
SMC reclamation, AF=0 fault encoding, L1 hit rate, 16.08M-lookup bench).
