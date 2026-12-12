# xlt P2.5 — A/B bisect: P3.5 vs the UDIV fix on the 7G milestone (t257)

**Answer: the UDIV fix is not the trigger. The early kernel fetch-abort reproduces 3/3 on A = `06b1155` (P3.5 only, no UDIV fix), with no SIGFPE, so the regression window is P3.5 (`b0c6486..06b1155`), not the division fix.**

A and B both stop right after `No POST boot-arg set.` in a kernel instruction-fetch abort at a corrupt target (`0x10624dd3`, `0xfffffff31fc0ef70`, `0xfffffff6c6fb2d30` in A; `0x8` and `0x10624dd3` in B) — never reaching BSD root/launchd. t248 (`b0c6486`, pre-P3.5) did reach launchd and then SIGFPE'd at 93 s. Three P3.5 commits sit in that window: `8750e30` (dedup intra-block SoftTLB/vector coalesce), `53d4902` (direct patchable jump slots), `06b1155` (64-bit lazy flags, inline SP writes, hot-register passing across chained blocks). Recommend code2 bisect those three with this exact recipe.

Date 2026-12-08 · scratch `/data2/xlt-work/t257/A` + `/data2/xlt-work/t253/verify` · logs `/data3/xlt-logs/t257/`

## 1. Builds

| Side | Commit | xlt sha256 | libxlt sha256 | QEMU sha256 | tests |
|---|---|---|---|---|---|
| A (P3.5 only) | `06b1155` | `c66dbf7a74ba1d7598c2df54dd36b1d7755a94e17940e4c6d3d3dbda493b5d3d` | `f219c83d0898c72a194c67e71b7208d6b669fa1c26714250f02aa5ee73d199a5` | `f9f059b8e4e9127e9a106387f31022b3d3949f596f734089743b3968e35f6dfc` (relinked from the t253 build tree with A's libxlt) | 30/30 PASS |
| B (P3.5+UDIV) | `3599e50` | `8a3b368a13038744c2f8bbaa09d105eec4d6bce592346fca19658549e16f1c32` | `11b9e87377f58c62a4df3d31f643d64cd2d0b7dbdd92f9b65ecac193073441ef` | `fbed8e9eb874c8460cfab80a24801d30f415d15c35d17de1a2bddfae678ed6cb` | 31/31 PASS |

Both sides run the same assets: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, DEBUG pflash + ESP `/data2/xlt-work/t133/esp` + `payload.bin@0xF0000000`, fresh `vars-base.fd` per run, `bench.sh --timeout 2700`, `XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_HOST_PROF=1`, `-no-reboot`.

## 2. Results

| Side/run | rc | wall s | serial B | serial sha256 | engine t s | stop |
|---|---|---|---|---|---|---|
| A1 | 0 | 112.263 | 24,015 | `770e4ad68a74b6593340928b7a893a355c5f546786e2cdb7f027b806d0dbe0f2` | ≈67.7 | fetch abort pc=lr=`0x10624dd3` |
| A2 | 0 | 112.308 | 24,109 | `608f0d552623ada6dd88de24678ae6df25a9a82b4352e49538a2651f7ba11ee7` | 67.600 | fetch abort pc=lr=`0xfffffff31fc0ef70` |
| A3 | 0 | 17 | 78 | `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` | — | firmware flake (UEFI banner only) |
| A4 | 0 | 111.969 | 24,011 | `1ab0f023c2fd1a9fdc4a87bae0346deb0ac0686dfddb0aeed10e4d3694216f90` | 67.392 | fetch abort pc=lr=`0xfffffff6c6fb2d30` |
| B1 (t253 r1) | 70 | 105.686 | 7,306 | `68ad6365832074840c49ea7a4b782d4b0ba96884f2c3fbcc5e03a7be0005e963` | 62.756 | engine `block at 0xfffffff0074615dc returned no successor` |
| B2 (t253 r2) | 0 | 114.717 | 24,000 | `4ceea631eb62cb1e94f2c6352f6d222b6f63ca41e5c0dc9a30d774a5213987b7` | 69.104 | fetch abort pc=lr=`0x8` |
| B3 (t253 r3) | 0 | 110.685 | 24,032 | `bff7bfd1c113ad6dec3cb6f6f769838a280360bf12d38f82b90a5f1082bafed8` | 67.233 | fetch abort pc=lr=`0x10624dd3` |

A markers (A2/A4): loader ≈33.9–34.3 s, jumping ≈34.5–35.1 s, darwin ≈38.1–38.7 s, pages ≈39.8–40.4 s; B markers identical (±0.5 s). The ladder is reproduced; failure is the first kernel step after it.

**A: 3/3 meaningful runs show the same early fetch abort; 0/3 SIGFPE. B: 3/3 stop early (2 fetch aborts + 1 engine halt); 0/3 SIGFPE.**

## 3. Engine data (final XLTCACHE)

| | A2 | A4 | B3 |
|---|---|---|---|
| engine t | 67.600 | 67.392 | 67.233 |
| lookups | 4,718,591 | — | 4,670,822 |
| translate_ns | 1.872 s | 1.860 s | 1.905 s |
| opt_jit_ns | 40.786 s | 40.604 s | 40.335 s |
| chains | 239,250,617 | — | 236,122,670 |
| PTW | 402,951 | — | 414,316 |
| sync_faults | 1 | — | 0 |
| epoch_flushes | 4 | — | — |

Compile share ~60 %, same as t253; teardown 44–46 s.

## 4. Findings

- **F1 (bisect answer)**: the early kernel fetch abort is present in P3.5 without the UDIV fix (A 3/3). Therefore it is not "UDIV semantics exposing the next bug"; it is a P3.5-window regression (or a latent bug made reachable by the P3.5 optimizations). The common corrupt target constant `0x10624dd3` appears in A1/B3 (and as `x6` in the earlier t251 data-abort dump), which points at corrupted guest state rather than a deterministically wrong branch.
- **F2 (engine robustness)**: B1's `next == 0` fatal halt (`xlt/src/libxlt.cpp:1181/1304`) is a separate defect; a branch to a non-executable VA should be dispatched so the guest takes the fault.
- **F3 (flake)**: A3 = 78 B UEFI banner (the known firmware flake), 17 s; 1/4 A runs and 1/3 B runs are non-diagnostic, so any gate needs ≥3–5 runs.
- **F4**: SIGFPE is absent on both sides; t248's SIGFPE required reaching launchd, which A/B never do.

## 5. Recommended next step

Bisect `b0c6486..06b1155` (3 commits) with A's exact command, 3 runs each; expect one commit to flip the stop back to launchd/SIGFPE. The reported target values (`0x10624dd3`, random high VAs) suggest a state-corruption bug in the new lazy-flags / hot-register / patch-slot paths.

## 6. Gates & artifacts

- Provenance clean; check-links 57/433 baseline. No binaries committed.
- Reproduce A: `bash /data2/xlt-work/t257/runA.sh t257A <n>`; B: `bash /data2/xlt-work/t253/run_7g.sh t253 <n>`.
- Artifacts: `/data3/xlt-logs/t257/{A1,A2,A3,A4,B3}-serial.log`, `A2/A3/A4/B3-summary.txt`, `attempts-t257A.tsv`; `/data3/xlt-logs/t253/attempts-t253.tsv`.
