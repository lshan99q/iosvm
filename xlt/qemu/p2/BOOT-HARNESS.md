# P2.5 boot harness

`boot.sh` boots the hakios payload under the reference `-M virt` TCG machine or the `-M xlt`
accelerator, records the `BOOT-BASELINE.md` marker timeline, captures a QMP screendump and
computes the lit-pixel fraction. It is measurement tooling only; the reference numbers and the
parity contract live in `BOOT-BASELINE.md`.
## Quick start

```sh
# dry run: check inputs and print the exact QEMU command
./xlt/qemu/p2/boot.sh --machine virt --dry-run
# reference run (about 8 min when the boot race is won)
./xlt/qemu/p2/boot.sh --machine virt --timeout 900 --out /tmp/p25-virt
# target run once P2.4 lands
./xlt/qemu/p2/boot.sh --machine xlt --timeout 900 --out /tmp/p25-xlt
```

Inputs default to `/home/lshan/xlt/p2-fixtures/boot` (override with `--assets` or
`P25_BOOT_ASSETS`). QEMU defaults to the virt or xlt build under `/home/lshan/xlt` (override
with `--qemu` or `P25_QEMU`).
## Inputs

| Input | Default | Notes |
| --- | --- | --- |
| payload | `$assets/images/payload.bin` | built with `loader_return_after=1440 epoch=<unix> virtio_input=1 cpus=4 fb_beat=0`; the 300 s payload is invalid |
| EDK2 pflash | `$assets/images/efi64.fd` | EDK2 2024.02 ArmVirtQemu; an AAVMF_CODE image works via `--efi` |
| vars seed | `$assets/images/vars-base.fd` | copied per run; `--vars-fresh` forces a new copy |
| ESP | `$assets/esp` | must contain `EFI/BOOT/BOOTAA64.EFI` |
| RAM image | `$assets/ram.img` | 12 GiB sparse, system.apfs at 0xBC000000; created from `$assets/system.apfs` when missing |

The boot assets are large and stay outside the repository; only this script and this document are tracked here.
## Options

| Option | Meaning |
| --- | --- |
| `--machine virt\|xlt` | `-M virt,gic-version=3 -accel tcg,tb-size=1536` or `-M xlt -accel xlt` |
| `--qemu PATH` | QEMU binary |
| `--assets DIR` | input directory |
| `--payload/--efi/--vars/--esp/--ram-img` | individual input overrides |
| `--timeout SECONDS` | hard cap (default 900) |
| `--out DIR` | output directory (kept) |
| `--keep` | keep the temporary output directory |
| `--vars-fresh` | force a fresh AAVMF_VARS copy |
| `--dry-run` | print inputs and the exact command, do not boot |
## Outputs

The run directory holds `command.txt`, `serial.log`, `qemu.err`, `qmp.err`, `vars.fd` and
`shot-*.ppm` plus `shot-*.png`. The summary prints every path with size and sha256, the
screenshot lit fraction, duration, host load and PASS/FAIL per marker. Exit status is 0 only
when the home screen is reached, 1 when the boot ran but a required marker is missing, and 2
for usage or missing inputs.
## Markers and success

Required for PASS: loader (`== XNULOADER v3 ==`), darwin (`Darwin Kernel Version`), pages
(`vm_page_bootstrap`), frames (`frames in .* ms`) and home, in that order. `MAC Framework
successfully` and `process lsd[` are useful progress markers but not gates. A screenshot counts
as the home screen when the PNG is at least 30,000 bytes and its lit fraction is at least
0.005; the lit fraction is the share of pixels with max(R,G,B) > 32 over the top-left
1125x2436 crop. The reference home screen is 322,078 bytes with lit fraction 0.4339 (sha256
`08fd041d…`); the boot logo is 13,161 bytes and a black frame 8,061 bytes, so size alone is not
sufficient.
## Parity against `BOOT-BASELINE.md`

Run `--machine virt` first, then `--machine xlt` with the same assets and options, and compare
the marker set and order (early markers are within seconds; frames and home are timing-race
numbers, so one run is not evidence), the marker lines in the serial log, the screenshot byte
size, sha256 and lit fraction against the reference values above, and the exit status. Serial
logs are not byte-identical across runs because the boot-args carry an epoch; the marker set
and the screenshot content are the contract. A missing marker or a different screenshot is a
finding: keep the run directory and attach it to the report.
## Notes

- `-smp 4` plus guest `cpus=4` is required, otherwise the guest clock runs about 8x slow.
  `-M virt` defaults to GICv2 on TCG, hence the explicit `gic-version=3`.
- Host load strongly affects the roughly 40% home-screen race; the summary records loadavg.
- `--machine xlt` prints a clear "cannot boot the payload yet" diagnostic when QEMU exits
  without a loader marker (expected until the P2.4 machine work lands).
- No binaries or run outputs are written into the repository; outputs go to `--out` or a
  temporary directory under `/tmp`.
