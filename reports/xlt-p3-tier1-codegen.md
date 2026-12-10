# Stage 2A-3 — tier-1 codegen: FastISel vs FastISel+O1 passes vs O1

Commit: `perf(xlt): make the first-tier codegen policy selectable` (author lshan99q).

## What was measured

`XLT_TIER1` selects the codegen policy for every first-tier (cold) block:

| value | codegen machine | IR pipeline |
|---|---|---|
| `fastisel` (default, = old behaviour) | cold TM: `CodeGenOptLevel::None` + FastISel | Promote, EarlyCSE, DCE, SimplifyCFG |
| `lean` | cold TM (FastISel) | Promote, EarlyCSE, InstCombine, SimplifyCFG, ADCE (targeted scalar O1 set, no module/loop pipeline) |
| `o1` | O1 machine (`CodeGenOptLevel::Less`) | full `buildPerModuleDefaultPipeline(O1)` |

Unknown values fall back to `fastisel`, so existing scripts are unaffected.
`xlt/src/jit.cpp` chooses the machine *after* the policy, `XLT_CACHE_STATS` now reports
`tier1_lean=` / `tier1_o1=` block counts next to `tier0=`.

## Results — `bench.a64.elf` (QEMU `-M xlt -accel xlt`, 25 first-tier blocks)

| policy | `opt_jit_ns` run 1 | run 2 | delta vs fastisel |
|---|---|---|---|
| fastisel | 0.840 s | 0.858 s | — |
| lean | 0.893 s | 0.915 s | +6.5 % |
| o1 | 1.865 s | 1.967 s | +122 % |

`promotes=17` in every mode (the hot tier is unchanged). Guest work is identical:
354,027,565 instructions / 325,884 dispatches / exit 0 in all modes.

## Results — 7G `-smp 1`, fresh ESP (marker timestamps polled from serial)

| policy | run | pmap_startup | launchd | errno 8 |
|---|---|---|---|---|
| fastisel | 1 | 84.7 s | 151.9 s | — |
| fastisel | 2 | 77.8 s | 143.2 s | 164.2 s |
| lean | 1 | 82.6 s | 160.3 s | 171.7 s |
| lean | 2 | 83.8 s | 165.7 s | 177.1 s |
| o1 | 1 | 190.6 s | — (did not reach in 240 s) | — |

## Conclusion

- **FastISel stays the best point.** `lean` buys no measurable runtime (7G pmap_startup
  82.6/83.8 s vs 84.7/77.8 s, inside the +-5 % run-to-run noise) while costing ~7 % more
  compile time; `o1` doubles compile cost and pushes `pmap_startup` out by >2x, which is
  exactly the cold-start budget this stage is trying to protect.
- No "hot blocks on demand O1" tier was added: the A/B shows the extra IR/codegen work
  does not pay back on this workload, so a second promotion edge would only add compile
  cost without evidence of a win.
- The knob remains useful for future experiments (e.g. an execution-dominated workload)
  and is covered by `test_tier1_codegen_policies`: all three values plus an invalid one
  produce identical guest results.

## Verification

- `make -C xlt test` -> 38/38 test binaries pass; `jit_mmu_test` 252 checks (16 new for
  the policy equivalence).
- P1 parity PASS; P2 `run.sh` PASS in all three modes (TCG/xlt byte-identical fixtures).
- 7G runs above all reach `pmap_startup`; mode `o1` is the only one that does not reach
  `launchd` within the 240 s budget.

## Not measured

- 12G smoke to the macOS marker (out of this A/B's time budget; the 7G number already
  shows the compile-cost ordering).

## Reproduction

```
# bench A/B
XLT_TIER1=lean XLT_CACHE_STATS=1 ./xlt/build/xlt run xlt/build/bench/bench.a64.elf --stats
# 7G A/B
XLT_TIER1=<mode> python3 /tmp/t368-mark.py <mode> <fresh-7g.img> <tag> 240
```
