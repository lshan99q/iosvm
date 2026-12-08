# xlt P2.5 — independent verification of the SP-bank fix on a clean 7G snapshot (t260)

**Verdict: PASS.** With `b43eb4c` (HEAD, includes `67505ad` SP-bank sync, UDIV fix and lost-thread reporting), 3/3 fresh-vars 7G runs enter userland (BSD root + `launchd` load attempt) with **0 panic, 0 engine trap, 0 SIGFPE**. This clears the milestone criterion (≥2/3 userland, 0 panic).

Date 2026-12-08 · snapshot `b43eb4c` · scratch `/data2/xlt-work/t260`, QEMU work `/data3/xlt-work/t260` · logs `/data3/xlt-logs/t260/`

## 1. Identity

| Item | Value |
|---|---|
| Commit | `b43eb4c7192f296baa52bb6e1628447abf6f97e1` — `fix(xlt): report a lost guest thread instead of exiting silently` (HEAD of `feat/xlt-translator`; SP-bank fix `67505ad` included) |
| Snapshot | `git archive b43eb4c` → `/data2/xlt-work/t260/verify` |
| xlt | sha256 `bc05eca944042784568defe79dff26d5edd3d0808fa15367dac12b297c3a1bca` |
| libxlt.a | sha256 `cbf4ed77f8e5c39f2abd47b6e369224c669020e93417c32a4753f4a3e9e0475b` |
| QEMU | sha256 `74b5d09fd7f5ba395f57a810e3ef93979051e8240b99aec1361e09838a311739` — **clean build from pristine QEMU 8.2.2 + repo patches** (on `/data3`, not a relink) |
| Tests | `make -C xlt test` → 32/32 PASS |
| Parity | `xlt/qemu/p1/run.sh` PASS; `xlt/qemu/p2/run.sh` PASS (259/19/419/316/26) |
| Fixtures | mmu16k and atpar: TCG vs `xlt run` byte-identical (TCG=`xlt` sha prefix `ac0288a0…` / `c4ed6f49…` on the captured stdout) |

Note: `/data2` was 100% full at start (QEMU copy failed with ENOSPC); the t260 QEMU source/build was moved to `/data3` and the authorized scratch dirs t248/t253/t257 qemu trees were removed (freed ~4.4 GB).

## 2. Three fresh-vars 7G runs

Recipe: `bash /data2/xlt-work/t260/run_7g.sh t260 <n>` (t248 recipe: fresh `vars-base.fd`, `bench.sh`, `XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_HOST_PROF=1`, `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, ESP `/data2/xlt-work/t133/esp`, payload@0xF0000000, `-no-reboot`). Each run was manually stopped after several hundred seconds of confirmed userland execution (the runner's 2700 s timeout was not reached); the stop type is recorded.

| Run | rc | wall (s) | serial B | serial sha256 | last serial (s after launch) | userland | panic | engine t (s) | stop |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 247 (manual SIGTERM) | 946.817 | 11,066 | `846b9954d612dca4d293c7b6d5e0b4212816436c4db41e3df08f2e1d6cebef0d` | 885 | BSD root, launchd, 14× `memory: free` | 0 | 912.7 | killed after 912 s engine |
| 2 | 247 (manual SIGTERM) | 743.598 | 10,406 | `488da7f7890e1847f380f21311de3c9d6c4b0ad856437b4e44e94b7ecf10865f` | 644 | BSD root, launchd, 10× `memory: free` | 0 | 705.7 | killed after 705 s engine |
| 3 | 247 (manual SIGTERM) | 705.453 | 10,406 | `76f68afd0fa69e08477532c685f67c6e25541c72b5f0258170247bd03b02eff7` | 650 | BSD root, launchd, 10× `memory: free` | 0 | 669.4 | killed after 669 s engine |

Marker ladder (same as t248, slightly faster): loader ≈33.3–35.6 s, jumping ≈34.2–36.4 s, Darwin ≈37.5–40.0 s, pages ≈39.2–41.7 s, **mac/userland ≈68.4–71.9 s**. No `panic(`, no Stackshot, no `END OF LOG`, no SIGFPE in any run.

This is the first configuration in the P3.3→P3.5 line that reaches `launchd` **and stays in userland**; t248 stopped at the launchd attempt with SIGFPE, and the C3-era binaries (including my polluted C1 tree) panicked ~20 s earlier.

## 3. Engine metrics

| | run 1 | run 2 | run 3 |
|---|---|---|---|
| engine final t | 912.661 | 705.721 | 669.388 |
| guest insns (last HB) | 4,425,518,957 | 3,720,677,586 | 3,586,669,054 |
| MIPS | 4.85 | 5.27 | 5.36 |
| translate_ns | 2.572 s | 2.603 s | 2.570 s |
| opt_jit_ns | 72.947 s | 71.787 s | 72.590 s |
| lookups / l1 hits / misses | 93.56 M / 91.47 M / 8,414 | 70.58 M / — / — | 67.00 M / — / — |
| SoftTLB hits / misses | 818.56 M / 11.22 M (98.65 %) | 650.21 M / 8.84 M (98.66 %) | — |
| PTW walks | 12.50 M | 9.22 M | — |
| p2_steps / sync_faults | 980,017 / 144,189 | 728,325 / 106,189 | — / 101,041 |
| chains / chain misses | 267.95 M / 85.69 M | 263.01 M / — | 256.58 M / — |
| epoch_flushes | 3 | 3 | — |

Compile share over the long userland run is ~8–10 % (opt_jit ≈72 s of 670–912 s), translate ~2.6 s; teardown is the remainder of wall time.

## 4. C1 cross-check (optional, done)

One run of the **clean C1 build** from t259 (`/data3/xlt-work/t259/qa/qemu-8.2.2-xlt-build/qemu-system-aarch64`, sha256 `384eb550…`), same assets: rc 248 (host SIGFPE), wall 114.671 s, serial **8,690 B** sha `f2006e31…`, reaching BSD root + `launchd`, 0 panic, ending at the launchd load attempt.

This reproduces t248/t259's clean-C1 behavior exactly and confirms that my earlier "C1 3/3 fail" runs were from the polluted QEMU relink (`SRC_PATH` pointing at the t253/3599e50 tree), not from C1 itself. The single root cause of the early fetch aborts was C3's stale SP bank, fixed by `67505ad`.

## 5. Findings / limits

- **PASS**: 3/3 userland, 0 panic, 0 engine trap — milestone criterion met.
- **Limits**: runs were stopped manually after 669–912 s engine time (not the full 2700 s window), so "0 panic" is window-limited; no home screen is expected (`-M xlt` has no framebuffer; `MiniIOMobileFramebuffer: no usable boot framebuffer`).
- Userland is alive with repeated `memory: free … available 1763` messages every ~60 s; no kernel panic seen through the stop.
- Compile share is now modest; the earlier 60 % compile share was a short-window/early-boot artifact.

## 6. Reproduce

```sh
git archive b43eb4c7192f296baa52bb6e1628447abf6f97e1 | tar -x -C /data2/xlt-work/t260/verify
make -C /data2/xlt-work/t260/verify/xlt -j16 && make -C /data2/xlt-work/t260/verify/xlt test
QEMU_WORK_DIR=/data3/xlt-work/t260/qemu QEMU_JOBS=16 \
  bash /data2/xlt-work/t260/verify/xlt/qemu/build-xlt.sh
bash /data2/xlt-work/t260/run_7g.sh t260 1   # 2, 3
```

Artifacts: `/data3/xlt-logs/t260/{r1,r2,r3}-serial.log`, `r1/r2/r3-summary.txt`, `r1/r2/r3-stderr.log`, `attempts-t260.tsv`, `c1-serial.log`, `cmd-t260.txt`.

## 7. Gates

- `python3 tools/provenance-check.py --root .` → clean (829 tracked files).
- `python3 tools/check-links.py` → 57 problems over 433 path references (pre-existing baseline).
- No binaries added to the repo; report only. No QEMU left running.
