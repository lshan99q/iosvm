# xlt P2.4 BdsDxe / console handoff investigation

Status: investigation complete; no engine fix identified/accepted for this slice. No commit.

## Results

`-M xlt -accel xlt` DEBUG ArmVirtQemu (2 GiB, 900 s timeout, 64 MiB pflash, fresh 64 MiB vars) reaches:

- 24,866 bytes serial (same as t87)
- `HOBLIST address in DXE = 0xBFA35018`
- `Loading driver ... BdsDxe.efi`
- all console drivers (ConPlatform, ConSplitter, GraphicsConsole, Terminal, ...)
- `Driver 9622E42C-... was discovered but not loaded!!`
- `Driver 17985E6F-... was discovered but not loaded!!`
- four ANSI screen-clear sequences, then no further bytes

Transcript: `/tmp/t93-serial2.log`. The run was killed after 9 minutes of no serial progress.

It does **not** print `[Bds]Booting ...`, does not print a Shell prompt, and does not enter `BOOTAA64.EFI`/XNULOADER.

## Comparison

TCG `-M virt,gic-version=3` t79 baseline (no virtio drive): 26,403 bytes, same console/driver stream, then `[Bds]Booting EFI Internal Shell`, Shell v2.2, `Shell>`, and `ESC in 5..1` countdown.

A corrected TCG reference with the real ESP and payload loader:

```sh
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 \
  -cpu cortex-a76 -smp 1 -m 12G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/tmp/t93-tcg2-vars.fd \
  -drive file=fat:rw:/tmp/xltboot/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=/tmp/xltboot/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -serial file:/tmp/t93-tcg2.serial -monitor none -no-reboot
```

reaches `[Bds]Booting UEFI Misc Device`, `== XNULOADER v3 ==`, `hello hakios-kernel!`, and the kernel. `startup.nsh` in the ESP runs `FS0:\EFI\BOOT\BOOTAA64.EFI`. This is the reference for the real gate.

TCG with `-m 2G` and the same loader aborts in XNULOADER at FAR `0xF0000000`: the loader address is above a 2 GiB RAM window (`0x40000000..0xBFFFFFFF`). The xlt 2 GiB run has the same limitation even after Bds; a 7 GiB/12 GiB run is required to reach XNULOADER.

## Console / ESP observations

- `-M xlt` is serial-only (no GPUs/GOP/ramfb); the serial PL011 and TerminalDxe path is working, so the absence of a graphical console is not the immediate stall.
- The stall is **before Bds selects a boot option**, not in GOP setup and not while reading the ESP. `virtio_blk` is loaded by DXE, but no mapping/ESP enumeration is printed before the stall.
- TCG's t79 baseline had no ESP, so its internal-Shell result cannot prove ESP/XNU boot. The corrected TCG reference above is the appropriate comparison.

## Candidate cause / next probe

The next code between the last serial byte and `[Bds]Booting` is in BdsDxe/BootManagerLib (`BmBoot` path includes `EfiSignalEventReadyToBoot`, `BmRepairAllControllers`, `BmSetMemoryTypeInformationVariable`). A driver-health reconnect or a timed wait can stall here without console output.

A counter/timer theory was tested: P2 and the machine previously had no `CNTPCT_EL0` (0xdf01), only `CNTVCT_EL0` (0xdf02). Added 0xdf01 to both (`xlt/src/p2.cpp`, QEMU `hw/arm/xltm.c`), rebuilt, and reran the 900 s DEBUG boot. It still stopped at exactly 24,866 bytes / same ANSI clears, so CNTPCT alone is not the cause (or another wait path is involved). These edits are uncommitted.

Next: instrument P2 PC/call stream around the last console clear (or disable driver-health `BmRepairAllControllers` in a throwaway firmware build) to identify the exact wait; the likely candidates are driver-health reconnect on the virtio/USB/PCI-less topology and a TimerEvent wait. Use 7/12 GiB for the later XNULOADER gate.

## Verification state

- `make -C xlt -j8`: pass after the CNTPCT edit.
- No final test/parity rerun after this investigation-only edit; t88 commit `1b4d96a` remains HEAD.
- No commit; SMP/PCTRACE WIP remains outside the repo in `/home/lshan/xlt/t49-smp-wip.patch`.
