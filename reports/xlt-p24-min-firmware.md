# P2.4 minimal serial-only EDK2 DEBUG firmware — variant comparison

SPDX-License-Identifier: CC-BY-4.0
Status: scratch verification for t112; no engine/machine changes.

## 1. Purpose

The P2.4 boot stops inside DxeCore on `-M xlt` with pool/protocol corruption.
The full DEBUG firmware has too many moving parts (ramfb, graphics console,
DisplayEngine, DEBUG clear-memory 0xAF, 12G addresses). This note builds a
minimal serial-only DEBUG variant, reproduces the pool assert on it, and uses
a second variant (timer interrupt disabled) to test whether timer IRQ
injection is a necessary ingredient.

## 2. Build changes (EDK2 tree: `/home/lshan/xlt/qemu-8.2.2/roms/edk2`)

Base platform: `ArmVirtPkg/ArmVirtQemu.dsc`, DEBUG, GCC5 AARCH64, 35 s build.

DSC/FDF removals (`# MINIMAL:` comments in the scratch tree):
- `MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf`
- `MdeModulePkg/Universal/DisplayEngineDxe/DisplayEngineDxe.inf`
- `OvmfPkg/QemuRamfbDxe/QemuRamfbDxe.inf`
- `MdeModulePkg/Universal/Acpi/BootGraphicsResourceTableDxe/BootGraphicsResourceTableDxe.inf`
- virtio set (variant M1 only): `VirtioFdtDxe`, `VirtioBlk`, `VirtioScsi`,
  `VirtioNet`, `VirtioRng`, `VirtioSerial`, `VirtioFsDxe`,
  `VirtioPciDeviceDxe`, `Virtio10`, `VirtioGpu`
- `MdePkg/MdePkg.dec`: the missing `Library/MipiSysTLib/mipisyst/library/include`
  line was disabled (submodule not checked out).

PCDs (all minimal variants):
```
gEfiMdePkgTokenSpaceGuid.PcdDebugClearMemoryValue|0x00
gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x27   # CLEAR_MEMORY (0x08) off
gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000004
```
Note: `PcdDebugPrintErrorLevel=0xFFFFFFFF` was tried first; it enables DEBUG_POOL
and produces a 1.3 MB serial flood of `AllocatePoolI/FreePool` that slows the TCG
boot past 60 s. 0x80000004 keeps the normal DEBUG ladder.

Variant M2 (timer off): `ArmPkg/Drivers/TimerDxe/TimerDxe.c`, inside
`TimerDriverSetTimerPeriod`, after `ArmGenericTimerDisableTimer ()`:
```
  // MINIMAL-B: never arm the timer (test whether timer IRQ is required)
  return EFI_SUCCESS;
```
This keeps the driver loaded and the TimerArch protocol installed, but the
periodic timer interrupt is never armed.

## 3. Variants and firmware hashes (padded pflash images, 64 MiB)

| Variant | Description | `QEMU_EFI_64M.fd` sha256 |
| --- | --- | --- |
| M0 | graphics/DisplayEngine/ramfb/BGRT off, virtio kept, timer normal | `39143b63e52bf91ba2d9ad1235b4c61ac678d911468de3cc76b897ab513bd725` |
| M1 | M0 + virtio drivers removed | `ff631aa92b08a352100fe4e32a01ebcf417bf5f72ad7a017318ab217660d2128` |
| M2 | M0 + timer never armed | `8531e06781f515afb17fc49c9b5c8be0f69045c60f68db3467cb2d91076a77df` |

Raw (unpadded) `QEMU_EFI.fd`/`QEMU_VARS.fd` are kept next to each padded image;
the vars seed is the stock `QEMU_VARS_64M.fd`. All runs use a fresh vars copy.
Artifacts: `/home/lshan/xlt/t112/{minA,minB,minM2}/`, `/home/lshan/xlt/t112/xlt-min*`
and `tcg-min*` serials.

## 4. TCG reference (2 GiB, pflash, `-M virt,gic-version=3 -accel tcg`)

Command (no ESP, firmware-only; ACPI path, no `-dtb`):
```
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 \
  -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=<variant>/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=<copy-of-QEMU_VARS_64M.fd> \
  -display none -serial file:tcg.serial -monitor none -no-reboot
```
| Variant | serial bytes | sha256 (prefix) | DxeCore | HOBLIST | ArmTimerDxe.efi | BdsDxe / Shell> |
| --- | --- | --- | --- | --- | --- | --- |
| M0 | 25,234 | `70878f4e0287b052…` | off 1,800 | off 2,018 | off 9,806 | 23,603 / 25,213 (Shell>) |
| M2 | 9,823 | `8a27f46c0d599ef2…` | off 1,800 | off 2,018 | off 9,806 | **none** — stops after ArmTimerDxe |
| M1 | 22,522 | `61a68b62798902ee…` | 0x478B4000 | off 2,018 | off 9,560 | 21,100 / 22,501 (Shell>) |

M0/M1 reach `Shell>`; M0 marker times on TCG: DxeCore 0.363 s, HOBLIST 0.383 s, ArmTimerDxe 0.504 s, BdsDxe 65.877 s (Bds boot-option timeouts with no ESP), Shell> 70.930 s; M2 stalls right after the ArmTimerDxe load because the
periodic timer never fires (Bds progress needs it). M1 has no virtio driver
lines and no boot options beyond the internal Shell.

## 5. xlt results (`-M xlt -accel xlt`, 2 GiB, same firmware, HEAD code)

Binary under test: `/home/lshan/xlt/t98-qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
(112,278,744 B, sha256 `300a4b2bd13a74f2a2f64b07c3098f773cef8324538390cadb3047c358a23069`)
plus the matching xlt build from the 274136f snapshot (HEAD 0427d72 is docs-only).

| Variant | run time | serial bytes | last content |
| --- | --- | --- | --- |
| M0 | 600 s (timeout) | **9,987** | `Loading driver … ArmTimerDxe.efi` (off 9,806) then `ASSERT [DxeCore] …/Mem/Pool.c(): Tail->Signature == (('p')|('t'<<8)|(('a')|('l'<<8))<<16)` (off 9,823) |
| M2 | 420 s (timeout) | **9,823** | stops after the ArmTimerDxe load line; **no assert** |
| M1 | 600 s (timeout) | **1,574** | stops after the second DxeIpl load (`Loading PEIM at 0x00047FF0160 EntryPoint=0x00047FF5B34 DxeIpl.efi`); no assert, no DXE |

M0 is the key reproduction: the minimal serial-only firmware asserts in
`CoreFreePool`/pool tail signature (`'ptal'`) immediately after ArmTimerDxe
starts, i.e. the same pool-corruption class as the full DEBUG firmware but with
graphics/DisplayEngine/0xAF removed.

M2 is the discriminating control: with the timer never armed, xlt produces a
9,823-byte serial identical in length and marker offsets to TCG M2, and the
pool assert is gone. The only difference from TCG M2 is an address chosen for
DxeIpl (`0x47EF1240` vs `0x47FF0240`, first diff offset 1,499); everything else
compares equal, so **timer/IRQ injection is necessary for the corruption** on
this path.

## 6. TCG writer follow-up (for code's pool watch)

The earlier t111 plugin capture (full firmware) is superseded for this variant;
with clear-memory disabled the 0xAF fill is gone, so any remaining corruption
must come from real pool writes. Minimal next step for t110: run the same
plugin (`/tmp/t111/memwrite.so` style) against M0 on TCG, filter stores to the
freed `'ptal'` object and to `gHandleList`/pool heads, and compare with the xlt
serial stop.

## 7. Minimal reproduction commands

TCG (M0):
```
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 \
  -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/tmp/vars.fd \
  -display none -serial file:tcg.serial -monitor none -no-reboot
```
xlt (M0):
```
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/tmp/vars-xlt.fd \
  -display none -serial file:xlt.serial -monitor none -no-reboot
```
`/tmp/vars.fd`/`/tmp/vars-xlt.fd` are fresh copies of `QEMU_VARS_64M.fd`.

## 8. Observations / limitations

- Removing the graphics stack is enough to reproduce the pool corruption
  under xlt with a 2 GiB machine; no ESP/XNULOADER/payload is needed.
- Removing virtio (M1) shifts xlt to an earlier, different stall: it stops at
  DxeIpl (1,574 B) and never reaches DXE, so M1 is not a pool-corruption
  reproducer (TCG M1 still boots to Shell).
- The timer-off variant stalls in Bds on TCG too, so it cannot prove "timer is
  the only cause"; it proves it is necessary for reaching the corruption.
- No repository files were modified; this report plus the scratch firmware in
  `/home/lshan/xlt/t112/` are the deliverables.

## 9. Artifacts

| Path | Content |
| --- | --- |
| `/home/lshan/xlt/t112/minA/QEMU_EFI_64M.fd` | M1 (virtio removed) sha `ff631aa9…` |
| `/home/lshan/xlt/t112/minM2/QEMU_EFI_64M.fd` | M2 (timer off) sha `8531e067…` |
| `/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd` | M0 sha `39143b63…` |
| `/home/lshan/xlt/t112/tcg-min2.serial` | M0 TCG 25,234 B |
| `/home/lshan/xlt/t112/xlt-min2.serial` | M0 xlt 9,987 B (Pool.c assert) |
| `/home/lshan/xlt/t112/tcg-minM2.serial` | M2 TCG 9,823 B |
| `/home/lshan/xlt/t112/xlt-minM2.serial` | M2 xlt 9,823 B |
| `/home/lshan/xlt/t112/tcg-minA.serial` | M1 TCG 22,522 B |
| `/home/lshan/xlt/t112/xlt-minA2.serial` | M1 xlt 1,574 B (DxeIpl stall) |
