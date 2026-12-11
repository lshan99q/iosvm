<!-- SPDX-License-Identifier: MIT -->
# t273 — exec-stall timing A/B: does host-side stderr timing flip the P2.5 userland stall?

**Verdict: the t269 observation does not reproduce.** On a faithfully reconstructed
`2ea6fa6` + diagnostic-WIP binary, stderr diagnostic volume from 25 KB to 8.1 MB
(25 KB/s vs **56 KB/s**, file / `/dev/null` / FIFO pipe) and heartbeat intervals
from 1 s to 50 s all leave the guest in the **same stall**: identical serial size
(8,921 B), no `hakios: exec`, launchd load attempt + swap failure + memory-pressure
loop. Extreme pipe throttling (5,000 B/s and 500 B/s) only **slows** the guest
(6,101 B serial in 240 s) and still produces no exec. No flip point was found;
no `XLT_*` deterministic-delay knob exists beyond the numeric heartbeat
(`XLT_HB=<seconds>`, 0 = off).

Artifacts: `/data3/xlt-logs/t273/` (`matrix.tsv`, `matrix.json`, per-run dirs,
`run_v2.sh`, `run_hb.sh`, `slowread.py`). No repository code was changed and
nothing was committed.

## 1. Why the original binary is not used

The QEMU 12:35 diagnostic binary (`116,705,776 B`, t269) is gone: the shared
`/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64` was rebuilt at 14:41
without `XLTPTE3`; search over `/data2`, `/data3`, `/home`, `/tmp` found no
exact-size copy and all candidates contain zero `XLTPTE3|XLT_WALK_DIAG` strings.
What survives is code2's saved WIP diff (`/data2/xlt-work/t229/shared-wip-2ea6fa6.patch`,
14,067 B, 13:02) plus the t269 stderr logs.

Reconstruction: clean `git archive 2ea6fa6` → `/data3/xlt-work/t273/verify`, then
`git apply` the WIP patch (commit `3cca6b2`). Result: xlt
`73d7084b…` (15,155,408 B, contains `XLTPTE3`), `libxlt.a` `d962c8fe…`, QEMU
`ab528735…` (116,745,832 B, relinked in `/data3/xlt-work/t273/qemu/`). The WIP
patch contains the same `XLTPTE3` hook (cap 200,000 lines) and `XLTPMAP` used by
the 12:35 build; volume in the volume group reaches the cap
(`XLTPTE3=200,000`, `XLTPMAP=789`) and is therefore representative of the
6.5 MB/t269 situation. **Caveat:** the 12:35 build also carried code2's walker
experiments, which t272 later root-caused as the wrong 4 KiB root-table half;
this reconstruction cannot prove those experiments were absent, and that is the
most plausible explanation for the single t269 pass (§5).

## 2. Method

- Recipe (same as t269): `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none`,
  `efi64.fd` + fresh `vars-base.fd` (copied per run), ESP `/data2/xlt-work/t133/esp`,
  payload at `0xF0000000`, `-display none -monitor none -no-reboot`,
  `-serial file:...`, QMP socket; env `XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10
  XLT_HB=<n> XLT_TRACE_LIMIT=0` (+ `XLT_PTE_DIAG=1` for the volume groups).
- Adaptive stop: kill when serial has been stable for 30 s after the
  `memory: free` pressure line (stall), or 4 s after `hakios: exec` (pass),
  else 240–300 s timeout. Baseline `base-1` used a plain 240 s timeout and is
  listed with its 9,251 B (30 s more of the same stall tail).
- stderr targets: regular file; `/dev/null`; FIFO with a Python reader limiting
  throughput (`slowread.py <rate>`) at 100,000 B/s, 5,000 B/s, 500 B/s.

## 3. Results

| run | diag | stderr sink | wall | serial B | exec | notes |
|---|---|---|---|---|---|---|
| base-1 | none | file | 240 s (timeout) | 9,251 | 0 | serial `82d28fac…`, stderr 25,342 B |
| base-2 | none | file | 141 s (stall) | 8,921 | 0 | stderr 15,042 B (107 B/s) |
| base-3 | none | file | 151 s (stall) | 8,921 | 0 | stderr 16,183 B (107 B/s) |
| pte-1 | `XLTPTE3` | file | 240 s (timeout) | 9,251 | 0 | stderr 8,166,507 B |
| pte-2 | `XLTPTE3` | file | 146 s (stall) | 8,921 | 0 | stderr 8,163,223 B (**55,912 B/s**) |
| pte-3 | `XLTPTE3` | file | 152 s (stall) | 8,921 | 0 | stderr 8,147,640 B (53,603 B/s) |
| dev-1..3 | `XLTPTE3` | `/dev/null` | 141–152 s | 8,921 | 0 | stderr discarded |
| pipe-1..3 | `XLTPTE3` | FIFO 100 kB/s | 141–151 s | 8,921 | 0 | no throttle at generation rate |
| slow5k-1/2 | `XLTPTE3` | FIFO 5 kB/s | 241/242 s (timeout) | **6,101** | 0 | guest slowed by blocking writes |
| slow500-2 | `XLTPTE3` | FIFO 500 B/s | 241 s (timeout) | **6,101** | 0 | same |
| hb5 | none | file | 152 s | 8,921 | 0 | `XLT_HB=5`, stderr 9,074 B |
| hb10 | none | file | 142 s | 8,921 | 0 | `XLT_HB=10`, stderr 7,210 B |
| hb50 | none | file | 141 s | 8,921 | 0 | `XLT_HB=50`, stderr 6,541 B |

Marker counts are identical in every stalled run: `launchd=1`, pressure-loop
line present, `exec=0`. Sample serial hashes:
`base-2 c0a13f59…`, `pte-2 34474890…`, `dev-1 55b756b6…`, `pipe-1 c7b6ef7b…`,
`hb50 e8bdc45a…` (full list in `matrix.tsv`). The serial tails after the swap
timestamps are byte-equal between baseline and volume groups; only KASLR and
timestamps differ.

Stats sanity from the file-stderr runs (last `XLTCACHE`):
`base-2` 1.85e9 guest insns, `sync_faults=6,336`, `p2_steps=63,095`,
`ptw=1,075,712`, `opt_jit=67.1 s`; `pte-2` 1.87e9 insns, `sync_faults=7,163`,
`p2_steps=69,345`, `ptw=1,083,672`, `opt_jit=66.7 s` — same regime, no phase change.

## 4. Delay-knob scan

`XLT_*` env inventory in this tree (grep of `xlt/src` + `xlt/qemu`):
`XLT_CACHE_STATS XLT_CHAIN_BUDGET XLT_DUMP_IR XLT_DXE_BASE XLT_ERET_DIAG XLT_HB
XLT_HOST_PROF XLT_HOT_THRESHOLD XLT_IRQ_LIFE XLT_JIT_DEBUG_MISS XLT_JIT_MMU
XLT_JIT_THRESHOLD XLT_KERNEL_BASE XLT_MMU_JIT XLT_NO_IRQ XLT_NO_SPI XLT_OPT XLT_P2_AFTER_PC
XLT_P2_EXC XLT_P2_FAULT XLT_P2_FORCE XLT_PC_SAMPLE XLT_PTE_DIAG XLT_SOFTTLB XLT_STATS_FILE
XLT_STATS_INTERVAL XLT_STOP_PC XLT_TIER XLT_TRACE XLT_TRACE_END XLT_TRACE_LIMIT
XLT_TRACE_START XLT_TTBR_DIAG XLT_VERIFY_IR XLT_WALK_DIAG`.

None is a deterministic guest delay: `XLT_HB` is the heartbeat period in seconds
(`sampling.cpp:243-245`, 0 disables), `XLT_STATS_INTERVAL`/`XLT_PC_SAMPLE` are
logging cadences. The 1/5/10/50 s scan (§3) changes stderr volume by 4× and does
not change the stall.

## 5. Interpretation and direction

- The stall is **host-timing insensitive** in this configuration. Increasing
  stderr volume to the diagnostic cap and even blocking the vCPU thread on pipe
  writes does not move it past the launchd load attempt; it only changes how far
  the guest gets in wall time.
- The most likely reading of t269's 6.5 MB pass is that the 12:35 binary differed
  in engine state (code2's walker experiments), not that the host write pattern
  flipped it: t272's root cause is the wrong half of the 2 KiB root table
  (`TTBR0=0x1000190563800` → root at PA 0x190563800), which is deterministic and
  independent of I/O. The reconstruction here contains the diagnostic patch but
  not that transient walker code.
- Recommendation for t272/code4: no timing workaround is warranted; verify p37
  root-align + t277 SMP on the clean snapshot. If a t269-style pass is ever needed
  for A/B, archive the exact binary and record `sha256/env/recipe` at run time —
  the binary was the only missing piece here.

## 6. Reproduction

```sh
# reconstructed tree and QEMU
ls /data3/xlt-work/t273/verify        # 2ea6fa6 + shared-wip-2ea6fa6.patch (3cca6b2)
ls /data3/xlt-work/t273/qemu/qemu-system-aarch64   # sha256 ab528735…
# matrix (per-run dirs under /data3/xlt-logs/t273/<tag>/)
bash /data3/xlt-logs/t273/run_v2.sh base-2 0 file
bash /data3/xlt-logs/t273/run_v2.sh pte-2 1 file
bash /data3/xlt-logs/t273/run_v2.sh dev-1 1 devnull
bash /data3/xlt-logs/t273/run_v2.sh pipe-1 1 pipe 100000
bash /data3/xlt-logs/t273/run_v2.sh slow5k-1 1 pipe 5000 240
bash /data3/xlt-logs/t273/run_hb.sh hb50 0 file 50 240
python3 /data3/xlt-logs/t273/analyze.py      # table + matrix.json
```

## 7. Limitations

- The 12:35 binary is not recoverable; §5's attribution to walker state is the
  best-supported hypothesis, not a bit-exact reproduction.
- Stalled runs are killed at a stable-serial heuristic; extra tail diagnostics can
  differ by ~300 B when a plain timeout is used (`base-1` 9,251 B vs adaptive
  8,921 B). This affects only post-stall serial bytes, not markers.
- The 5 kB/s and 500 B/s runs never reach the stall window within 240 s, so they
  test "does throttling produce exec while slowing boot" (no) rather than the
  stall itself.
