# xlt F2 fix (one-vCPU GICR_TYPER Last) — independent verification (t296)

- Date: 2026-12-09
- Verifier: `exp`. Code under test: commit `c124a0a` ("fix(xlt): encode GICR_TYPER Last in bit 4 so
  one-vCPU firmware enables PPIs") on top of `ef8bc73` in code5's local tree
  `/data3/xlt-work/t284/integ`. No repo source was modified for this verification.
- Verdict: **PASS** — F2 (deterministic `-smp 1` EDK2 stall at ≥2 GiB) is fixed on the clean snapshot;
  `-smp 2/4` show no regression; tests/P1/P2/parity are green; the 7G `-smp 1` ladder matches the
  t288 baseline level. One expectation from the task description did not reproduce (see §5, O1).

## 1. Snapshot identity

| Item | Value |
|---|---|
| Snapshot | `git clone --local /data3/xlt-work/t284/integ` → `/data2/xlt-work/t296/tree`, `git checkout c124a0a` |
| HEAD | `c124a0afe86364edbdd38dcc9159644dc6005606`, author `lshan99q`, 2026-12-09 01:29:23 +0800, worktree clean |
| Delta vs ef8bc73 | `xlt/src/p2.cpp` only, **+8/−2** lines (GICR_TYPER encoding: Last in bit 4) |
| Patch equivalence | body of `git format-patch -1 HEAD` is byte-identical to `/data3/xlt-work/t295/0001-fix-xlt-encode-GICR_TYPER-Last-in-bit-4-so-one-vCPU-.patch` (`PATCH_SAME`) |
| xlt build | `make -C xlt -j8`: `xlt/build/xlt` sha256 `df949f96389770f33d6c8e12…`; 187 warnings, all LLVM-18 headers, 0 non-LLVM |
| QEMU | pristine 8.2.2 tarball copy (`/data3/xlt-work/t296/qemu/qemu-8.2.2`, VERSION 8.2.2, 0 xlt strings in `hw/arm/virt.c`) + repo patches via `build-xlt.sh`: `qemu-system-aarch64` sha256 `9292fabdb0aa0e28ae3cbc0e…`, 117,931,000 B, 1971/1971 |

## 2. Tests

| Run | Result |
|---|---|
| `make -C xlt test` (default QEMU = shared `/home/lshan/xlt/qemu-8.2.2-xlt-build/…`) | **33/34**, only `mmio_guard_test` fails with the known pre-F1-gap text (`mmio_guard_test: FAIL — known F1 gap reproduced (rc=70, xlt: 'guest MMIO … failed')`, `xlt: guest MMIO read failed`) |
| `XLT_XLT_QEMU=<t296 QEMU> make -C xlt test` | **34/34 PASS** |
| `mmio_guard_test` directly with the t296 QEMU (from `xlt/`) | **pass — 11 cases**, xlt matches the TCG oracle |

Note: the default-QEMU failure is the stale-binary artifact (shared QEMU predates the F1 fix), not a
c124a0a regression; with the fresh QEMU built here the suite is fully green.

## 3. `-smp 1` EDK2 pflash-only (recipe: `-m {512M,1G,2G} -smp 1`, fresh `vars-base.fd`, 120 s)

| RAM | rc | serial bytes | serial sha256 | `Shell>` |
|---|---|---|---|---|
| 512M | 124 (idle timeout) | **1,354** | **`8568fa252e95d251b8396fd0…`** | 1 |
| 1G | 124 | **1,354** | **`8568fa252e95d251b8396fd0…`** | 1 |
| 2G | 124 | **1,354** | **`8568fa252e95d251b8396fd0…`** | 1 |

All three are byte-identical to the expected `1,354 B sha 8568fa25…` — the t286 136 B TianoCore
splash stall (`8fc14aa3…`) no longer reproduces at any of the three RAM sizes.

## 4. 7G `-smp 1` fresh runs (payload/ESP, `-display none`, fresh `vars-base.fd`)

Recipe per run: `XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_TRACE_LIMIT=0` + `tswrap.py`,
`-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, pflash `efi64.fd` + fresh vars, ESP
`/data2/xlt-work/t133/esp` (XNULOADER), payload @ `0xF0000000`, 300 s cap.

| Run | rc | wall | serial | sha256 | ladder |
|---|---|---|---|---|---|
| 7g-smp1-1 | 0 (guest panic exit) | **108.7 s** | **34,354 B** | `46aa0ef0cbfd4c25e2b39b84…` | `pmap_startup` (430,959 µs) → `/usr/appleinternal/sbin/launchd.development` → `/sbin/launchd` → **errno 8** → `panic … kern_exec.c:7161` → Stackshot → END OF LOG |
| 7g-smp1-2 | 0 | **109.3 s** | **34,379 B** | `7f8cfa76ac75aaa4f554002c…` | identical ladder (pmap 507,463 µs; same launchd attempts, errno 8, same panic) |

- No new stop point: 0 `Synchronous Exception`, 0 `guest MMIO`, 0 `ASSERT [` in both serial and
  engine stderr; the only panic is the t288-level kernel `kern_exec.c:7161` errno 8.
- Internal engine stats (final): 3.40 G / 3.41 G guest insns, `opt_jit_ns` 72.9 s / 73.3 s,
  `chains` 270.7 M / 272.3 M, `ptw` 2.14 M / 2.15 M — consistent with the t288 cold/warm range.

## 5. `-smp 2/4` regression checks

| Check | Result |
|---|---|
| EDK2 pflash-only, 2G, `-smp 2` | serial **1,354 B**, sha `8568fa252e95…`, `Shell>` 1 |
| EDK2 pflash-only, 2G, `-smp 4` | serial **1,354 B**, sha `8568fa252e95…`, `Shell>` 1 |
| P1 `xlt/qemu/p1/run.sh` (with t296 QEMU) | **PASS** (TCG/xlt parity, determinism, 4 failure paths) |
| P2 `xlt/qemu/p2/run.sh` (with t296 QEMU) | **PASS** — 259/19/419/316/26 B byte-identical |
| `smp4-smoke.py --cpus 1` | **PASS** — 800×600, 41 distinct rows, 0 burned, 23.1 s |
| `smp4-smoke.py --cpus 4` | **PASS** — 800×600, 41 distinct rows, 0 burned, 23.2 s |

No `-smp 2/4` regression observed.

## 6. t286 comparison

| Observation | t286 (ef8bc73, pre-fix) | t296 (c124a0a) |
|---|---|---|
| `-smp 1` EDK2 2G/7G | **136 B stall** sha `8fc14aa3…` (deterministic, 2/2 plus EDK2-only controls) | **1,354 B Shell** sha `8568fa25…` (512M/1G/2G) |
| `-smp 1` 7G payload | not reachable | **108.7/109.3 s**, serial **34,354/34,379 B**, launchd errno 8, no new stop |
| `-smp 2/4` EDK2 Shell | reached | reached (same 1,354 B) |
| `slower cores started too` | absent in smp4 runs | not expected here; not reached in these smp1 runs |

The t288 reference (cold 34,883 B / warm 34,265 B, wall 175/101 s) is matched in serial size and
ladder; the wall difference is the shared host/cache-state, not a new stall.

## 7. Findings / observations

- **F2 fixed (primary).** The one-vCPU stall was not RAM-size dependent per se (t286 showed 2G and
  7G stalls): with GICR_TYPER bit 4 now carrying the Last flag, PPIs are enabled for the single
  redistributor and all three `-smp 1` RAM sizes boot identically to Shell.
- **O1 — expected `mmio_guard` failure did not reproduce.** The task said "mmio_guard without XFAIL
  is expected to stay red (M1-high-read)"; on this snapshot the test is **pass 11/11** with the fresh
  QEMU and only fails against the shared, pre-F1 QEMU. That suggests the M1-high-read gap is either
  already covered by ef8bc73's F1 data-abort work or is a different, not-yet-added case (t297); the
  verification is unaffected but the expectation should be re-checked before t297 is closed.
- **O2 — default test environment.** `make -C xlt test` still defaults to the shared QEMU binary;
  without `XLT_XLT_QEMU` it reports 33/34 with the stale-F1 text. Worth making the test prefer the
  in-tree build or emit a clear "stale QEMU" message (same note as t286 F5).
- **O3 — single-instance discipline.** All QEMU runs here were serialized (one at a time) per the
  task; `smp4-smoke` took 23.1/23.2 s vs t286's 4.8/5.8 s under different host load, but the
  assertions (800×600, 41 rows) are unchanged.

## 8. Acceptance mapping

| Criterion | Result |
|---|---|
| `-smp 1` EDK2 × {512M,1G,2G} → Shell 1,354 B sha `8568fa25…` | **PASS** (3/3 byte-identical) |
| 7G `-smp 1` ×2 fresh → launchd + errno 8, ~111–113 s, 34.7 kB, no new stop | **PASS** (108.7/109.3 s, 34,354/34,379 B, launchd errno 8, 0 new stops) |
| `-smp 2/4` no regression (Shell, P2 parity, smoke/serial) | **PASS** (Shell 1,354 B both; P2 PASS; smoke cpus 1/4 PASS) |
| tests/P1/P2/mmio_guard; mmio_guard expected red without XFAIL | **PASS with O1**: 34/34 fresh, P1/P2 PASS, mmio_guard 11/11; expectation of a red mmio_guard did not reproduce on c124a0a |
| Report with PASS/FAIL, commands, serial sha, t286 comparison | this report |

## 9. Artifacts

- Snapshot/build: `/data2/xlt-work/t296/tree` (c124a0a), `xlt/build/xlt` sha `df949f96…`.
- QEMU: `/data3/xlt-work/t296/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64` sha `9292fabd…`.
- Logs `/data3/xlt-logs/t296/`: `edk2-512M|1G|2G/serial.log`, `edk2-smp2|4/serial.log`,
  `7g-smp1-1|2/{serial.log,xlt-stderr.log,qmp.sock}`, `7g-smp1.tsv`, `p1.log`, `p2.log`,
  `smoke1|4/`, `tests-default.log`, `tests-fresh.log`, `mmio_guard-fresh.log`, `qemu-build.log`.
- Gates: `provenance-check: clean (842 tracked files)`; `check-links: 57 problems over 436
  references` (baseline). This report is untracked; no repo commit.
