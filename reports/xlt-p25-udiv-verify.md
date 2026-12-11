# xlt P2.5 — independent verification of the UDIV/SDIV fix + P3.5 on the 7G milestone (t253)

**Verdict: UDIV/SDIV fix verified; 7G milestone FAIL (blocked earlier than t248).**

The launchd SIGFPE is gone (0/2 runs, no `SIGFPE`/signal 8). But both fresh-vars 7G runs now stop **before BSD root** — immediately after `No POST boot-arg set.` — with two different symptoms: a guest kernel instruction-fetch abort at `pc = 0x8` (run 2) and an engine halt `block at 0xfffffff0074615dc returned no successor` (run 1). Neither run reaches launchd, loginwindow or SpringBoard.

Date: 2026-12-08 (Asia/Shanghai) · snapshot `3599e50` · scratch `/data2/xlt-work/t253/` · logs `/data3/xlt-logs/t253/`

## 1. Identity

| Item | Value |
|---|---|
| Commit | `3599e502b5d363f256c4cf332cd623d34ee57449` — `fix(xlt): guard division by zero and 32-bit division width` |
| Remote | `git ls-remote origin refs/heads/feat/xlt-translator` → `3599e502…` (matches) |
| Snapshot | `git archive 3599e50` → `/data2/xlt-work/t253/verify` (clean, no worktree changes) |
| xlt | `/data2/xlt-work/t253/verify/xlt/build/xlt` sha256 `8a3b368a13038744c2f8bbaa09d105eec4d6bce592346fca19658549e16f1c32` (21.11 s) |
| libxlt.a | sha256 `11b9e87377f58c62a4df3d31f643d64cd2d0b7dbdd92f9b65ecac193073441ef` |
| QEMU | `/data2/xlt-work/t253/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64` sha256 `fbed8e9eb874c8460cfab80a24801d30f415d15c35d17de1a2bddfae678ed6cb`, 1971/1971 |
| Tests | `make -C xlt test` → 31/31 PASS |
| Parity | `xlt/qemu/p1/run.sh` PASS; `xlt/qemu/p2/run.sh` PASS (259/19/419/316/26) |

Build command: `QEMU_WORK_DIR=/data2/xlt-work/t253/qemu QEMU_JOBS=16 bash xlt/qemu/build-xlt.sh` (pristine QEMU 8.2.2 copy + repo patches + `subprojects/dtc` from the t245 patched tree).

## 2. Fresh-vars 7G runs

Recipe: `/data2/xlt-work/t253/run_7g.sh t253 <n>`, i.e. fresh copy of `vars-base.fd`, `bench.sh --timeout 2700 --label t253`, `XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_HOST_PROF=1 XLT_TRACE_LIMIT=0`, `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, ESP `/data2/xlt-work/t133/esp`, payload `payload.bin@0xF0000000`, `-no-reboot`.

| Run | rc | wall (s) | serial bytes | serial sha256 | last serial write (host, after launch) | engine t (s) | marker ladder | stop |
|---|---|---|---|---|---|---|---|---|
| 1 | 70 (engine halt; bench rc) | 105.686 | 7,306 | `68ad6365832074840c49ea7a4b782d4b0ba96884f2c3fbcc5e03a7be0005e963` | 63.2 | 62.756 | loader@34.261, jumping@35.105, darwin@38.722, pages@40.386 | engine: `block at 0xfffffff0074615dc returned no successor` |
| 2 | 0 (guest panic path; `-no-reboot` exits) | 114.717 | 24,000 | `4ceea631eb62cb1e94f2c6352f6d222b6f63ca41e5c0dc9a30d774a5213987b7` | 69.15 | 69.104 | loader@34.251, jumping@35.374, darwin@38.715, pages@40.665 | guest: `panic(cpu 0): Kernel instruction fetch abort at pc 0x8, lr 0x8` → 2 nested panics → Stackshot → `== END OF LOG ==` |

Run 1 serial (captured before the file was rotated by run 2) ends at `No POST boot-arg set.` with no kernel fault text. Run 2's serial after `No POST boot-arg set.` continues with the instruction-fetch panic and the full register dump (`x0=0`, `x8=0`, `pc=lr=0x8`, `cpsr=0x604003c4`), then `** Stackshot Succeeded **` and `== END OF LOG ==`.

Serial sizes differ by 3.3× between runs, so the boot is **nondeterministic**.

## 3. Engine metrics

| Metric | run 1 (halt) | run 2 (panic) |
|---|---|---|
| Final stats time | t=62.756 s | t=69.104 s |
| Instructions (last HB / final) | 1,655,402,755 @62.418 | 1,646,470,029 @68.468 (final ~1.65 G) |
| Lookups / L1 hits / L2 hits / misses / recompiles | 4,744,496 / 4,727,940 / 10,580 / 5,976 / 80 | 4,767,192 / 4,750,304 / 10,548 / 6,339 / 146 |
| translate_ns / opt_jit_ns | 1.699 s / 37.200 s (59.3 %) | 1.933 s / 41.994 s (60.8 %) |
| SoftTLB hits / misses | 160,548,722 / 1,893,660 | 174,113,533 / 1,965,869 |
| PTW walks | 402,371 | 406,567 |
| p2_steps / sync_faults / epoch_flushes | 15,078 / 0 / 3 | 15,126 / 1 / 4 |
| chains / chain_misses | 243,616,965 / 505,440 | 242,261,282 / 506,220 |
| wall − engine | 42.9 s | 45.6 s |

## 4. Findings

### F1 (blocker) — new early kernel failure, before BSD root/launchd
Both runs stop immediately after `No POST boot-arg set.`, at engine t≈63–69 s, i.e. **~20 s earlier than t248's launchd point** (88.55 s last serial). Run 2's guest takes an instruction fetch abort with `pc = lr = 0x8`, consistent with a branch through a corrupted/NULL pointer (`x8 = 0`); the panic path then nested-panics and stackshots. This is the same serial location where t251 saw `Kernel data abort at 0x2f581c, far 0x878` — the t254 investigation area, now manifesting as a fetch abort at `0x8`.

### F2 (blocker, nondeterministic) — engine halt "no successor" in run 1
`xlt: block at 0xfffffff0074615dc returned no successor` (`xlt/src/libxlt.cpp:1181/1304`), rc 70. The guest had just printed `No POST boot-arg set.` and no guest fault text followed. The engine treats `next == 0` after a block as fatal even when it may be a legitimate branch to a faulting VA. This run never surfaced the kernel panic that run 2 did.

### F3 (finding) — boot nondeterminism
Run 1 (7,306 B, engine halt, sync_faults=0) and run 2 (24,000 B, guest panic, sync_faults=1, epoch_flushes=4) diverge at the same point. Any gate needs multiple runs, and a single PASS/FAIL is not meaningful at this stage.

### F4 (performance data, not the blocker)
Compile share is now ~60 % of engine time (`opt_jit` 37.2/42.0 s); translate is small (1.7–1.9 s); teardown is 43–46 s. MIPS to the stop point: run 2 ≈ 23.9 M (1.65 G / 69.1 s), similar to t248's 18.2 M. chaining is active (242 M chained hops, 0.2 % chain miss).

## 5. Same-basis comparison

| Run | wall (s) | serial bytes | last serial write | outcome |
|---|---|---|---|---|
| t248 JIT (b0c6486) | 121.486 / 119.608 | 8,690 | 88.55 s | launchd load attempt, then SIGFPE at 93.47 s |
| t253 JIT (3599e50) | 105.686 / 114.717 | 7,306 / 24,000 | 63.2 / 69.15 s | kernel fetch abort at 0x8 / engine halt — **earlier** |
| TCG (same assets, t248) | 16.13 | 33,648 | 14.76 s | launchd-failure panic, Stackshot, END OF LOG |

**UDIV/SDIV verdict: PASS** — zero SIGFPE, zero signal 8, no `div` trap in either run; the t251 semantics fix holds.

**Milestone verdict: FAIL** — no BSD root, no launchd attempt, no loginwindow/SpringBoard; the UDIV fix unmasked an earlier kernel fault (F1) and exposed an engine-halt path (F2) before the previous launchd point.

## 6. Reproduce

```sh
git archive 3599e502b5d363f256c4cf332cd623d34ee57449 | tar -x -C /data2/xlt-work/t253/verify
make -C /data2/xlt-work/t253/verify/xlt -j16
make -C /data2/xlt-work/t253/verify/xlt test
QEMU_WORK_DIR=/data2/xlt-work/t253/qemu QEMU_JOBS=16 \
  bash /data2/xlt-work/t253/verify/xlt/qemu/build-xlt.sh
bash /data2/xlt-work/t253/run_7g.sh t253 1    # and 2
```

Artifacts: `/data3/xlt-logs/t253/{serial-t253.log, xlt-stderr-t253.log, bench-t253-a1.log, bench-t253-a2.log, xlt-t253/summary.txt, attempts-t253.tsv}`.

## 7. Gates

- `python3 tools/provenance-check.py --root .` → clean (829 tracked files).
- `python3 tools/check-links.py` → 57 problems over 433 path references (pre-existing baseline; no new xlt/ reference failure).
- No binaries added; report only (100 lines).

## 8. Recommendation

1. t254 should start from run 2's register dump (`pc=lr=0x8`, `x8=0`, saved state `0xfffffffb13ad7430`) and the same serial point; run 1's `0xfffffff0074615dc` block is an engine-side symptom, not a distinct guest bug — treat `next == 0` as a faulting VA to dispatch rather than a fatal engine error.
2. Keep the UDIV fix; it is not responsible for F1.
3. Re-run ≥3 fresh-vars runs after t254 (the divergence makes 2 runs insufficient).
