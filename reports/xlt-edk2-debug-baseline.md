# TCG reference: DEBUG ArmVirtQemu boot beyond DxeCore

Status: reference captured, reproducible 3/3. Task t79 (attempt `26be2116-aef7-4acb-a7ec-58001aa6c8a9`).
Purpose: give a line-by-line oracle for the `dup v0.16b, w2` / SIMD work on the DEBUG firmware,
so a fixed `xlt` can be diffed against TCG without re-running TCG.

## 1. Inputs (do not rebuild)

| Input | Size | sha256 |
| --- | --- | --- |
| `edk2-debug/QEMU_EFI_64M.fd` (pflash bank 0) | 67,108,864 | `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11` |
| `edk2-debug/QEMU_VARS_64M.fd` (vars seed, copied per run) | 67,108,864 | `1b48a28501c746199b144895ee2c2a5e256b8b36cdc902886d29af6e8a72246d` |
| TCG QEMU (`xlt` machine patches not involved) | — | `efe5cd1f05838bb96534eb08d76a1ac87f5e7d5eef17c155364f51e68a3f84fe` |
| xlt QEMU used for the comparison (HEAD f5f5ac2 build) | 112,324,440 | `dcb6b039e086ebc765ca398e8422a39e7837fd9f080b1b193b50afe65e521186` |

Firmware build: EDK2 `ArmVirtPkg/ArmVirtQemu.dsc`, `-b DEBUG -D DEBUG_PRINT_ERROR_LEVEL=0x80000004`
(see `reports/xlt-p2-edk2-debug.md` for build commands). Padded from the 2 MiB raw FD with `0xff`.

## 2. Exact TCG command

```sh
qemu-system-aarch64 \
  -M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 12G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=<scratch>/vars.fd \
  -dtb /tmp/t61/xlt.dtb \
  -display none -serial file:<scratch>/tcg.serial.log -monitor none -no-reboot
```

`vars.fd` is a fresh byte copy of `QEMU_VARS_64M.fd` for every run (the shell writes NVRAM).
`-dtb /tmp/t61/xlt.dtb` is the xlt machine's own FDT, used so TCG sees the same memory map as
`-M xlt`; without it addresses/ECAM differ and the comparison loses meaning.
Runner: `/home/lshan/xlt/t79/run_ref.py` (fresh vars, 0.1 s serial polling, first-hit marker
offsets/timings, stop after `Shell>` +1 s).

## 3. Repeatability

Three runs, byte-identical:

| Run | bytes | sha256 | wall |
| --- | --- | --- | --- |
| `tcg1` | 26,403 | `86f07d0602f7f27e5cd35aa2f1d156bb13a70415c65c7d34ce2fe3c5cfc3e248` | 12.037 s |
| `tcg2` | 26,403 | same | 12.033 s |
| `tcg3` | 26,403 | same | 12.03 s |

All markers repeat within ±0.01 s; the serial content is deterministic (writes depend only on
the firmware, vars seed and DTB). IMG/ESP is not needed to reach `Shell>`: the firmware's
built-in shell is loaded from the FV, so the reference run uses no ESP/payload.

## 4. Ordered markers (byte offsets into the serial log)

| Offset | End | Time (run3) | Line |
| --- | --- | --- | --- |
| 1800 | 1860 | 0.352 s | `Loading DXE CORE at 0x000478EB000 EntryPoint=0x000478F38F8` |
| 1860 | 2018 | — | `add-symbol-file .../DxeCore.dll 0x478EB000 ...` |
| 2018 | 2056 | — | `HOBLIST address in DXE = 0x33FA35018` |
| 2056 | 2434 | — | 6 × `Memory Allocation 0x...` (0x47FFF000 down, then 0x478CB000, 0x47FB5000) |
| 3474 | 3713 | 0.502 s | `Loading driver at 0x0033FE11000 EntryPoint=0x0033FE1A6E0 DevicePathDxe.efi` |
| 14229 | 14490 | — | `Loading driver ... BdsDxe.efi` |
| 24980 | 25118 | 5.823 s | `BdsDxe: loading Boot0001 "EFI Internal Shell" from Fv(64074AFE-340A-4BE6-94BA-91B5B4D0F71E)/FvFile(7C04A583-9E3E-4F1C-AD65-E05268D0B4D1)` |
| 25278 | 25505 | — | `Loading driver ... Shell.efi` |
| 25505 | 25534 | 5.874 s | `UEFI Interactive Shell v2.2` |
| 26382 | 26403 | 10.886 s | `Shell> ` + ANSI reset/foreground/background sequences |

81 `Loading driver` lines are emitted, in this order with their offsets:

```
3474 DevicePathDxe        3713 PcdDxe            3962 FdtClientDxe      4209 RuntimeDxe
4474 SecurityStubDxe      4724 MetronomeDxe       4985 HiiDatabase       5233 SerialDxe
5549 ReportStatusCodeRouterRuntimeDxe             5797 DpcDxe            6038 VirtioFdtDxe
6323 FaultTolerantWriteDxe                       6617 ResetSystemRuntimeDxe
6864 ArmGicDxe            7138 tftpDynamicCommand 7421 httpDynamicCommand
7734 VariablePolicyDynamicCommand                8047 LinuxInitrdDynamicShellCommand
8329 SetupBrowser         8578 SmbiosDxe          8818 CpuMmio2Dxe       9072 PciHotPlugInitDxe
9320 QemuRamfbDxe         9773 LogoDxe           10003 ArmCpuDxe        10241 ArmTimerDxe
10507 DisplayEngine      10796 DriverHealthManagerDxe                 11064 SmbiosPlatformDxe
11564 RamDiskDxe         11803 HighMemDxe       12053 VirtNorFlashDxe  12320 WatchdogTimer
12589 PciHostBridgeDxe   13120 VariableRuntimeDxe                   13399 CapsuleRuntimeDxe
13704 MonotonicCounterRuntimeDxe                   13988 RealTimeClock    14229 BdsDxe
14490 PlatformHasAcpiDtDxe                         14735 PlatformDxe    15006 ConPlatformDxe
15280 ConSplitterDxe     15566 GraphicsConsoleDxe                    15835 TerminalDxe
16088 DiskIoDxe          16348 PartitionDxe     16574 Fat              16839 EnglishDxe
17082 UdfDxe             17316 VirtioFsDxe      17555 VirtioBlkDxe     17795 VirtioNetDxe
18038 VirtioScsiDxe      18279 VirtioRngDxe     18528 VirtioSerialDxe  18801 QemuKernelLoaderFsDxe
19309 VlanConfigDxe      19538 MnpDxe           19760 ArpDxe           19988 Dhcp4Dxe
20212 Ip4Dxe             20437 Udp4Dxe          20669 Mtftp4Dxe        20894 TcpDxe
21134 UefiPxeBcDxe       21382 ScsiBus          21628 ScsiDisk         21883 NvmExpressDxe
22195 BootGraphicsResourceTableDxe                 22458 PciBusDxe       22716 VirtioPciDeviceDxe
22956 Virtio10           23192 VirtioGpuDxe     23433 UhciDxe          23669 EhciDxe
23905 XhciDxe            24147 UsbBusDxe        24388 UsbKbDxe         24655 UsbMassStorageDxe
25278 Shell
```

Four driver starts fail benignly in this configuration (the reference contains them; do not
treat them as regressions): at 9395 `QemuRamfbDxe` Not Found, 11144 `SmbiosPlatformDxe` Not
Found, 12668 `PciHostBridgeDxe` Unsupported, 18885 `QemuKernelLoaderFsDxe` Not Found.

## 5. Layout normalization (addresses differ between engines)

xlt prints every firmware address as TCG + `0x43000` (same image, different load address),
e.g. TCG `0x000478EB000` / `0x000478F38F8` vs xlt `0x0004792E000` / `0x000479368F8`.
Therefore a raw byte diff is meaningless: the first raw mismatch is at offset **1500**
(inside the `DxeIpl.dll`/`DxeIpl.efi` address fields). The correct comparison is:

1. copy the xlt serial bytes;
2. for every `0x[0-9A-Fa-f]+` token in `0x47xxxxxx`/`0x00047xxxxxx` form, subtract `0x43000`
   (keep the same printed width; do not touch GUIDs, hashes or file paths);
3. byte-compare against `tcg3.serial.log` at the same offsets.

After this normalization xlt's entire current serial (1,860 bytes) matches the TCG prefix
**exactly** (`match_all=True` in the harness), so the ladder below is stated in TCG offsets.

## 6. Current xlt status and first divergence point

Current build: HEAD `f5f5ac2`, `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64`
(sha above), `xlt/build/xlt` 10,723,480 B.

```sh
timeout 400 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 12G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=vars-xlt.fd \
  -display none -serial file:xlt-current.log -monitor none -no-reboot
```

Observed: rc 70 after 259 s wall, serial **1,860 bytes**, sha256
`43a2e956a4d7724cb6e689bb32b34700434976e80c8cfddd06f148af98952948`; last lines are the
`DxeCore.efi`/`Loading DXE CORE` pair; stderr
`xlt: unsupported P2 instruction 4e083c02 at 4794cd14` = `mov x2, v0.d[0]` (vector-to-GPR
extract). The previously reported `dup v0.16b, w2` at 0x4794cd0c is already fixed.

First divergence point: normalized offset **1860** exactly (end of the `Loading DXE CORE`
line). In raw bytes it is 1500 due to the address delta. There is no semantic divergence
before the stop; xlt's prefix is identical after normalization.

## 7. Acceptance ladder (normalized offsets; reproducible)

| Step | Normalized byte count (xlt must have at least) | What must match | Current |
| --- | --- | --- | --- |
| 0 | 1860 | end of `Loading DXE CORE` line | PASS (current) |
| 1 | 2056 | `HOBLIST address in DXE = 0x33FA35018` | not yet |
| 2 | 3713 | first `Loading driver ... DevicePathDxe.efi` line | not yet |
| 3 | 14490 | `Loading driver ... BdsDxe.efi` | not yet |
| 4 | 25118 | `BdsDxe: loading Boot0001 "EFI Internal Shell" ...` | not yet |
| 5 | 25534 | `UEFI Interactive Shell v2.2` | not yet |
| 6 | 26403 | `Shell>` prompt (full serial) | not yet |

A fixed xlt that reaches the next blocker must satisfy: normalized prefix equality up to its
own byte count, and byte count >= the next row. For debugging, use the first missing row
(e.g. if bytes = 2100 and prefix matches, DXE reached the HOB line but not the first driver).

## 8. Artifacts

`/home/lshan/xlt/t79/`: `run_ref.py`, `tcg1.serial.log`, `tcg2.serial.log`,
`tcg3.serial.log` (all sha `86f07d06…`), `tcg{1,2,3}.markers.txt`, per-run vars copies,
`tcg{1,2,3}.stderr`, `xlt-current.log` (sha `43a2e956…`), `xlt-current.stderr`.

Reproduce: run `run_ref.py` twice (expect identical sha), then run the xlt command above,
normalize its addresses as in §5 and compare prefixes.
