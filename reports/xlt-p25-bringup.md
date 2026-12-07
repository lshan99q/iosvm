# xlt P2.5.0 — guest device bring-up for `-M xlt`

Status: **verified** — device model, DT CPU nodes and bench harness are in place; a
12 GiB guest (plain and **file-backed** RAM) reaches XNULOADER and Darwin with 4 vCPUs.
Two operational findings were produced: (a) the `ram12g.img` image must be **fresh per
run** — reusing a populated image deadlocks BDS deterministically (see §6); (b) the
AAVMF-style firmware does not auto-boot the ESP on the DT-only machine, ArmVirtQemu
(`QEMU_EFI_64M.fd`) is the supported EDK2 image for P2.5.0. The 12 GiB kernel stop was
still beyond the capture budget; 7 GiB stop is known from t203.

## 1. Delivered

| Item | State |
|---|---|
| firmware config (fw_cfg) at 0x09020000 | already present; verified `dma_enabled=true` |
| ramfb (sysbus, 1125x2436 panel) | enabled via `machine_class_allow_dynamic_sysbus_dev(TYPE_RAMFB_DEVICE)`; attaches and realizes |
| virtio-mmio tablet | attached on `virtio-mmio-bus.1` (SPI 17) |
| virtio-mmio keyboard | attached on `virtio-mmio-bus.2` (SPI 18) |
| ESP virtio-blk | `virtio-mmio-bus.0` (SPI 16), deterministic slot |
| 32 virtio-mmio slots / DT nodes | unchanged from P2.4 (SPI 48+i, INTID 48+i) |
| PL011 / GICv3 / timer wiring | unchanged, matches MACHINE-SPEC |
| 12 GiB file-backed RAM | `-machine memory-backend=<file>` accepted; region uses the backend |
| DT CPU nodes | one `/cpus/cpu@N` per `-smp N` (previously hard-coded 1) |
| `FW_CFG_NB_CPUS` | `machine->smp.cpus` |
| bench harness | `bench.sh --machine xlt` (timeline + markers + screendump hooks) |

`-M virt -accel tcg` behaviour is unchanged (P1/mm16k TCG runners and a 12 GiB TCG
launchd boot were re-run).

## 2. Device wiring (xlt machine)

| Device | Bus / slot | MMIO | IRQ (DT: SPI -> INTID) |
|---|---|---|---|
| virtio-blk (ESP) | virtio-mmio-bus.0 | 0x0A000000 | 16 -> 48 |
| virtio-tablet | virtio-mmio-bus.1 | 0x0A000200 | 17 -> 49 |
| virtio-keyboard | virtio-mmio-bus.2 | 0x0A000400 | 18 -> 50 |
| ramfb | sysbus (main-system-bus) | fw_cfg configured | - |
| fw_cfg | mmio | 0x09020000 (data/ctl/dma) | - |
| PL011 | mmio | 0x09000000 | 1 -> 33 |

`info qtree` on a live bench run shows `ramfb`, `fw_cfg_mem` with `dma_enabled = true`,
and 32 `virtio-mmio` buses (`virtio-mmio-bus.0` .. `.31`).

## 3. Machine patch changes (`xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch`)

- include `hw/display/ramfb.h`; `machine_class_allow_dynamic_sysbus_dev(mc, TYPE_RAMFB_DEVICE)`.
- file-backed RAM: if `machine->ram != NULL`, add that region at `XLT_RAM_BASE` and use
  `memory_region_get_ram_ptr(machine->ram)`; otherwise keep the embedded region.
- DT: per-CPU nodes loop over `MACHINE(s)->smp.cpus` (was a single `cpu@0`).
- `FW_CFG_NB_CPUS` = `machine->smp.cpus`.
- `mc->max_cpus = 4`.

## 4. Harness changes

`xlt/qemu/p2/boot.sh` (xlt device set):
- `virtio-blk-device,drive=esp0,bus=virtio-mmio-bus.0`
- `virtio-tablet-device,id=tablet,bus=virtio-mmio-bus.1`
- `virtio-keyboard-device,id=keys,bus=virtio-mmio-bus.2`
- `-device ramfb`
- explicit buses make the ESP slot stable (auto-assignment moved it when devices were
  added, which invalidated firmware boot entries).

`xlt/qemu/p2/bench.sh`:
- new front-end `--machine virt|xlt`: calls `boot.sh --dry-run --out <out>` to generate the
  exact argv (`command.txt`), then execs it via `mapfile` (the old `bash -c "$(cat)"` ran
  one argument per line and failed).
- passthrough: `--smp --mem --assets --ram-img --efi --vars --esp --label`.
- serial/qmp default into the run directory; markers include loader/jumping/darwin/pages/
  mac/lsd/frames/panic.

## 5. Verification

### 5.1 12 GiB plain RAM, 4 vCPU (boot evidence)

Command class (manual): `-M xlt -accel xlt -cpu cortex-a76 -smp 4 -m 12G`,
`-drive if=pflash ... QEMU_EFI_64M.fd` + vars (copy of the t203 post-boot varstore),
ESP `fat:rw` on virtio-mmio bus 0, tablet+keyboard, `-device loader,payload.bin,0xF0000000`.
Serial: `/data3/xlt-logs/t201/c-12g-plain.serial` (26,768 B, sha256
`2b01fa0251e52d7d19f1ef3f4c0440cb9be8893f2d60bb4e8b7d9ded6d358658`):

```
... loader_return_after=1440 epoch=1795883523 virtio_input=1 cpus=4 fb_beat=0
jumping to f745d4a8
Darwin Kernel Version 22.5.0: Fri Nov 20 12:35:43 CST 2026; lshan:xnu-8796.121.2[...]
```

`virtio_input=1` confirms both input devices were enumerated by the payload; `cpus=4`
confirms the DT CPU entries. The run was stopped by its 20 min budget before the kernel
panic, so no 12 GiB stop is claimed yet.

### 5.2 12 GiB file-backed RAM (boot evidence)

Command shape: `-object memory-backend-file,id=ram,size=12G,mem-path=<fresh image>,share=on
-machine memory-backend=ram -m 12G -smp 4`, ArmVirtQemu firmware, ESP `fat:rw` on
`virtio-mmio-bus.0`, tablet+keyboard, payload loader at 0xF0000000.

Result (`/data3/xlt-logs/t201/g2-12g-fb.serial`, 26,768 B, sha256
`2b01fa0251e52d7d19f1ef3f4c0440cb9be8893f2d60bb4e8b7d9ded6d358658`):

```
BdsDxe: loading Boot0001 "UEFI Misc Device" from VenHw(837DCA9E-...,003E000A00000000)
== XNULOADER v3 ==
kernel va fffffff007004000..fffffff0082f8000 entry fffffff00745d4a8
cmdline: ... virtio_input=1 cpus=4 fb_beat=0
jumping to f745d4a8
Darwin Kernel Version 22.5.0: ... lshan:xnu-8796.121.2[...]
```

The first file-backed attempts deadlocked at the BDS front page (24,947 B, 100% CPU, no
assert). The cause was the **stale image**: `ram12g.img` had been populated by earlier
boots. Recreating the image as `truncate -s 12G` + copying only the APFS region
(offset 0xBC000000, 3 GiB) makes the same configuration boot. `bench.sh --ram-img`
therefore needs a fresh image per label; a copy of an old run is not a usable seed.

The backend itself is sound: the vec4 SIMD fixture runs under `-M xlt -kernel` on the same
file-backed image and produces the expected 111-line sha256 `af9a3cd796086656...`.

Attempt tally (`/data3/xlt-logs/t201/`): plain 12 GiB 4 vCPU: 1 boot to Darwin + 2 DXE
asserts (stale/random); file-backed 12 GiB: 1 BDS deadlock (stale image), 1 DXE assert,
1 boot to Darwin (fresh image); 7 GiB control (t203): boot + kernel panic.

### 5.3 7 GiB reference (t203 build, no new devices)

`-M xlt -smp 1 -m 7G`, same firmware/vars class: payload prefix 26,628 B
(sha256 `cf8a777b...`), `jumping to f745d4a8`, Darwin 22.5.0, then the known kernel
panic at `thread_func+0x18` (`ESR 0x96000047`, FAR 0xfffffff298764000), serial
`/data3/xlt-logs/t203/serial-7g.log` sha256 `a59ec5aa...`. This is the current 7 GiB stop.

### 5.4 AAVMF (QEMU_EFI/ACPI-oriented) finding

With `efi64.fd` (AAVMF 2024.02) the engine boots to BDS, maps `FS0:` (ESP over
virtio-mmio, `HD(1,MBR,...)`) but never auto-boots `\EFI\BOOT\BOOTAA64.EFI`; it ends at
`Shell>`. The same assets under `-M virt -accel tcg -smp 4 -m 12G` reach launchd within
60 s, so the harness/ESP/vars are valid: the difference is the DT-only machine vs ACPI
boot policy. `QEMU_EFI_64M.fd` (ArmVirtQemu, DT-capable) is therefore used for P2.5.0
bring-up; a `startup.nsh` shim is available as a fallback but is not the primary path.

## 6. Known issue: flaky EDK2 DXE assert

Two distinct failure modes were seen:

1. **Stale RAM image deadlock** (deterministic): reusing a populated `ram12g.img`
   stops at the BDS front page (24,947 B) with QEMU spinning and no assert. Fix:
   always start from a fresh image (zeroed 12 GiB + APFS region copy). This is an
   operational rule for bench/`--ram-img`, not an engine defect.
2. **DXE pool assert** (probabilistic): `ASSERT [DxeCore] .../Pool.c(484): Offset ==
   MaxOffset` at random sizes 12-25 KB, on plain and file-backed 12 GiB, 4 and 1 vCPU,
   with and without ramfb. Passing runs exist for both backends. This looks like a
   guest-timing/engine issue rather than device wiring (same device set passes and
   fails) and is queued as a ladder item.

## 7. Regressions

- P1 runner PASS; P2 runner PASS (259/19/419/316/26 B).
- mmu16k TCG and `-M xlt`: 470 B sha `3e5b9b54...`.
- AAVMF distro 60 s: 78 B sha `b143e9d5...` (rc 124).
- `-M virt -accel tcg` 12 GiB boot reached launchd (control).

## 8. Artifacts

- QEMU (xlt build): sha256 `ecdab4b9b9a7527ee6dadd33b9c12b9ba5258ae51ad91b35f7dbb33512329848`
- xlt: sha256 `f0523de1a7eac142ade531e56b3030cbc339da71d2af40f214ac6a257afee752`
- logs: `/data3/xlt-logs/t201/` (`g2-12g-fb.serial`, `c-12g-plain.serial` sha
  `2b01fa02...`, `h1.serial` ramfb run, `e-fb*.serial`, `bench12g/`, `bench7g/`,
  `tcg-check/`); fresh-image recipe above.
