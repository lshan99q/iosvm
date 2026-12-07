# xlt P3.3 7G gate measurement — blocked by the default JIT path

Status: **FAIL (blocked, no gate verdict)** — the P3.3 default configuration
(`XLT_JIT_MMU=1`, `jit_mmu` default per `xlt/src/p2.cpp:2203-2210`) executes the
7G EDK2 boot at ~2.2 k guest instructions/s and never gets past the UEFI banner;
the task's success criterion (reach `pmap_startup` or later with no engine trap)
cannot be measured on this build. The P2 interpreter path (`XLT_JIT_MMU=0`) runs
normally (~0.69 MIPS early). Full details and controls below.

No engine code was changed; scratch tree `/data2/xlt-work/t232/`, logs
`/data3/xlt-logs/t232/`.

## Build identity

Clean snapshot `git archive 822fb55` (10 files +3120/−145, P3 merge):

| item | value |
|---|---|
| xlt build | 18.97 s, `xlt/build/xlt` 12,685,632 B sha256 `745dddcd…` (t231 in-tree binary `f38036f8…` differs only by build path/DWARF) |
| `make -C xlt test` | 29/29 PASS, 28.76 s |
| QEMU | rebuilt in `/data2/xlt-work/t232/qemu` (pristine 8.2.2 + patches, dtc/keycodemapdb vendored); 1971/1971 targets, 182.83 s; binary 114,417,032 B sha256 `b7a9e52a…`, `VERSION 8.2.2` |

## Guest recipe (7G xlt)

```
XLT_CACHE_STATS=1 XLT_HB=1 XLT_IRQ_LIFE=1 XLT_TRACE_LIMIT=0 \
  qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=…/efi64.fd \
  -drive if=pflash,format=raw,file=…/vars-xlt.fd \
  -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=…/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -monitor none -no-reboot \
  -serial file:serial-xlt.log -qmp unix:qmp-xlt.sock,server,nowait
```

Runner `/data2/xlt-work/t232/run_t232.sh` wraps the P3.3 `xlt/qemu/p2/bench.sh`
with fresh vars per attempt and the t218 flake retry policy (`Pool.c(484)`,
`DxeMain.c(567)`, `Pool.c(710)`). Driver `tswrap.py` timestamps every stderr line.

## TCG reference (same assets, 7G, `-M virt,gic-version=3`, tb-size=1536)

| metric | value |
|---|---|
| rc / wall | 0 / **15.86 s** (host load 8–9) |
| serial | 33,515 B sha256 `38a920a77a1e0e674dbfe541877dd745f0a1364710c18de776684f822eb39e5e` |
| `jumping to f745d4a8` | line 43 |
| Darwin Kernel | line 44 |
| `pmap_startup()` init/release | line 45 (29,370 µs) |
| `vm_page_bootstrap` | line 47 (110,393 free / 159,943 wired pages) |
| MAC Framework | line 113 |
| panic (launchd exec errno 8) | line 135 |
| Stackshot / END OF LOG | lines 196 / 213→tail |

The TCG run reaches the same `pmap_startup`/Darwin markers as the P3.3 gate wants,
in ~16 s under load; t133/t203 measured 8.9–10.06 s on a quieter host.

## xlt results

### Default P3.3 mode (JIT, `XLT_JIT_MMU` unset)

Attempt 1 included `-d int` (to try to count IRQs); attempt 2 was identical
without `-d int` (xlt accel ignores `-d` anyway — no exception lines appeared).

| run | wall observed | guest insns | rate | serial | markers |
|---|---|---|---|---|---|
| attempt 1 | 105 s (manual abort) | 237,096 | ~2.2 kIPS | 78 B (UEFI banner only) | none |
| attempt 2 | 313 s (manual abort for controls) | 714,825 | ~2.28 kIPS | 78 B | none |

Heartbeat PC wanders in `0x00013280`/`0x00011dfc` then `0x004771xxxx`; the
instruction counter grows linearly (~2.2–2.3 k/s) with no serial progress. To
reach the TCG-equivalent `pmap_startup` would need >10^5 s, far beyond 2700 s.

### Controls (diagnosis, short aborts)

| control | env | rate | serial |
|---|---|---|---|
| P2 interpreter, 7G | `XLT_JIT_MMU=0` | **694 kIPS** at t=81 s (56,184,758 insns) | 78 B banner, same early phase but normal speed |
| JIT, no `XLT_CACHE_STATS` | default minus stats | 2.25 kIPS (267,923 @118.9 s) | 78 B |
| JIT, SoftTLB off | `XLT_SOFTTLB=0` | 2.44 kIPS (95,740 @39.3 s) | 78 B |
| JIT, fast compile | `XLT_OPT=1` | 0.79 kIPS (27,090 @34.3 s) | 78 B |
| JIT, 2G instead of 7G | default | 2.14 kIPS (80,175 @37.4 s) | 78 B |
| JIT, no env at all | — | banner at 35 s, no further output | 78 B |

So the slowness is not SoftTLB accounting, not `XLT_CACHE_STATS`, not the 7G
size, and not the TCG `-d int` switch: it is the default JIT code path itself.
The P2 path is ~300× faster on the same binary and reaches normal early-boot
state.

## Why the required metrics could not be captured

- Engine `xlt: cache lookups=…` stats are printed only when `LibXlt::run()`
  returns (halt/exit) — `engine.cpp:343`; a 7G boot that never halts cannot
  report `stlb_hits/misses/flushes`, `opt+jit` share or MMU walks. A periodic or
  SIGTERM dump is missing.
- `-d int` produces no exception log under the xlt accel, so the IRQ count
  requested by the task cannot be obtained through that route either.
- `XLT_STOP_PC` did not stop the xlt-accel run at the requested PC in this
  firmware phase (heartbeats continued), so we could not force a stats dump
  mid-run.

## Suspect path for code2

- `LibXlt::run()` (xlt/src/libxlt.cpp:366-660): fast direct-mapped `dc` dispatch
  requires `slot.pc == pc && slot.mmu == mmu_now`; the P3 keyed cache key is
  `(va, pa, code_epoch, mmu_mode)` with epoch reclamation
  (`libxlt.cpp:442-461`).
- `code_epoch` is bumped by `IC IALLU` (`p2_ic_invalidate`, xlt/src/p2.cpp:2516)
  and by `TLBI` (`xlt/src/p2.cpp:4159`). If the firmware's early cache-maintenance
  or MMU-setup loops execute these often (or if the `pa`/`mmu_mode` components of
  the key flap), every dispatch misses and LLVM recompiles a cold block —
  consistent with ~0.4 ms per dispatched block and linear 2.2 kIPS.
- Suggested next steps: add periodic (or `XLT_JIT_DEBUG`) dump of
  `lookups/l1/l2/misses/recompiles/epoch_flushes/live_modules` and translation
  time; log the `BlockKey` on miss for the first N dispatches; consider routing
  cold/never-repeating blocks (or pre-MMU SEC code) to the P2 interpreter until
  the block repeats, i.e. the tiered design's threshold should apply before the
  first expensive compile.

## Comparison with expectations

| run | wall | notes |
|---|---|---|
| TCG (this run) | 15.86 s | load 8–9; reaches panic/Stackshot |
| t218 P2 baseline (pre-P3) | 1,762.8 s | 48.3M PTW walks, 0.474 MIPS avg, reaches Darwin/vm_page |
| P3.3 default JIT (this build) | not measurable | ~2.2 kIPS, stalls before BDS |
| P3.3 P2 fallback (`XLT_JIT_MMU=0`) | aborted at 166 s | 109,806,940 insns ≈ 0.66 MIPS early (controlA: 56.2M insns in 81 s); no full-boot number |

## Verdict

**FAIL / blocked.** The P3.3 default configuration cannot be gated: it is
~300× slower than the P2 interpreter on the exact 7G recipe, prints no markers,
and provides no cache statistics before halting. The requested PASS conditions
(≥3 fresh 7G runs reaching `pmap_startup`+, no engine trap) are unmet. Recommend
code2 treat the default JIT cold-boot dispatch path as a blocker before any
P3.3 gate run; an interim gate measurement can be produced with
`XLT_JIT_MMU=0` (P2 path, t218-class numbers) after code2 confirms that is an
acceptable proxy.

## Artifacts

- `/data3/xlt-logs/t232/` — `run_t232.sh`/`attempts.*`, `serial-xlt.log` +
  `xlt-stderr.log` per attempt, controls (`controlA`, `controlB`, `controlC`,
  `controlE`, `opt1`, `trace13280`, `ctl-noenv`, `fallback-p2`), TCG reference
  (`tcg/serial.log`, sha above).
- Build tree `/data2/xlt-work/t232/verify`, QEMU `/data2/xlt-work/t232/qemu`.
