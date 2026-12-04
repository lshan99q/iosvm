# TCG console-handoff reference for the P2.4 DEBUG firmware (t95)

Scope: t95 reference capture only. No engine, machine or repo code is changed by
this report; all scratch material is under `/home/lshan/xlt/t95/`.

## 1. Inputs

| item | value |
| --- | --- |
| DEBUG firmware | `/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd`, 67,108,864 B, sha256 `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11` |
| vars seed | `/home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd` (copied per run) |
| ESP | `/home/lshan/xlt/t95/esp`: `EFI/BOOT/BOOTAA64.EFI` 70,656 B sha256 `90635665281d979de65cc178bb20b409a54ab395d1a0ac0f6d533090b489643a` (XNULOADER), `EFI/hakios/payload.bin` 25,601,640 B; added `startup.nsh` 28 B = `fs0:\EFI\BOOT\BOOTAA64.EFI` |
| payload | `/home/lshan/xlt/p2-fixtures/boot/images/payload.bin`, 19,969,368 B, sha256 `74a987b8e6f9f3aec34129f2801463669c287683e4c565403736ad9f1198d9c6` (loader_return_after=1440) |
| DTB | `/tmp/t61/xlt.dtb` |

Command (TCG; `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`):

```sh
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 \
  -cpu cortex-a76 -smp 1 -m 12G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=t95/varsN.fd \
  -drive file=fat:rw:/home/lshan/xlt/t95/esp,if=none,id=esp0 -device virtio-blk-device,drive=esp0 \
  -device loader,file=/home/lshan/xlt/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
  -dtb /tmp/t61/xlt.dtb -display none -serial file:t95/tcg.serial -monitor none -no-reboot
```

A firmware-only control run is identical minus the ESP drive, the loader device
and `-net none` is kept; it reaches the shell prompt on the pflash shell.

## 2. Reference serials

| run | bytes | sha256 | wall |
| --- | --- | --- | --- |
| full ESP boot (v2) | 57,321 | `dba4125a50c81eedd67a81d91415413cf8c07e19cc4ed6991cc5e1b671f30fd4` | 8.2 s |
| ESP boot (v1, early version) | 32,445 | `cb845f6a2d8815242d425dc1a96e71d3b97539c20e4c2432e04183ca00974b60` | 7.9 s |
| firmware-only shell | 26,403 | `86f07d0602f7f27e5cd35aa2f1d156bb13a70415c65c7d34ce2fe3c5cfc3e248` | 10.9 s |

The v1/v2 difference is only tail extent (v2 captured the kernel log to
`== END OF LOG ==`); the console-handoff prefix is identical.

### Marker ladder (offset / end / elapsed)

| marker | offset | end | elapsed |
| --- | --- | --- | --- |
| first `Loading driver` | 3,474 | 3,550 | 0.383 s |
| console clear #4 (4th `ESC[2J`) | 24,889 | 24,935 | 0.664 s |
| `[Bds]Booting UEFI Misc Device` | 24,947 | 24,978 | 5.765 s |
| `BdsDxe:` banner | 24,978 | 25,089 | 5.803 s |
| `== XNULOADER v3 ==` | 25,318 | 25,338 | 5.805 s |
| `Darwin Kernel Version` | 26,628 | 26,768 | 6.853 s |
| `vm_page_bootstrap` | 26,866 | 26,961 | 6.92 s |
| `MAC Framework successfully` | 31,163 | 31,203 | 7.222 s |
| `== END OF LOG ==` | — | 57,321 | ~8.2 s |

Firmware-only control: 4 clears complete at 0.746 s, `BdsDxe:` at 5.847 s,
`UEFI Interactive Shell` at 5.867 s, `Shell>` at 10.878 s — the same ~5.1 s
silence before the banner, with no ESP and no virtio-blk device.

## 3. Exact strings after the console clears

```
[Bds]Booting UEFI Misc Device
BdsDxe: loading Boot0001 "UEFI Misc Device" from VenHw(837DCA9E-E874-4D82-B29A-23FE0E23D1E2,003E000A00000000)
Loading driver at 0x000A1000000 EntryPoint=0x000A1002148
Loading driver at 0x000A1000000 EntryPoint=0x000A1002148
BdsDxe: starting Boot0001 "UEFI Misc Device" from VenHw(837DCA9E-E874-4D82-B29A-23FE0E23D1E2,003E000A00000000)
== XNULOADER v3 ==
hello hakios-kernel!
kernel.ver=2.1.13-hakios-darwin22.5-g65fcd7e7-dirty
CurrentEL=1 MIDR=414fd0b1 MMFR0=101122 CNTFRQ=62500000 image=a1000000
platform qemu-virt
kernel loaded at pa f7004000..f82f8000
ramdisk at pa f82f8000
resident image at pa fc000000 size 93a04000: it is the root (md0), the payload ramdisk is md1
jumping to f745d4a8
Darwin Kernel Version ...
pmap_startup ...
vm_page_bootstrap: 232789 free pages, 160427 wired pages ...
```

The ESP boot entry (`UEFI Misc Device`, VenHw of the virtio-blk device) is
resolved only *after* the 5.1 s gap; the loader then maps the payload at
0xA1000000 and jumps to the kernel.

## 4. The 5.1 s handoff gap is a WFI-idle timer wait

Serial size is pinned at 24,947 B from t=0.664 s to t=5.765 s. QMP
`info registers` samples in the gap:

| t (s) | PC |
| --- | --- |
| 0.785 | `0x000000033fe0ad3c` |
| 1.335 | `0x000000033fd35204` |
| 1.885 | `0x000000033fd35204` |
| 2.465 | `0x000000033fd35204` |
| 3.015 | `0x000000033fd35204` |
| 3.566 | `0x000000033fd35204` |
| 4.146 | `0x000000033fd35204` |
| 4.725 | `0x000000033fd35204` |
| 5.305 | `0x000000033fd35204` |
| 5.884 | `0x000000033fce5f64` |
| 6.464 | `0x00000000a1005504` (XNULOADER) |
| 7.043 | `0xfffffff00742d37c` (kernel VA) |

A QMP `pmemsave` of `0x33fd34000` (2 KiB, `/home/lshan/xlt/t95/loop.bin`) shows
the sampled address as the tail of a routine:

```
33fd35200: d503207f  wfi
33fd35204: d65f03c0  ret
33fd35208: d5384241  mrs x1, currentel     ; exception-report dump follows
```

So during the whole gap the guest is parked in `wfi` inside a timer-driven
wait; the sampled PC is the instruction after the WFI (QEMU reports the
post-WFI PC while halted). The wait is host-time-consistent and is identical
without ESP/virtio-blk, so it is not device enumeration.

## 5. Why xlt stalls in this window: CNTPCT_EL0 is not implemented

TCG's timer/stall waits (EDK2 `ArmGenericTimerCounterLib`/`TimerLib` paths) read
`CNTPCT_EL0`. A minimal probe (`/home/lshan/xlt/t95/cntprobe/cntprobe.elf`,
72,728 B, sha256 `07de373184ea04fd8af1098c0f59deea62c639b1a104de5f7934ebe58f896a24`)
reads `CNTFRQ_EL0`, then `CNTPCT_EL0`/`CNTVCT_EL0` twice around a fixed spin:

| engine | cntfrq | cntpct0 -> cntpct1 | cntvct0 -> cntvct1 | verdict |
| --- | --- | --- | --- | --- |
| TCG (`-M virt -accel tcg`) | 0x3b9aca0 | 0x19f62 -> 0x73a3c5 | 0x1a104 -> 0x73a53c | both advance |
| xlt (`xlt run`, and `-M xlt -accel xlt`) | 0x3b9aca0 | 0x0 -> 0x0 | 0x2cb696094ad -> 0x2cb69826443 | `cntpct-static` |

Engine source: `xlt/src/p2.cpp` (clean snapshot `1b4d96a`) `sysreg_read` handles
`0xdf00` (`CNTFRQ_EL0`) and `0xdf02` (`CNTVCT_EL0`) at p2.cpp:1322-1325 but has
**no case for `0xdf01` (`CNTPCT_EL0`)**, so the default return is 0. Every
firmware wait built on `CNTPCT_EL0` therefore never advances, and the guest
spins in the wait that TCG completes after 5.1 s.

## 6. Verdict for t94

- TCG reference: console clears at 0.664 s, 5.1 s WFI-idle timer wait, then
  `[Bds]Booting UEFI Misc Device` (ESP boot option) -> `BdsDxe` banner ->
  XNULOADER -> kernel (`Darwin Kernel Version`, `vm_page_bootstrap`,
  `MAC Framework`, stackshot/end of log) by ~7.2-8.2 s.
- The handoff gap does not depend on the ESP or virtio-blk; it is a timer wait.
- xlt's silent stall immediately after the clears is consistent with the now
  proven `CNTPCT_EL0` gap: add the `0xdf01` read (same 62.5 MHz clock as
  `CNTVCT_EL0`) in `xlt/src/p2.cpp:1322-1330`; blocking `WFI` semantics (t30 F2)
  is the secondary item.
- Expected xlt progression once fixed: the same `[Bds]Booting`/`BdsDxe:` strings
  and the ladder above; the next diffs after that are FP/SIMD (t89) and then
  the kernel/XNULOADER path.

## 7. Artifacts

`/home/lshan/xlt/t95/`: `tcg-debug-esp.serial` (v1 32,445 B),
`tcg-handoff.serial` (v2 57,321 B), `tcg-gap.serial` (v3 26,768 B),
`tcg-fw-only.serial` (26,403 B), `tcg-d.serial`/`t95-d-result.json` (PC samples),
`loop.bin` (pmemsave of the WFI loop), `cntprobe/` (probe ELF + sources),
`run_t95{,b,c,d,e}.py`, per-run vars copies and JSON results.

Gates: check-links 57 pre-existing problems over 409 refs (no report problems);
provenance-check clean (612 tracked). Only this report was added.
