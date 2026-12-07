# xlt P3.3 7G rerun after the JIT-MMU fixes (b93cf17)

SPDX-License-Identifier: MIT

## Purpose and identity

Rerun of t232 after code3's P3 fixes (`a3c0430` per-page IC IVAU, `b7b2db9`
lightweight hot-tier pipeline, `b93cf17` timer rearm). Attempt 1 of this task
had failed on `822fb55` with the default JIT path at ~2.2 kIPS; this run tests
the same gate criterion on the fixed HEAD.

- Snapshot: `git archive b93cf17` → `/data2/xlt-work/t232-rerun/verify` (clean)
- xlt: 12,928,592 B sha256 `ed2c7f07116131b99cb77ecfc4e5a31f732503307147a25a43dde21d98068fb6`
  (build 18.49 s; 163 warnings, all from LLVM headers; `make test` 29/29, 32.23 s)
- QEMU: rebuilt clean from pristine 8.2.2 + repo patches, 1971/1971 targets,
  114,612,184 B sha256 `21f1ddab2d5d2ea5b859c962fba0bcf314ddf31d29c0e56b9ce255ce0ffbd04f`
- libxlt.a: sha256 `4ef13670e09654519d4497d4bae2282d50da3021e37b34a27a702afe863f8b20`
- Assets: 64M pflash `efi64.fd`, fresh `vars-base.fd`, ESP
  `/data2/xlt-work/t133/esp` (XNULOADER), payload@0xF0000000
  (`/data3/xlt-work/p2-fixtures/boot/images/payload.bin`, 19,969,368 B)

## Command

```sh
XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_IRQ_LIFE=1 XLT_TRACE_LIMIT=0 \
  qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=efi64.fd \
  -drive if=pflash,format=raw,file=<fresh vars.fd> \
  -drive file=fat:rw:<esp>,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=payload.bin,addr=0xF0000000,force-raw=on \
  -display none -monitor none -no-reboot \
  -serial file:serial-xlt.log -qmp unix:qmp-xlt.sock,server,nowait
```

Default config (JIT-MMU on). Wrapped by `xlt/qemu/p2/bench.sh --timeout 2700
--label t232-rerun`, fresh vars, no flake retry needed (attempt 1 clean).
Artifacts: `/data3/xlt-logs/t232-rerun/` (`serial-xlt.log`, `xlt-stderr.log`,
`bench-a1.log`, `attempts.tsv`).

## Result

| field | value |
| --- | --- |
| rc | 0 (guest panic → reset exit; bench rc 0) |
| wall | **161.645 s** |
| serial | 10,085 B sha256 `e3cc88269efc67b1854bcef5148c1017359039bc379a75ccc8a75e623e613192` |
| guest time | 134.945 s (`XLTPCDUMP`) |
| instructions | 624,005,014 → **4.625 MIPS** whole run |
| execution kind | `kind=jit` throughout; `p2_steps=9,692` (0.0016 %), no engine trap |
| home screen | not reached (kernel panic before BSD/launchd) |

Markers (bench offsets/elapsed):

| marker | offset | elapsed |
| --- | --- | --- |
| `loader` / XNULOADER | 1,659 B | 101.405 s |
| `jumping to f745d4a8` | 2,948 B | 104.201 s |
| `Darwin Kernel` | 2,969 B | 116.990 s |
| `pmap_startup` | 3,208 B | 121.156 s |
| guest panic `vm_kern.c:1259 Assertion failed: pe_result == KERN_SUCCESS` | ~4.2 KB | after pmap |
| END OF LOG | 10,085 B | — |

The kernel reaches `pmap_startup` (`init/release time: 512658 microsec`) and then
panics at `vm_kern.c:1259` (caller `0xfffffff007aed1c0`), i.e. the known issue
tracked by t238. Per captain's instruction this is recorded as-is and does not
change the run's own criterion ("at least pmap_startup, no engine trap").

## XLTCACHE (periodic, `XLT_STATS_INTERVAL=10`)

Last interval before the panic:

```
t=130.371 pc=fffffff0074391ac
lookups=25464894 l1_hits=25447932 l2_hits=5423 misses=11539
recompiles=168 promotes=2157 epoch_flushes=3 live=2397 reclaimed=11299
translate_ns=6214648120 opt_jit_ns=105922697327
softtlb_hits=147924169 softtlb_misses=1611748 fills=125839 flushes=23524
ptw=187684 p2_steps=9692 sync_faults=0
```

- L1 hit rate **99.93 %** (25.45M lookups, 11.5k misses), L2 contributes 5.4k,
  0 initial recompiles; recompiles rise from 6 at t=110 to 168 at t=130 after
  the first `epoch_flushes` (3 total), consistent with ORC reclamation
  (`reclaimed=11299`).
- SoftTLB: 147.9M hits / 1.61M misses (**98.92 %**), 125.8k fills, 23.5k flushes.
- PTW walks 187,684 for 7G (t218: 48.3M → ~257× fewer).
- No `sync_faults`; no engine trap/unsupported-instruction lines.

## Comparison

| run | wall | MIPS | notes |
| --- | --- | --- | --- |
| t232 attempt 1, 822fb55, default JIT | — (stopped at 313 s, 0.71M insns) | ~0.0023 | 2.2 kIPS, no markers |
| t218 P2 reference | 1,762.8 s | 0.474 | 48.3M PTW, stopped at unsupported MLA |
| **this run, b93cf17, default JIT** | **161.645 s** | **4.625** | pmap_startup reached, vm_kern panic |
| TCG 8.2.2 same assets | 15.86 s | — | full ladder to launchd panic |

- Wall speedup vs P2: **10.90×** (1762.8 / 161.645); instruction rate 9.76×.
- Remaining gap vs TCG: **10.19×** (161.645 / 15.86), down from ~150× in P2.
- code3's estimate (132 s / 4.59 MIPS) is consistent: we measured 4.625 MIPS and
  pmap_startup at 121.2 s; the extra wall is boot + post-pmap panic/serial.

## Gate verdict for this criterion

- **PASS** for "default JIT 7G reaches at least `pmap_startup` with no engine
  trap". The run stops at the known guest `vm_kern.c:1259` panic (t238), which
  is recorded but does not invalidate this criterion.
- This does not claim the full ladder (launchd/home), which remains blocked by
  the guest panic and by t238.
- No flake; host load 10.4 at start (shared host), one exp 7G only.

## Follow-ups

- t238: `vm_kern.c:1259` bug after pmap_startup (kernel-side mapping/return).
- Optional: re-run after t238 lands to measure the full ladder on the JIT path;
  expect further wall reduction once the panic path is fixed.
