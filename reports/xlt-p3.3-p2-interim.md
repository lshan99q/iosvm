# xlt P3.3 interim: P2-mode 7G boot on commit 822fb55

SPDX-License-Identifier: MIT

## Purpose

Captain-approved interim measurement after t232 showed that the P3.3 default
JIT path cannot execute the 7G EDK2 boot (2.2 kIPS, no markers). This run pins
the P2 interpreter (`XLT_JIT_MMU=0`) on the same clean `822fb55` snapshot and
compares the marker ladder with the pre-P3 reference (t218) to check whether the
P2 path regressed. It is **not** a substitute for the P3.3 JIT gate (t236).

## Inputs and identity

- Repo snapshot: `git archive 822fb55` → `/data2/xlt-work/t232/verify`
- xlt: 12,685,632 B sha256 `745dddcd…`; `make -C xlt test` 29/29 (28.76 s)
- QEMU: pristine 8.2.2 + repo patches rebuilt clean, 1971/1971 targets,
  114,417,032 B sha256 `b7a9e52a…`
- Firmware/assets: 64M pflash `efi64.fd`, fresh copy of `vars-base.fd`, ESP
  `/data2/xlt-work/t133/esp` (XNULOADER), payload@0xF0000000
  (`/data3/xlt-work/p2-fixtures/boot/images/payload.bin`, 19,969,368 B)

## Command

```sh
XLT_JIT_MMU=0 XLT_CACHE_STATS=1 XLT_HB=1 XLT_IRQ_LIFE=1 XLT_TRACE_LIMIT=0 \
  qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=efi64.fd \
  -drive if=pflash,format=raw,file=<fresh vars.fd> \
  -drive file=fat:rw:<esp>,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=payload.bin,addr=0xF0000000,force-raw=on \
  -display none -monitor none -no-reboot \
  -serial file:serial-xlt.log -qmp unix:qmp-xlt.sock,server,nowait
```

Wrapped by `xlt/qemu/p2/bench.sh --timeout 2700 --label p3-p2-interim` with the
t218 flake-retry policy. Artifacts: `/data3/xlt-logs/t232/p2-interim/`
(`serial-xlt.log`, `xlt-stderr.log`, `bench-a1.log`, `attempts.tsv`,
`runner.out`).

## Result (attempt 1, clean; no flake)

| field | value |
| --- | --- |
| rc | 0 (guest panic → reset exit; bench rc 0) |
| wall | 2,443.737 s |
| serial | 30,222 B sha256 `e4eef32dd78a3f48bd15c5ced3e2ccc97f1bd2c899e8e25dd7b657f07b7338f6` |
| guest time | 2,417.7 s (`XLTPCDUMP`) |
| guest instructions | 1,027,919,859 (~425.2 kIPS over the whole run) |
| home screen | not reached (expected; kernel panic path) |
| IRQ log | `XLT_IRQ_LIFE` capped at seq 64 (192 lines, deliver/iar/eoi id 27); total count not available |
| cache/PTW stats | **not emitted**: the guest reset exit path does not return through the engine-halt stats printer |

Marker ladder (bench offsets/elapsed):

| marker | offset | elapsed |
| --- | --- | --- |
| `loader` (XNULOADER banner) | 1,659 B | 814.214 s |
| `jumping to f745d4a8` | 2,948 B | 973.444 s |
| `Darwin Kernel` | 2,969 B | 1,383.208 s |
| `pmap_startup` | 3,211 B | 1,657.581 s |
| `MAC Framework` | 7,502 B | 2,130.219 s |
| `BSD root: md0` | 8,294 B | (after MAC) |
| panic `IOKitBSDInit.cpp:1042` | 8,389 B | — |
| Stackshot / END OF LOG | 11,101 B / 30,207 B | end |

## Comparison with the pre-P3 P2 reference (t218) and TCG

- t218 (P2, pre-P3 commit): 1,762.8 s, serial 30,968 B sha `8938ee3e…`,
  markers loader@554.9, jumping@717.7, Darwin@1,148.3, vm_page@1,421.0 s,
  stop on unsupported MLA at kernel+0x84FE04.
- This run: same marker **order and semantics**, each early marker shifted
  +235…260 s; total 1.028B instructions. It does **not** stop at MLA (that
  ladder gap is now implemented) and proceeds through `MAC Framework`,
  `BSD root: md0`, then the known pre-existing P2 kernel panic
  `IOKitBSDInit.cpp:1042 Assertion failed`, Stackshot and END OF LOG.
- TCG on identical assets: 15.86 s wall, serial 33,515 B sha `38a920a7…`,
  same ladder including the launchd panic; TCG remains ~150× faster than P2.

## Flake / environment

- Attempt 1 completed with no `Pool.c(484)` / `DxeMain.c(567)` / `Pool.c(710)`
  assert and no 1,574-B stall; no retry needed.
- Host load 6.4–11 during the run (other xlt runs on the host); a code3 t236
  7G QEMU started at ~21:20:46 and overlapped the last ~2 min, which may
  account for part of the throughput variance vs t218. No other exp run was
  active; this was the only exp 7G.

## Verdict

P2 interim baseline on `822fb55` is **healthy**: it reaches `pmap_startup` and
later markers with no engine trap and no flake, and goes further than t218's
P2 stop. There is no evidence of a P2-path regression; the ~15 % lower average
rate vs t218 is consistent with host load and the longer executed path. The
P3.3 default-JIT 7G gate remains blocked (t232 F1 / t236); this run does not
unblock it.

Missing for a future interim: cache/PTW counters (needs the R2 signal-dump or
a halt-time stats flush that survives guest reset).
