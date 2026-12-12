# xlt P2.5 performance attribution baseline

Status: scratch-only measurement (no engine changes committed). Task t218.
Date: 2026-12-07. Host: 62 GiB RAM, load 7–9 during runs (teammates' QEMU/builds present).

## 1. Scope and method

The goal is a per-phase cost table for the P2.5 xlt run (HEAD `8236bab`), with the
same marker ladder measured on a TCG control, so the P2.5 work can target the
stages that actually dominate. Guest instruction counts, P2/JIT split, IRQ count and
stage-1 MMU table walks are measured with a scratch-only counter patch applied to a
clean snapshot (never committed):

- `/data2/xlt-work/t216/verify` = `git archive 8236bab` (799 files), built with
  `make -C xlt clean && make -j16` (17.16 s), `make -C xlt test` 26/26.
- Counter patch: `xlt/src/p2.cpp` increments a global MMU-walk counter after the
  TLB miss path and an IRQ counter in `take_irq`; `xlt/src/sampling.cpp` accumulates
  cumulative P2/JIT instruction counters and prints them in the `XLTHB` heartbeat
  (`XLT_HB=1`). Patched xlt sha256
  `e51b70df0e0a64a8af6a4b607b61a5ab73c9c87813b6b79ad4370f666c48eb41`.
- `xlt/src/libxlt` re-archived, sha256
  `c46e20338962193e67fc168e85794ef4a1aaf9534a169cae94127d40b1c5b68b`, and linked into a
  from-scratch QEMU build: `/data2/xlt-work/t216/qemu-8.2.2-xlt-build/qemu-system-aarch64`,
  sha256 `304f09b6927e0f3b…` (113,358,560 B). A `-M xlt` UADALP tail smoke test passes.
- Measurement harness: `xlt/qemu/p2/bench.sh` (commit `cf6528e`, sha256
  `4ff31056a04a7964309a704dde7d434e9bc6ac3ee7f9d718dec804548c825177`) with
  `--label perf-attrib`, 2,700 s timeout, QMP screendumps disabled by the run
  (no framebuffer reaches home in this configuration).

Both guests use the same payload/ESP/vars inputs as the P2.5 baseline:
DEBUG `QEMU_EFI_64M.fd` sha256 `2b7fa1f7…`, vvfat ESP `/data2/xlt-work/t133/esp`
(BOOTAA64.EFI `90635665…`, `EFI/hakios/payload.bin` `8e918e04…`), relocation payload
`/data3/xlt-work/p2-fixtures/boot/images/payload.bin` sha256 `74a987b8…` loaded at
`0xF0000000`, fresh vars per run, `-cpu cortex-a76 -smp 1 -m 7G`.

## 2. TCG control

Command: pristine `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`, `-M virt,
gic-version=3 -cpu cortex-a76 -smp 1 -m 7G -accel tcg,tb-size=1536`, same
firmware/ESP/payload/relocation as above.

| run | rc | wall | serial bytes | serial sha256 | markers (elapsed) |
|---|---|---|---|---|---|
| tcg-1 | 0 | 10.058 s | 57,031 | `e12131ecd71cc38b3fb24889b601a38318bea2ca91b04ea01db1f564225dedb1` | loader 6.717 s, jumping 7.002 s, Darwin 8.395 s, pmap_startup/bootstrap 8.395 s, MAC 8.683 s, then launchd panic `kern_exec.c:7161` |

`vm_page_scavenge` does not appear literally in any captured serial (TCG or xlt);
the ladder actually available ends at `vm_page_bootstrap`. The TCG control reaches
the panic at serial byte 57,031, so its post-bootstrap time is ~1.4 s, not a
comparable kernel-workload window.

## 3. xlt run

| attempt | start | result | wall | serial | note |
|---|---|---|---|---|---|
| a0 | 14:22 | killed at engine t=239 s | 239 s | 1,574 B | external kill (bench+QEMU vanished, no error); only early heartbeats |
| a1 | 16:43 | EDK2 flake | 22,400 B | — | `Pool.c(484) Offset == MaxOffset`; known BDS flake, killed |
| a2 | 17:52 | captured | **1,762.810 s** | **30,968 B** sha256 `8938ee3efc8ee2647539949567ac535844c787778ee7918324fb70a748add893` | rc 70; passes loader/jumping/Darwin/pmap_startup/vm_page_bootstrap; stops `mla v2.2s,v2.2s,v2.2s` `0x0ea19402` at `fffffff007853e04` (kernel +0x84FE04) |

Marker table (a2; bench elapsed and serial byte offsets):

| marker | bytes | elapsed |
|---|---|---|
| loader (`Loading driver`) | 25,318 | 554.892 s |
| jumping (`jumping to f745d4a8`) | 26,607 | 717.734 s |
| Darwin | 26,628 | 1,148.279 s |
| pmap_startup | 26,768 | (between Darwin and bootstrap; §4 uses bootstrap boundary) |
| vm_page_bootstrap | 26,870 | 1,420.997 s |
| MAC Framework | not reached | — |

The MLA stop is expected on `8236bab`: MLA/MLS landed later (`dacef5d`), so t218's
attribution run intentionally stops there; it is not an engine crash.

## 4. Per-phase attribution (a2, XLTHB heartbeats)

Totals: **835,744,670** guest instructions, P2 **835,744,628** (99.999995 %),
JIT **42**, MMU walks **48,327,753**, IRQs **75,233**, average **0.474 MIPS**.

| phase | wall | Δ insns | MIPS | Δ MMU walks | Δ IRQ | TCG same phase | multiplier |
|---|---|---|---|---|---|---|---|
| boot → loader | 554.9 s | 369,874,965 | 0.67 | 2,925,858 | 16,916 | 6.717 s | **82.6×** |
| loader → jumping | 162.8 s | 121,833,691 | 0.75 | 781,127 | 16,300 | 0.285 s | **571.4×** |
| jumping → Darwin | 430.5 s | 249,118,217 | 0.58 | **44,148,135** | 42,014 | 1.393 s | **309.1×** |
| Darwin → bootstrap | 272.7 s | 22,168,503 | **0.08** | 15,841 | 0 | < 0.25 s (poll) | ≥ 1,090× (resolution-limited) |
| bootstrap → stop | 341.4 s | 72,749,294 | 0.21 | 456,792 | 3 | n/a (TCG goes to panic) | n/a |
| total to bootstrap | 1,421.0 s | 785,164,879 | 0.55 | 47,891,007 | 75,230 | 8.395 s | **169.3×** |

Observations:

- The engine runs this workload **entirely in the P2 interpreter**; the JIT counter
  never leaves 42 instructions, i.e. effectively zero. Any JIT work is a whole-path
  lever, not an incremental one.
- MMU walks are **not uniform**: 44.1 M of 48.3 M walks (91.3 %) occur in the
  jumping→Darwin window (~102.5 k walks/s, one walk per 5.6 guest instructions).
  Boot-to-loader has only 2.9 M and post-bootstrap phases are small.
- IRQs are similarly concentrated: 42.0 k of 75.2 k in the jumping→Darwin window.
- Darwin→bootstrap executes only 22.2 M instructions in 272.7 s (**0.08 MIPS**): the
  cost is dominated by stalls/timer waits, not instruction dispatch.
- The split of wall time is: pre-loader firmware **31.5 %**, jumping→Darwin **24.4 %**,
  bootstrap→stop **19.4 %**, Darwin→bootstrap **15.5 %**, loader→jumping **9.2 %**.

## 5. Top-3 stages and candidate improvements

1. **Firmware/DXE before loader (554.9 s, 82.6×; 370 M insns at 0.67 MIPS).**
   It is pure P2 dispatch of EDK2 code. Candidate: enable the existing JIT for
   firmware/kernel blocks (P3 JIT-MMU path) or at least a JIT fast path for the
   dispatch hot blocks; the data says JIT is currently unused, so this is the
   single largest structural lever.
2. **Kernel early path, jumping→Darwin (430.5 s, 309×; 249 M insns, 44.1 M MMU walks,
   42 k IRQs).** Candidate: soft-TLB/JIT-MMU fast path (P3 design) to cut the 44 M
   walks, plus IRQ delivery batching (the engine pays per-IRQ handler/dispatch cost
   42 k times in this window). The measured walk frequency (1 per 5.6 insns) makes
   this the best-defined memory lever.
3. **Darwin→bootstrap + bootstrap→stop (614.1 s total, 96.6 % of it at 0.08–0.21 MIPS).**
   Candidate: model WFI/timer idle instead of busy-spinning (the guest waits are
   executing as dispatch), and reduce per-IRQ overhead; these phases are
   stall-bound rather than instruction-bound, so JIT alone will not fix them.

Secondary candidates: P2 opcode-dispatch inlining for the observed hot PCs
(e.g. `0x4793b7e0`, `0x47ff0xxx` early, kernel `0xfffffff007451d20` at stop), and
avoiding the 2.9 M MMU walks in the pre-loader phase.

## 6. Artifacts and limitations

- Logs: `/data3/xlt-logs/t218/` — `serial-tcg.log`, `serial-xlt.log`, `xlt-stderr.log`
  (heartbeats), `xlt/markers.tsv`, `bench-xlt-a1.log`/`bench-xlt-a2.log`,
  `attempts.tsv`, `phase-table.txt`. Harness scripts:
  `/data2/xlt-work/t218/{tswrap.py,cmd-tcg.txt,cmd-xlt.txt,run_with_retry.sh,analyze2.py}`.
- Reporting shot: `reports/xlt-p25-perf-attrib.md` (this file; scratch, not committed).
- Limitations: single successful xlt run (the 7G flake rate is real: 2 of 4 recent
  attempts died before or during BDS); host load 7–9 and teammate QEMU/builds present,
  so absolute wall times are inflated relative to the 486.96 s TCG baseline; TCG
  marker resolution is the 0.25 s poll (Darwin/pmap/bootstrap share a poll); endpoint
  mismatch (TCG runs to the launchd panic, xlt stops at MLA on `8236bab`), so only
  the shared ladder is multiplied.
