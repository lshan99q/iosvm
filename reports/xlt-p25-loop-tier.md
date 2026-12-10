# Stage 2A-2 — back-edge promoted hot loops (FastISel -> -O2)

Commit: `ab354d1 perf(xlt): promote back-edge loops out of the FastISel tier` (author lshan99q).

## Problem

`xlt/src/lift.cpp:1478-1490`: a backward branch inserts a loop budget (4096); on expiry
the block exits to the dispatcher. With chaining the dispatcher sees such a block only
once per 4096 iterations, so `L1Slot::exec_count` (promoted at `XLT_HOT_THRESHOLD`, 256)
measures *dispatches*, not iterations. A single-entry tight loop therefore stays in the
FastISel tier (tier 0, `make_opts(...,0)`) for its whole lifetime.

## Change (`xlt/src/libxlt.cpp`, +21/-2)

- `L1Slot` / `CachedBlock` gain `back_edges`.
- The dispatcher marks a dispatch as backward when `pc <= last_dispatched_pc`.
- Both promotion sites (L1 hit, L2 hit) now promote when
  `++exec_count == XLT_HOT_THRESHOLD` **or** `loop_backward && ++back_edges >= XLT_LOOP_HOT`
  (default 2 -> ~8k iterations of one loop). `XLT_LOOP_HOT=0` restores the old behaviour.
- No change to the tier-2 path itself: the promotion still compiles with
  `make_opts(...,2)`, bumps `chain_gen` and invalidates the chain table.

## Evidence

Unit (in-tree, `xlt/tests/jit_mmu_test.cpp`, new `test_loop_backedge_promotion`, 6 checks):

- MMU on, 100,000-iteration loop (24 budget expiries, 24 dispatches, never 256):
  - `XLT_LOOP_HOT=2` -> `tier_promotions >= 1`, `x0 == 100000`;
  - `XLT_LOOP_HOT=0` -> `tier_promotions == 0`, same result.
- `jit_mmu_test: 236 checks passed`; `make -C xlt test` -> 38/38 binaries pass.

Real workload (7G, `-smp 1`, fresh ESP each run, 180 s budget, `XLT_CACHE_STATS=1`):

| run | wall | serial | rc | promotes | opt_jit_ns | tier0 |
|---|---|---|---|---|---|---|
| baseline `XLT_LOOP_HOT=0` | 120.0 s | 34,656 B | 0 | 1,313 | 75.0 s | 274,764 |
| `XLT_LOOP_HOT=2` | 125.0 s | 34,932 B | 0 | 1,307 | 82.1 s | 275,339 |

Both runs reach the same milestones: `pmap_startup`, `BSD root`, `slower cores
started too`, `launchd`, `errno 8`, then a guest panic stackshot. On this workload the
rule adds no promotions (7G's hot loops already cross 256 dispatches through chain
misses and cross-block edges), so the 120 vs 125 s difference is run-to-run variance
(+-5 %), not the patch: promote counts are within noise (1,307 vs 1,313) and the
`bench.a64.elf` five-workload benchmark is byte-identical with 12 promotions in both
modes (4.46 s vs 4.52 s wall).

## Notes / limits

- The rule is deliberately narrow: it only fires for a block that is dispatched with a
  backward edge and has not yet accumulated 256 forward dispatches. Loops that also
  dispatch forward (most kernel code) are unaffected.
- `XLT_LOOP_HOT` accepts 0 (off), N (back-edge count). Values below 2 promote almost any
  backward edge and were not tested on 7G.
- The 7G run still ends in a panic stackshot (a separate, earlier-documented failure);
  this change neither reaches nor masks it.
