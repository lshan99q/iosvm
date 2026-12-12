# P2.5 boot-parity baseline: real payload on upstream QEMU 8.2.2 TCG

This is the canonical reference capture that P2.4/P2.5 are measured against: the real HomeScreen
payload (EDK2 firmware → xnuloader → XNU → SpringBoard → home screen) running on stock QEMU 8.2.2
with `-accel tcg`. It is the TCG side of the parity comparison; the `-M xlt` side must reproduce
these markers, this frame and a wall-clock time no worse than this run.

The capture is independent of the `-M xlt` work: it uses the project recipe with
`-M virt,gic-version=3` and no xlt patches. Provenance: captured by exp on the project host on
2026-11-28. The scratch directory used for the run is **not** required to reproduce the capture —
everything needed is in the project tree (`qemu/`, `userland/`, `xnuloader/`) plus the recipe below.

## 1. Result

**PASS.** On the sixth attempt (third run with the documented 4-vCPU recipe and a payload cap long
enough for this host), the guest reached the home screen **486.96 s (8.1 min)** after QEMU launch.

Reference screenshot `home-screen-run6.png`: 1,125×2,436, 322,078 bytes, lit-pixel fraction 0.4339,
sha256 `08fd041d5a87a2cebeca2eb98ac52a9b9c43623a562427163140887bba5186b3`. Content: Weather/Calendar
widgets, the app grid (FaceTime, Calendar SUN 29, Photos, Mail, Notes, Reminders, Clock, News, TV,
Podcasts, App Store, Maps, Health, Wallet, Settings), the Search pill, and the Phone/Safari/
Messages/Music dock on the black wallpaper — visually the documented home screen, including the
2:12 clock (`docs/research/linux-kernel-build.md`). The byte size is smaller than the documented
337,968 B reference because the wallpaper is black.

## 2. Inputs

Paths are relative to the kernel tree (`<tree>`); the recipe below uses placeholders, not absolute
paths.

| Input | Path | Size | sha256 |
|---|---|---|---|
| prebuilt payload (invalid: 300 s cap) | `<tree>/qemu/payload.bin` (pre-rebuild) | 19,969,384 | `a7caff8cbca36fe8a09ccfb57327468c7b0aeeadd25a010f2daea5b8bc163099` |
| rebuilt payload, `loader_return_after=900` | scratch variant | 19,969,368 | `40fc71a63f62a9bf6732f113ae22d08c597b08feb6e18376f4e4b8eab1b505f8` |
| rebuilt payload, `loader_return_after=1440` (used) | `<run>/payload.bin` | 19,969,368 | `74a987b8e6f9f3aec34129f2801463669c287683e4c565403736ad9f1198d9c6` |
| pflash0 EDK2 code | `<tree>/qemu/efi64.fd` | 67,108,864 | `d37119b2c1173ecdc88d09c00848842fdf575899403b7549a5b51f06766c20d6` |
| pflash1 vars seed | `<tree>/qemu/vars.fd` (copy per run) | 67,108,864 | `4e51be77286d4b6a7c315d71d853b1a4e0c089333d3a4099fcfb588e6945891a` |
| guest RAM image (contains `system.apfs`) | `<tree>/qemu/ram.img`, APFS at PA `0xBC000000` | 12 GiB sparse (2,476,752,896 used) | `3c5c530070562f0acae6b33486ea64e7e1a5e099443566f393bb18e1ca755779` |
| ramdisk (`root.apfs`, embedded in payload) | `<tree>/userland/root.apfs` | 4,194,304 | `9191c2ab6cfba4c157e06da6768b53cdc4f333c74e43569a12541e5a2bf5e3fd` |
| ESP (loader, `BOOTAA64.EFI`) | `<tree>/qemu/esp/` | 25 MB | boot file `90635665281d979de65cc178bb20b409a54ab395d1a0ac0f6d533090b489643a` |

The prebuilt tree payload carries `loader_return_after=300` in its boot line, which returns to
firmware at ~300 s — before the home screen. The successful run used a payload rebuilt from the
unmodified tree sources with a 1440 s cap:

```sh
python3 xnuloader/mkpayload.py -o <run>/payload.bin \
    kernel=<tree>/hakios-kernel ramdisk=<tree>/userland/root.apfs \
    --rdres 93a04000 \
    --cmdline "loader_return_after=1440 epoch=$(date +%s) virtio_input=1 cpus=4 fb_beat=0"
```

`ram.img` is a 12 GiB sparse copy of the tree's guest RAM image; the guest writes into it, so copy
it fresh before every attempt.

## 3. Exact QEMU recipe

The successful run6 command (substitute `<tree>` and `<run>`; `-kernel`/`-dtb` are deliberately
absent, so the CPU starts in the pflash firmware):

```sh
qemu-system-aarch64 \
  -M virt,gic-version=3 -cpu cortex-a76 -smp 4 -m 12G -accel tcg,tb-size=1536 \
  -drive if=pflash,format=raw,readonly=on,file=<tree>/qemu/efi64.fd \
  -drive if=pflash,format=raw,file=<run>/vars.fd \
  -drive file=fat:rw:<tree>/qemu/esp,format=raw,if=virtio,readonly=off \
  -device loader,file=<run>/payload.bin,addr=0xF0000000,force-raw=on \
  -object memory-backend-file,id=ram,size=12884901888,mem-path=<tree>/qemu/ram.img,share=on \
  -machine memory-backend=ram \
  -global virtio-mmio.force-legacy=false \
  -device virtio-tablet-device,id=tablet -device virtio-keyboard-device,id=keys \
  -device ramfb -display none \
  -serial file:<run>/serial.log \
  -monitor unix:<run>/monitor.sock,server,nowait \
  -qmp unix:<run>/qmp.sock,server,nowait \
  -no-reboot
```

This is the documented project recipe (`QEMU_SMP=4 QEMU_TB_MB=1536 QEMU_RAM_GB=12
CMDLINE="cpus=4 fb_beat=0" qemu/run-darwin.sh 1440`, see
[FDT-NOTES.md](FDT-NOTES.md) §1) with monitor/QMP on unix sockets instead of TCP ports and serial
to a file instead of stdio. The guest command line is built into the payload
(`cpus=4 fb_beat=0`); `fb_beat=0` is mandatory for frame presentation with the ramfb panel.

Marker times were tailed from the serial log; screenshots were taken over QMP starting 40 s after
the first `frames in` line (every 15 s, up to 60 shots).

## 4. Attempts (honest record)

| run | payload | vCPU / tb | script limit | frames marker | screenshots (bytes) | result |
|---|---|---|---|---|---|---|
| run1 | stale 300 s | 1 / 1536 | manual stop ~6 min | none | logo 13,161 | stopped: single-vCPU probe, logo only |
| run2 | stale 300 s | 4 / 1536 | 1200 s | none | logo 13,161 | invalid: loader returned at ~300 s, rc 0 |
| run3 | 900 s | 4 / 1536 | 1200 s | 346.16 s | 8,061 / 13,161 / 9,906 / 9,945 / 10,052 / 9,948 | failed: stuck at spinner, 20 min |
| run4 | 1440 s | 4 / 1536 | 1500 s | 356.17 s | 8,061 / 13,161 / 9,947 / 9,911 / 9,999 / 9,911 | failed: timeout at spinner, 25 min |
| run5 | 1440 s | 4 / 1536 | 900 s | 346.15 s | 8,061 / 13,161 / 10,055 / 67,975 (black noise, lit 0.0) | false positive: size-only check, screen black |
| run6 | 1440 s | 4 / 1536 | 900 s | 346.15 s | 8,061 / 13,161 / 13,161 / 9,981 / 9,952 / 10,052 / **322,078 (home screen, lit 0.4339)** | **PASS at 486.96 s** |

Two runs were probes/invalid (single vCPU; 300 s payload), then three documented-recipe runs lost a
timing race (spinner or black frame) before run6 won it. The race is the known ~40 % HomeScreen
race documented in `docs/state-of-the-port.md` and `docs/research/linux-kernel-build.md`
(addenda 15–17): successful and stalled boots print the same `lsd` CPU-monitor warning, so it is
timing, not a different code path. Host load was 5–9 during the failures (a Windows VM and another
QEMU using ~3.3 cores) and 2.88 at run6 launch, rising to 7.43 after the capture.

**Consequence for acceptance:** a single `-M xlt` run is not evidence; use the median of three
runs, and if a run fails, record it rather than silently retrying. Do not chase boot-time variance
in the engine — reproduce the markers and the pixels.

## 5. The five P2.5 markers

| # | Marker | Emitted by | When (run6) |
|---|---|---|---|
| 1 | `== XNULOADER v3 ==` | xnuloader | 8 s |
| 2 | `Darwin Kernel Version` | XNU | 10 s |
| 3 | `vm_page_bootstrap` | XNU | 10 s |
| 4 | `MiniIOMobileFramebuffer: ... frames in ... ms` | XNU display driver | 346.15 s (e.g. `3 frames in 297524 ms`) |
| 5 | home-screen screendump, 1,125×2,436, sha256 `08fd041d…` | guest UI | 486.96 s |

`MAC Framework successfully` (10 s) and `lsd` (12 s) are useful progress markers but are not part
of the five. The five markers asserted by `tools/qemu-open.sh` (`== XNULOADER v3 ==`,
`Darwin Kernel Version`, `vm_page_bootstrap`, `MAC Framework successfully`,
`initproc failed to start`) are the M0 open-source-kernel smoke markers, not HomeScreen readiness:
`initproc failed to start` is the expected launchd panic for a payload without user space, while
this payload boots the full userland. P2.5 must assert marker 5, not `initproc failed to start`.

## 6. Screenshot evidence and the success rule

Success requires **both** a PNG of at least 30,000 bytes **and** a lit-pixel fraction of at least
0.5 % (pixels whose brightest channel is > 32). Size alone is not enough: run5's black frame with
dither noise compressed to 67,975 B but had lit fraction 0.0; the real home screen is 322,078 B
with lit fraction 0.4339.

Reference and known frames, all 1,125×2,436:

| frame | bytes | note |
|---|---|---|
| black | 8,061 | first frame after launch |
| boot logo | 13,161 | sha256 `015756706b5b8688d24a7dd74c87144a1e8ad7629d3993f5e244e30a33be0088` |
| spinner | ~9,950–10,052 | SpringBoard starting |
| run5 black-noise false positive | 67,975 | lit 0.0, sha256 `868a5d71e5b16bf5b5cff90e9c8c0794c4c90bbc7d1d58a929f38158caa9a118` |
| **home screen (reference)** | **322,078** | lit 0.4339, sha256 `08fd041d5a87a2cebeca2eb98ac52a9b9c43623a562427163140887bba5186b3` |

The `-M xlt` acceptance run compares its home-screen capture byte-for-byte (sha256) with the
reference when the display path is ramfb; before ramfb is wired, the serial markers and wall clock
are the only applicable gates (`xlt/qemu/p2/ACCEPTANCE.md` §2).

## 7. Machine features observed (the P2.4 feature list)

From `info mtree` / `info qtree` during run2:

- RAM: 12 GiB at `0x40000000`, file-backed shared (`memory-backend-file`, `share=on`), top
  `0x340000000`.
- pflash: `virt.flash0` `0x00000000–0x03ffffff` (64 MiB, read-only EDK2 2024.02
  `ArmVirtQemu-AARCH64 RELEASE_GCC5`), `virt.flash1` `0x04000000–0x07ffffff` (64 MiB, writable
  vars). No `-kernel`/`-dtb` is passed: the firmware is executed from flash.
- GICv3: distributor `0x08000000–0x0800ffff`, **ITS `0x08080000–0x0809ffff`**, redistributor
  `0x080a0000–0x0811ffff` (four vCPUs → 512 KiB). Requires `-M virt,gic-version=3`; TCG's default
  `-M virt` is GICv2 and the payload hangs before the framebuffer.
- PL011 `0x09000000–0x09000fff`; **PL031 RTC `0x09010000–0x09010fff`**.
- virtio-mmio window at `0x0a000000`, 0x200-byte slots, `force-legacy=false`; on this recipe the
  ESP is a virtio-blk **PCI** device (`-drive if=virtio` binds to virtio-pci on `virt`).
- `ramfb` for the 1,125×2,436 panel.
- `-device loader,file=<payload>,addr=0xF0000000,force-raw=on`: the payload sits at `0xF0000000`;
  xnuloader builds a device tree at PA `0x18FA04000` (len `0x3FA4`) and XNU `boot_args` at
  `0x18FA14000` (log: `device tree 18fa04000 len 3fa4, boot_args 18fa14000, top 18fa18000`).
- 4 vCPUs and `cpus=4` on the kernel command line; `fb_beat=0`; `loader_return_after` must exceed
  the boot time (1440 s in this capture).

## 8. Deltas against the `-M xlt` machine (what to reconcile in P2.4)

The baseline runs on `virt`; the xlt machine is deliberately smaller. The deltas that matter:

- **ITS `0x08080000`** exists on `virt` but is not modelled by `-M xlt`. EDK2 boots without it
  (FDT-NOTES §4 removed `/its` and the payload still booted), because the firmware path uses
  virtio-mmio and no MSI. Treat the ITS as a **P2.5+ risk**: a PCIe/ virtio-pci path (or any MSI
  consumer) would need it plus a `msi-map`. P2.4 is explicitly virtio-mmio.
- **PL031 RTC `0x09010000`** exists on `virt`; `-M xlt` omits it. EDK2's RTC driver uses the
  `pl031` DT node, and the firmware falls back to the generic timer when it is absent (FDT-NOTES
  §4). Keep it **optional**; add it only if a boot stage stalls on RTC/date access.
- **ACPI vs DT.** On stock `virt`, QEMU exposes ACPI tables through fw_cfg (`etc/table-loader`),
  so EDK2's `OvmfPkg/PlatformHasAcpiDtDxe` installs `gEdkiiPlatformHasAcpiGuid` and the OS-facing
  description is ACPI. `-M xlt` provides a DT only (no fw_cfg ACPI tables), so EDK2 installs
  `gEdkiiPlatformHasDeviceTreeGuid` instead. Firmware-side discovery (GIC, timer, serial,
  virtio-mmio, flash, PCI ranges) is DT-driven in ArmVirtQemu either way via its `Fdt*` libraries,
  and the XNU payload gets its device tree from xnuloader, not from the firmware — so the DT-only
  path is the intended P2.4/P2.5 configuration. Verify it on the first full boot rather than
  assuming ACPI-era behaviour.
- **ESP transport.** The baseline attaches the ESP with `if=virtio` → virtio-pci (PCIe enumerated
  by EDK2 through the DT `/pcie` node). `-M xlt` has no PCIe model, so P2.4 uses virtio-mmio
  (`-device virtio-blk-device`); FDT-NOTES §4 (T1 vs T2) verified the firmware finds the ESP this
  way and the payload boots.
- **ramfb** must exist for screenshot parity but not for the serial-marker path; the machine
  creates fw_cfg so `-device ramfb` works (MACHINE-SPEC §3).

## 9. Read-only proof

The kernel tree was not written during the capture: size and mtime before/after are identical for
`qemu/payload.bin`, `qemu/ram.img`, `userland/root.apfs`, `userland/system.apfs`, `qemu/efi64.fd`
and `qemu/vars.fd`, and the before/after sha256 of the sources are equal (payload
`a7caff8c…`, ram.img `5654b391cf43b983288250b0c8693cfb88c474604744e000675b425add8090b6`,
root.apfs `9191c2ab…`, system.apfs `3c5c5300…`, efi64.fd `d37119b2…`, vars.fd `4e51be77…`). The
ESP boot file hash is unchanged (`90635665…`). Runs only wrote into their own `<run>` directory.

## 10. Reproduce

```sh
# fresh inputs per attempt
cp --sparse=always <tree>/qemu/ram.img <run>/ram.img
cp <tree>/qemu/vars.fd <run>/vars.fd
cp <run>/payload-1440.bin <run>/payload.bin        # or rebuild as in section 2
# then run the command in section 3 with <run> substituted
```

Success is: all five markers in order, a home-screen PNG of at least 30,000 B with lit fraction
>= 0.5 %, and a total wall time consistent with section 1. A black or spinner capture is a failed
attempt, not a pass, regardless of its byte size.

## 11. Related documents

- [ACCEPTANCE.md](ACCEPTANCE.md) — the P2.5 checklist that consumes this baseline.
- [MACHINE-SPEC.md](MACHINE-SPEC.md) — the machine that must reproduce it.
- [FDT-NOTES.md](FDT-NOTES.md) — firmware/FDT contract and the reduced-DT experiments.
- `docs/state-of-the-port.md`, `docs/research/linux-kernel-build.md` — the port's boot history and
  the ~40 % HomeScreen timing race.
- [PLAN.md](PLAN.md) — P2.4/P2.5 scope and exit criteria.
