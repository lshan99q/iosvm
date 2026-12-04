# EDK2 DEBUG firmware build and the first xlt failure

Status: **build OK, TCG reaches the UEFI Shell, xlt dies before the first serial byte.**
The DEBUG firmware cannot yet replace the distro pflash for DXE symbolication, because the
engine stops during SEC with a bad guest memory access. This report records the build, the
boots, the EDK2-source identification of the 0x479219D4 global, and the exact next blocker.

## 1. Firmware build

Tree: `/home/lshan/xlt/qemu-8.2.2/roms/edk2` (edk2 submodule shipped in the QEMU 8.2.2
tarball). Host toolchain installed: `gcc-aarch64-linux-gnu 4:13.2.0-7ubuntu1` (13.3.0),
`acpica-tools` (iasl). `uuid-dev` was already present.

```
cd /home/lshan/xlt/qemu-8.2.2/roms/edk2
make -C BaseTools -j16
export WORKSPACE=$PWD
export GCC5_AARCH64_PREFIX=aarch64-linux-gnu-
source edksetup.sh
build -a AARCH64 -t GCC5 -b DEBUG -p ArmVirtPkg/ArmVirtQemu.dsc \
      -D DEBUG_PRINT_ERROR_LEVEL=0x80000004 -n 16
```

One source-tree fix was needed before the build would parse: the shipped
`MdePkg/Library/MipiSysTLib/mipisyst` submodule is incomplete and `MdePkg.dec` pointed at its
missing `library/include`; the include line was removed from `MdePkg.dec` (scratch tree, not the
repo). BaseTools and the platform build then succeeded (build total 34 s after caches).
Build log: `/tmp/t69/edk2-build3.log`.

## 2. Artifacts (scratch, not in the repo)

Directory `/home/lshan/xlt/edk2-debug/`:

| file | bytes | sha256 |
| --- | --- | --- |
| `QEMU_EFI.fd` (FV, raw build) | 2,097,152 | `153fff89ea6e9c0bc56d08b5e41e7f5c854d3e47584ba6369b747856b7f88f47` |
| `QEMU_VARS.fd` (build vars template) | 786,432 | `8b634c1e6bd11607850b69111f6c4dbd1583dbbd1460dac72dbacbdc1a4a130a` |
| `QEMU_EFI_64M.fd` (pflash-padded, 0xff) | 67,108,864 | `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11` |
| `QEMU_VARS_64M.fd` (padded) | 67,108,864 | `1b48a28501c746199b144895ee2c2a5e256b8b36cdc902886d29af6e8a72246d` |

Also copied: `ArmVirtQemu.map`, `DxeCore.map`, `Shell.map` (sym files for debugging the new
build). The raw 2 MiB FV and 768 KiB vars template must be padded to the 64 MiB pflash banks;
the padded files are the ones the commands below use.

## 3. TCG reference boot

```
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 7G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/tmp/t69/vars-tcg.fd \
  -dtb /tmp/t61/xlt.dtb -display none -serial file:/tmp/t69/tcg-debug.log \
  -monitor none -no-reboot
```

Serial (26,403 bytes) contains the full DEBUG load trace and reaches:

```
[Bds]Booting EFI Internal Shell
BdsDxe: loading Boot0001 "EFI Internal Shell" ...
Loading driver at 0x001FC760000 EntryPoint=0x001FC7684BC Shell.efi
UEFI Interactive Shell v2.2
```

Key bases printed by the firmware itself: DxeCore `Loading DXE CORE at 0x000478EB000
EntryPoint=0x000478F38F8`; BdsDxe `Loading driver at 0x001FFCD5000
EntryPoint=0x001FFCDA290`; Shell `0x001FC760000`. DxeCore FV HOB `0x47931010 - 0x47F9C50F`.
So the new firmware is healthy on TCG and its maps cover DXE/BDS.

## 4. xlt boot of the same firmware fails in SEC

```
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/tmp/t69/vars-xlt.fd \
  -display none -serial file:/tmp/t69/xlt-debug.log -monitor none -no-reboot
```

Result: exit code 70, **serial log 0 bytes**, stderr:

```
xlt: guest MMIO read failed addr=ffffffff14000400 size=1
xlt: guest MMIO read failed
```

The machine's own fatal path is `xltm_fatal("guest MMIO read failed", 70)` for a host memory
read outside RAM/pflash. GDB on the QEMU host (break `xltm_fatal`) shows the call stack
`xltm_fatal <- xltm_read_mem(addr=0xffffffff14000400,size=1) <- xlt_host_read <-
JIT-generated code`, with the engine's guest register block still `pc=0`, all x[0..30]=0,
`sp=0x1ff800000`. Breaking `xlt_host_read` and logging every call gives the tail:

```
R addr=0x45cc size=0x4      (instruction fetch in SEC)
R addr=0x45d0 size=0x4
R addr=0 size=0x8           <-- 8-byte guest read from address 0 (pflash FD header)
R addr=0xffffffff14000400 size=0x1   <-- then a byte read from the value just loaded
```

The 8 bytes at address 0 are the FD reset vector: `00 04 00 14 ff ff ff ff`, i.e. the 64-bit
value `0xffffffff14000400`. The next access dereferences that value as a data pointer. TCG
executes the same image fine, and the first bytes of the distro `efi64.fd` are identical
(`b #0x1000` then `0xff`), so this is an engine-side addressing/state bug hit while executing
ArmVirtQemu SEC, not a firmware bug and not an "unsupported instruction" decoder error (there
is no decoder diagnostic; the engine instead issues a host read with a wild address).

Consequence: the DEBUG firmware cannot be used to symbolicate the distro 0x479219D4 stop until
the engine gets past SEC. The exact guest PC/instruction that produced the zero-based load is
not visible without engine-side instrumentation (the JIT keeps PC in host registers; the
materialized `xlt_cpu_regs` at the fatal point is stale at pc=0).

## 5. EDK2 source identification of the 0x479219D4 global (correction: gBds, not gCpu)

The earlier hypothesis "global 0x478ee930 is gCpu" is **wrong**. EDK2 source in this tree:

- `MdeModulePkg/Core/Dxe/DxeMain/DxeProtocolNotify.c:26`:
  `{ &gEfiBdsArchProtocolGuid, (VOID **)&gBds, NULL, NULL, FALSE },`
- `MdeModulePkg/Core/Dxe/DxeMain/DxeMain.c:24`: `EFI_BDS_ARCH_PROTOCOL *gBds = NULL;`
- `MdeModulePkg/Core/Dxe/DxeMain/DxeMain.c:580`: `gBds->Entry (gBds);`
- `MdePkg/Include/Protocol/Bds.h`: `EFI_BDS_ARCH_PROTOCOL` has one member `Entry` (offset 0);
  GUID `{0x665E3FF6,0x46CC,0x11D4,{0x9A,0x38,0x00,0x90,0x27,0x3F,0xC1,0x4D}}` =
  `gEfiBdsArchProtocolGuid` (`MdePkg/MdePkg.dec:1078`).

Distro-run evidence matching this: the 13-entry `mArchProtocols` table at TCG
`0x478ecee8` has entry #4 `{ guid=0x478ec0f0, storage=0x478ee930, ... }`, and the bytes at
`0x478ec0f0` are exactly `665E3FF6 46CC 11D4 9A38 0090273FC14D` (little-endian), i.e.
`gEfiBdsArchProtocolGuid`; `storage=&gBds`; the callback `0x478e52ec` is the architect
protocol notify that stores the located interface into `&gBds`. In the old distro TCG boot
`[0x478ee930]=0x1ffd444c0` (BdsDxe's EFI_BDS_ARCH_PROTOCOL) and `Entry` at `[0x1ffd444c0]`
is run; in xlt the storage stayed 0 and `gBds->Entry` was called as NULL. So 0x479219D4 is a
BDS-arch handoff null dereference, with the BDS driver (BdsDxe) not installed/notified in xlt,
not a gCpu/FlushDataCache issue.

Symbolication of the old distro addresses from the new maps is not valid (different build);
with the new firmware xlt never reaches DXE, so the name identification above is from EDK2
source plus the on-wire node/GUID bytes, not from a new-map lookup.

## 6. Verdict and next step

- The build side is solved: minimal DEBUG ArmVirtQemu firmware (2 MiB FV, ERROR+LOAD prints)
  boots TCG to `Shell>` in seconds and provides maps for DxeCore/BdsDxe/Shell.
- The xlt side is blocked in SEC by a wild host read: `xlt_host_read(addr=0xffffffff14000400,
  size=1)` right after an 8-byte read of guest address 0. The engine must be instrumented to
  dump the guest PC/instruction (or the JIT block id) at the moment of the failing host read;
  the machine's `xlt_cpu_regs` is not materialized at that point.
- Until then, the first known xlt stop with a working DXE remains the distro image's
  0x479219D4, whose global is now identified as `gBds` from EDK2 source.

## 7. Reproduction files

- firmware: `/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd`, `QEMU_VARS_64M.fd`, maps;
- logs: `/tmp/t69/tcg-debug.log` (26,403 B), `/tmp/t69/xlt-debug.log` (0 B),
  `/tmp/t69/xlt2.err` (`guest MMIO read failed addr=ffffffff14000400 size=1`),
  `/tmp/t69/gdb2.log` (RSP log of every `xlt_host_read` up to the fatal);
- machine: `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64` (20:59 build),
  engine `/home/lshan/iosvm&o/xlt/build/xlt` (20:52).

## Appendix A — 64M vs 2M pflash geometry and guest-PC capture (follow-up)

### What was passed to xlt (original run)

The original t69 xlt run already used the 64 MiB padded pair, not the 2 MiB raw FD:

```
-drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd
-drive if=pflash,format=raw,file=/tmp/t69/vars-xlt.fd        # copy of QEMU_VARS_64M.fd
```

`QEMU_EFI_64M.fd` = 67,108,864 B sha256 2b7fa1f7…; `QEMU_VARS_64M.fd` = 67,108,864 B sha256 1b48a285… — the same geometry as the distro pair (`efi64.fd`/`vars-base.fd`, both 67,108,864 B).

### Retry matrix

| Input pair | pflash geometry | result |
| --- | --- | --- |
| QEMU_EFI_64M.fd + QEMU_VARS_64M.fd (fresh vars copy) | 64 MiB + 64 MiB | rc 70, serial **0 B**, stderr `xlt: guest MMIO read failed addr=ffffffff14000400 size=1` (unchanged) |
| distro efi64.fd + vars-base.fd | 64 MiB + 64 MiB | rc 124 at 60 s, serial **78 B**: `UEFI firmware (version 2024.02-2ubuntu0.10 …)` — engine runs |
| raw QEMU_EFI.fd (2,097,152 B) | 2 MiB requested | QEMU rejects: `device requires 67108864 bytes, block backend provides 2097152 bytes` |

Conclusion: it is **not a pflash geometry problem** — the 2 MiB FD cannot even be attached, and our 64 MiB pair has exactly the distro geometry while the distro pair boots. The early death is firmware-code-path-specific (the DEBUG SEC takes a path the distro SEC does not, and the engine diverges on it).

### Guest PC capture

`XLT_READLOG=1` prints each host read with the current block-entry PC. Full log `/tmp/t69/readlog.err` (1,761 lines). The last 20 distinct block PCs before the failing read:

```
0x5228 0x6164 0x6180 0x52ac 0x6198 0x52b0 0x52bc 0x49e0 0x49f0 0x49f4
0x49f8 0x49fc 0x4a00 0x4a04 0x4a08 0x4a0c 0x4a58 0x4a60 0x3d18 0x2034
0x3dc4 0x2000 0x47e0 0x4818 0x42d0
```

The two decisive reads:

```
READ addr=0000000000000000 size=8 pc=00000000000042d0
READ addr=ffffffff14000400 size=1 pc=00000000000042d0
```

Block 0x42d0 disassembles as `… add x1,x19,#0xf; mov x0,x19; and x19,…; ldr x7,[x0]` (0x42d8–0x42e4). With `x19 = 0` at block entry, `ldr x7,[x0]` at **0x42e4** reads address 0 and receives the FD reset-vector word `0xffffffff14000400`; the same block then uses that word as a pointer for `ldrb w0,[x28,#1]` (0x45a4/0x45d4/…), producing the wild 1-byte read at `0xffffffff14000400`.

Block-entry register comparison at 0x42d0:

| reg | TCG | xlt |
| --- | --- | --- |
| x19 | 0x4007feb0 | 0x0 |
| x22 | 0xffffffd8 | 0x0 |
| x24 | 0x4007feb0 | 0x0 |
| x30 (caller) | 0x4818 | 0x4818 |

So the first bad instruction is `ldr x7,[x0]` at **0x42e4**, but the divergence is upstream: TCG enters 0x42d0 from 0x4818 with x19/x24 = 0x4007feb0 and x22 = 0xffffffd8; xlt has zeros for all three. `XLT_TRACE` cannot cover this because it only traces the P2 interpreter after MMU/GIC enable; this is the pre-MMU JIT path. Next instrumentation target for code: blocks 0x47e0 / 0x4818 (caller) — dump guest x19/x22/x24 at those block entries, or add a per-block PC+regs ring to the JIT dispatcher.

Artifacts: /tmp/t69/retry/{xlt64.log,xlt64.err,xlt-distro.log,xlt2m.err}, /tmp/t69/readlog.err, /tmp/t69/tcg-bp/tcgbp.json (TCG 0x42d0 registers).
