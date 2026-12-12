# xlt P2.5 — first 12G / -smp 4 boot against the TCG home-screen baseline

Task t307. One full fresh xlt run of the t306 12G recipe; TCG baseline t306
(loader +8s, darwin +10s, pages +10s, mac +12s, lsd +90s, frames +642s,
home +776s, serial 543,575 B sha `c8e65eca…`, lit 0.4325).
**Verdict: xlt reaches Darwin + MAC Framework (+68s) and dies in early
`bsd_init` at secondary-CPU startup with a nested panic; no lsd/frames/home.**

## Setup (single instance)

- `pgrep -a qemu` before the run: only the unrelated libvirt `win2022` x86 QEMU;
  no other aarch64 7G/12G. Host load 7.80/8.25/8.96 → 9.02/8.82/9.12.
- `boot12g.sh` copy (`/data3/xlt-work/t307/boot12g-xlt.sh`):
  `-M xlt -accel xlt -smp 4 -m 12G`, QEMU `823aad7` build
  (`/data3/xlt-work/t298/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`,
  sha256 `3aa7679e…`), same payload/efi/vars/ramfb/ESP as TCG, fresh 12 GiB
  sparse RAM image from pristine `system.apfs`
  (APFS region sha256 `3c5c530070562f0a…` verified before boot).
- Prep note (F1): the stock t306 ESP has no `startup.nsh`, and xlt `-M xlt` does
  not expose the ESP as the `Boot0001 "UEFI Misc Device"` option that TCG gets —
  xlt boots to the EFI Internal Shell instead. A scratch ESP copy with
  `startup.nsh` = `fs0:\EFI\BOOT\BOOTAA64.EFI` was used (same BOOTAA64.EFI
  sha `90635665…`); TCG's own path uses the boot option directly.

## Run result

- Duration 95 s (`boot.sh`), rc from harness FAIL, `qemu.err` empty (no engine
  trap, no rc70, no guest-MMIO).
- Serial: **22,636 B, sha256 `63835bfbdccae6c7f7ee5f1c598b700f12e569f30cf9c1ba42315b74a7401828`**;
  last write 06:29:58, then END OF LOG.
- Markers vs TCG baseline:

| marker | TCG 12G | xlt 12G | delta |
|---|---|---|---|
| loader | +8 s | **+40 s** | 5.0× |
| darwin | +10 s | **+44 s** | 4.4× |
| pages | +10 s | **+46 s** | — |
| mac | +12 s | **+68 s** | 5.7× |
| lsd | +90 s | **FAIL** | — |
| frames | +642 s | **FAIL** | — |
| home | +776 s | **FAIL** | — |

- Screenshot: none in this run (boot.sh captures at frames/home; never reached).
  A manual QMP screendump during the Shell phase returned **800×600**, lit
  fraction 0.0235 (`shot-now-abortedrun.ppm`, sha `50f8…`), i.e. ramfb is alive;
  there is no UI milestone to measure.
- `THE KERNEL LEFT CORE 1 RUNNING (the firmware says 0): restart before running
  another` / `kernel returned: log at f7bb4dc0, 13668 bytes` followed the panic.
- 0 `uaddlp`, 0 guest-MMIO/rc70, 0 `Synchronous Exception` lines.

## First error and failure chain

Kernel log (dumped into serial, 200 lines) ends:

```
[403522.820335]: cpu_start() cpu: 0
[403522.849626]: cpu_start() cpu: 1
[403522.898171]: cpu_signal failed in DebuggerXCallEnter
[403522.952675]: cpu_signal failed in DebuggerXCallEnter
[403522.971646]: cpu_signal failed in DebuggerXCallEnter
--- panic buffer ---
Nested panic detected - entry count: 2 panic_caller: 0xfffffff007305100
Nested panic detected - entry count: 3 panic_caller: 0xfffffff00742454c
Nested panic detected - entry count: 4 panic_caller: 0xfffffff00742454c
Nested panic count exceeds limit 88, machine will reset or spin
```

- First error: **`cpu_signal failed in DebuggerXCallEnter` ×3**, right after
  `cpu_start() cpu: 1`, in early `bsd_init` (after `setconf`).
- `0xfffffff007305100` = `_thread_invoke + 0x570`; `0xfffffff00742454c` =
  `__cnputs` (the nested-panic printer). 11 `Nested panic`/`cpu_signal` lines
  total; kernel log buffer 13,668 B.
- Kernel then returns to XNULOADER with: `psci: cpu 1 did not stop: it is left
  running` ×2, `THE KERNEL LEFT CORE 1 RUNNING (the firmware says 0)`.

## Interpretation / fix points

1. **PSCI CPU_OFF / secondary stop is not honored** (`psci: cpu 1 did not stop`):
   the kernel asks cpu1 to power down; the engine leaves it running, so the
   firmware/engine view ("0") and kernel view (running) diverge and the panic
   path cannot complete. Implement CPU_OFF (park the secondary vCPU and report
   success) and re-test.
2. **Cross-CPU debugger signal (IPI) fails** (`cpu_signal failed in
   DebuggerXCallEnter`): delivering the debugger XCall to a secondary vCPU
   (SGI/CPU signal) does not complete. Check SGI kick + WFI/WFE wakeup path for
   secondaries.
3. **ESP boot option (F1)**: xlt `-M xlt` does not create the
   `Boot0001 "UEFI Misc Device"` option from the virtio-blk ESP that TCG does;
   without `startup.nsh` the guest lands in the EFI Shell. This is a separate,
   non-SMP integration gap (the 7G recipes sidestep it with `startup.nsh`).
4. `frames`/`home` and thus a real screenshot need the SMP path fixed first;
   the ramfb device itself works (800×600 test above).

## Comparison summary

| metric | TCG 12G (t306) | xlt 12G (this run) |
|---|---|---|
| result | home screen PASS | FAIL at `bsd_init` CPU start |
| serial | 543,575 B `c8e65eca…` | 22,636 B `63835bfb…` |
| last marker | home +776 s | mac +68 s |
| panic | none | nested panic; cpu1 left running |
| screen | 299,200 B lit 0.4325 | no frame; Shell 800×600 lit 0.0235 |

## Artifacts

`/data3/xlt-logs/t307/xlt-12g2/` (`serial.log`, `qemu.err`, `command.txt`,
`vars.fd`, `ram12g-fresh.img`), `run2.out` (harness summary),
`monitor2.tsv` (serial growth + load), `env-pre.txt`;
scratch ESP and script `/data3/xlt-work/t307/`.
