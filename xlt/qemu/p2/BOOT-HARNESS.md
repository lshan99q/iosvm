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
# target run once P2.4 lands (parity requires cooperative SMP-1)
./xlt/qemu/p2/boot.sh --machine xlt --timeout 900 --out /tmp/p25-xlt
# P2.4 single-vCPU diagnostic: serial only, NOT parity evidence
./xlt/qemu/p2/boot.sh --machine xlt --smp 1 --timeout 300 --out /tmp/p24-xlt
# same, with 7G so the run reaches the real payload chain (26,628 B) and kernel entry (t152)
./xlt/qemu/p2/boot.sh --machine xlt --smp 1 --mem 7G --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
    --vars /home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd --timeout 240 --out /tmp/p24-fp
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
| RAM image | `$assets/ram.img` | 12 GiB sparse file, system.apfs at 0xBC000000; the mapped memory-backend size follows `--mem` |

The boot assets are large and stay outside the repository; only this script and this document are tracked here.
## Options

| Option | Meaning |
| --- | --- |
| `--machine virt\|xlt` | `-M virt,gic-version=3 -accel tcg,tb-size=1536` or `-M xlt -accel xlt` |
| `--qemu PATH` | QEMU binary |
| `--assets DIR` | input directory |
| `--payload/--efi/--vars/--esp/--ram-img` | individual input overrides |
| `--smp N` | guest CPUs (default 4 for virt; 1 for xlt until cooperative SMP-1 lands) |
| `--allow-single-cpu` | shorthand for `--smp 1` (xlt P2.4 diagnostics) |
| `--mem SIZE` | guest RAM passed as `-m` and as the memory-backend size (default 12G; `7G` reaches the FP diagnostics window sooner) |
| `--timeout SECONDS` | hard cap (default 900) |
| `--out DIR` | output directory (kept) |
| `--keep` | keep the temporary output directory |
| `--vars-fresh` | force a fresh AAVMF_VARS copy |
| `--dry-run` | print inputs and the exact command, do not boot |
## Single-vCPU P2.4 diagnostics

Until the P2.4 machine gains cooperative SMP-1, `-M xlt` advertises `max_cpus = 1`, so the
payload recipe (`-smp 4`, guest `cpus=4`) cannot run. `--machine xlt` therefore defaults to
`--smp 1` and prints:

```
boot.sh: P2.4 diagnostic only: payload needs 4 guest CPUs for home-screen parity; single-vCPU results are not parity evidence
```

Such a run is valid only for "how far does the firmware get and which instruction blocks it"
diagnostics. At the default 12G the single-vCPU firmware run stalls before the FP abort window;
`--mem 7G` plus the DEBUG firmware assets reaches the real payload chain (26,628 B,
`== XNULOADER v3 ==`, kernel entry at 839.88 s in t152); the 3.5 KB serial / `stp d8,d9` stop is
historical (fixed in `1b4d96a`). `-M xlt` instantiates `ramfb` itself (MACHINE-SPEC §3), so the
harness's screendump path works for that machine as well; before P2.5 it captured the 640×480
placeholder because the missing fw_cfg DT node kept `QemuRamfbDxe` from programming the panel
(`p2/display-selftest.sh` is the payload-free check for that). The remaining gap for a home-screen
PASS is SMP: P2.5 parity evidence requires SMP-1
(cooperative four-vCPU) to land and a `--smp 4` run with the same assets; until then, do not
compare single-vCPU results against `BOOT-BASELINE.md`. `--machine virt` behaviour is unchanged.

## Outputs

The run directory holds `command.txt`, `serial.log`, `qemu.err`, `qmp.err`, `vars.fd` and
`shot-*.ppm` plus `shot-*.png`. The summary prints every path with size and sha256, the
screenshot lit fraction, duration, host load and PASS/FAIL per marker. Exit status is 0 only
when the home screen is reached, 1 when the boot ran but a required marker is missing, and 2
for usage or missing inputs.
## Markers and success

Required for PASS: loader (`== XNULOADER v3 ==`), darwin (`Darwin Kernel Version`), pages
(`vm_page_bootstrap`), frames (`frames in .* ms`) and home, in that order. `MAC Framework
successfully` and `process lsd[` are useful progress markers but not gates. The single 12G
acceptance capture is [`xlt12g-capture.sh`](xlt12g-capture.sh); it counts a home PASS only when
the serial has the `frames in .* ms` marker **and** the QMP `screendump` PNG is 1,125×2,436 with a
lit fraction of at least 0.30 (lit is the share of pixels with max(R,G,B) > 32 over the
top-left 1,125×2,436 crop). TCG home references on the same assets are 301,855 B / lit 0.4320
(`-smp 4`, t341) and 308,329 B / lit 0.4275 (`-smp 1`, t341); xlt's ramfb path currently reaches
only lit 0.0985/0.0024 (t351), so size or "a screenshot exists" is not evidence of a home screen.
## Parity against `BOOT-BASELINE.md`

The 12G gate is the capture script above, run once per engine: `--machine virt` (TCG oracle)
and `--machine xlt` (candidate) with the same assets and options. Four vCPUs are now accepted by
the machine (per-vCPU MPIDR, t352/t357), but xlt stops earlier: 12G `-smp 1` panics in the
launchd exec path (`ipc_entry.c:247`) and `-smp 4` nested-panics (`IOKitBSDInit.cpp:1042`,
t351). Compare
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
- `--machine xlt` defaults to `--smp 1` and prints the diagnostic quoted above; it now
  instantiates ramfb (MACHINE-SPEC §3), so QMP `screendump` works for xlt too. Forcing
  `--smp 4` against a single-vCPU build fails with `Invalid SMP CPUs`.
- No binaries or run outputs are written into the repository; outputs go to `--out` or a
  temporary directory under `/tmp`.
