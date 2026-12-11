# xlt P3.5 — 7G boot cost breakdown (t247)

Independent measurement over the t245 clean snapshot (`7cf7b9c`, xlt `2f16671b`, QEMU `010b19ad`).
No new 7G gate run was executed; this uses the two t245 runs plus short-window probes (no 7G boot).

## 1. Top-level accounting (t245 runs)

| run | wall | engine `t` | wall − engine | serial | panic |
|---|---|---|---|---|---|
| `p34b-7g` r1 | 79.729 s | 53.574 s | 26.155 s | 10,319 B | yes |
| `p34b-7g` r2 | 79.287 s | 53.382 s | 25.905 s | 10,319 B | yes |

Wall is bench `start_ts` → `wait qpid` (`bench.sh:388`), so the ~26 s sits between the engine's
final `XLTCACHE … final=1` line and process/bench completion, not before the engine.

## 2. Startup is not the 26 s

Short probes with the same QEMU/7G machine, measured externally (engine `t` from `final=1`):

| probe | wall | engine t | outside engine |
|---|---|---|---|
| `-kernel` semihost ELF, `-m 7G`, no pflash/ESP | 0.058 s | 0.004 s | 0.054 s |
| full config (pflash+ESP+payload), SIGTERM at 10 s | 10.027 s | 9.900 s | 0.127 s |
| full config, SIGTERM at 40 s | 40.031 s | 39.888 s | 0.143 s |
| full config, QMP `quit` at 40 s | 40.334 s | 39.883 s | 0.451 s (quit→exit 0.33 s) |
| semihost ELF, touch every 4 KiB page of 7 GiB, natural exit | 17.143 s | 16.591 s | 0.552 s |

QEMU startup for the exact 7G/pflash/ESP/payload machine is 0.07–0.13 s, and abort/quit teardown
is 0.03–0.45 s. Serial output is 10,319 B (<1 ms). The run uses plain `-m 7G` (no `mem-path`), so
there is no file-backed guest RAM; guest RAM is anonymous. First-touch page-fault cost is charged
*inside* the engine window: the touch probe dirties all 7 GiB in 16.6 s (~0.42 GiB/s), i.e. RAM
faults are part of the 53.4 s engine time, not the 26 s.

## 3. WFI/WFE sleeps are inside engine time, and early boot has none

`xlt/src/p2.cpp:2042-2056` implements WFI/WFE with no pending interrupt as `nanosleep(0,1ms)` +
GIC retry; JIT (`xlt/src/lift.cpp:1183-1189`) falls back to P2 for WFI/WFE when JIT-MMU is on, so
all sleeps go through this path and are inside engine `t`. An `strace -f -e trace=nanosleep` probe
of the first 12 s of a 7G full-config boot logged **0 nanosleep calls** (5 trace lines: attaches
and exits only), so early firmware WFI/WFE sleeps are negligible. An exact full-run count needs an
engine counter (not present in `7cf7b9c`); per the run constraint this report does not add one.

## 4. The 26 s is post-engine process time on the panic/shutdown path

Evidence: last serial and last stderr writes are at the engine final timestamp
(01:14:44.5/01:14:45.2), while the bench's QEMU process ends at ~01:15:11 (wall 79.3 s from
01:13:51.7) and the summary is written at 01:15:37. The process thus lives ~26 s after `exit()`
is invoked in `xltm_guest_run` (`hw/arm/xltm.c:328-336`). SIGTERM and QMP `quit` teardown are fast,
so this delay is specific to the guest panic → reboot/shutdown path, not generic QEMU teardown.
Hypothesis (unproven): blockdev/device close during the `-no-reboot` shutdown path, or a thread
join after the in-thread `exit()`. Next step: add `qemu_clock_get_ms` timestamps around
`xltm_guest_run` exit and QEMU's `qemu_cleanup`, plus an engine shutdown-phase log; this is a
measurement-only change.

## 5. Compile 32.7 s: cold ≈ 74 %, hot ≈ 27 %

`opt_jit_ns = 32.743 s` (r2) splits as:

| tier | count | avg compile | subtotal | share |
|---|---|---|---|---|
| cold (miss compile) | 4,757 misses | ~5.0 ms | ~23.8 s | ~73 % |
| hot (tier-0→tier-1) | 205 promotes | ~45 ms | ~9.2 s | ~27 % |
| translate (`translate_ns`) | — | — | 1.34 s | separate |

Measured on `bench.a64.elf` with xlt CLI, `XLT_JIT_DEBUG_MISS`: 25 cold compiles, total 136.9 ms,
avg 6.52 ms; `promotes=12`, `opt_jit_ns=0.610 s` ⇒ hot ≈ 45 ms each (0.610 − 0.16)/12. The 7G
`XLTDBG` log would give the exact cold/hot split; it was not enabled in t245 (only 205 promotions
and the aggregate are known).

`tier0=140,581` blocks are executed by the interpreter tier; `p2_steps` only 7,447 (P2 fallback
steps for JIT exits), so interpretation is block-granular, not instruction-granular.

## 6. “No hot promotion” cost estimate

Warm micro-benchmark (`bench.a64.elf`, same xlt binary):

| config | wall | opt_jit | promotes |
|---|---|---|---|
| default (`XLT_HOT_THRESHOLD=256`) | 2.903 s | 0.610 s | 12 |
| hot disabled (`XLT_HOT_THRESHOLD=2e9`) | 7.842 s | 0.152 s | 0 |

Removing hot promotion saves hot compile time but makes warm code ~2.7× slower. For 7G (execution
≈ 20.6 s, 1.6 B inst), removing hot saves ≈9.2 s of compile; the execution penalty is
`1.7 × 20.6 × s_hot` where `s_hot` is the share of executed instructions in the 205 hot blocks.
Break-even `s_hot ≈ 9.2 / (1.7 × 20.6) ≈ 26 %`. So removal is only a win if hot blocks carry
< ~26 % of executed instructions; the bench shows the risk is real for hot code. Better direction:
cut hot compile cost (FastISel/O2-subset for tier-1, or raise the threshold adaptively) instead of
dropping the tier.

## 7. Execution 20.6 s = 77.6 MIPS; 140 MIPS needs 1.8× 

Whole-run engine throughput is 29.7 MIPS (1.6 B / 53.4 s); subtracting compile, execution is
≈20.6 s ⇒ 77.6 MIPS. Overheads available on this path: 1.68 M SoftTLB misses (98.93 % hit),
155 k chain misses, 4,757 keyed-cache misses (recompiles 128), 140 k interpreted blocks, 189 k page
table walks. A 140 MIPS target requires removing most per-miss/per-chain overhead; a per-miss cost
attribution (STLB vs chain vs keyed cache) is the next useful measurement, using the t242 chain
counters and a `perf`-free in-engine sampling probe.

## 8. Limits

- No new 7G boot was run; the 26 s attribution rests on file timestamps + process-lifetime probes.
- WFI/WFE full-run count, per-miss cost, and the exact cold/hot split need engine instrumentation
  (`XLT_JIT_DEBUG_MISS` for cold; a hot-promote log line; shutdown-phase timestamps).
- t245 ran under host load ~6–8; wall numbers are wall-clock, engine `t` is host-monotonic.

## Artifacts

`/data3/xlt-logs/t245/` (runs, stderr, serial), `/data3/xlt-logs/t247-probe/` (probe logs:
`semi-*.serial`, `touch-*.serial`, `strace-lines.txt`, `bench-{def,nohot}.err`).
