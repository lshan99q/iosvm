# `-M xlt` machine specification for P2.4

This is the implementation contract for growing the custom `-M xlt` machine from P2.3 (fixtures,
no firmware) to a payload boot with EDK2 and the xnuloader. It turns the research in
[FDT-NOTES.md](FDT-NOTES.md) into concrete addresses, sizes, interrupts and device-tree values so
the machine can be written and reviewed against a fixed target. [PLAN.md](PLAN.md) is the phase
plan; [ARM-DETAILS.md](ARM-DETAILS.md) is the register-level reference for exceptions, the GIC and
the timer.

Every choice below is either copied from QEMU 8.2.2 `virt` (`hw/arm/virt.c` in a QEMU 8.2.2 tree)
or was verified with the boot experiments recorded in FDT-NOTES.md §4. Values that differ from the
task brief are called out explicitly.

## 0. Decisions at a glance

* The machine is CPU-less from QEMU's point of view (no `ARMCPU`, no TCG): it owns the guest state
  and starts the engine from the accelerator's `setup_post`, as P1/P2.3 already do.
* RAM starts at `0x40000000` and its size comes from `-m`. The `/memory` node must carry exactly
  that base and size; EDK2 asserts both.
* The device tree is written at `0x40000000` (start of RAM) before the guest starts, matching
  `PcdDeviceTreeInitialBaseAddress`.
* Firmware comes from **two pflash banks**: code at `0x00000000`, variables at `0x04000000`,
  64 MiB each, `-drive if=pflash` attached through `pflash0`/`pflash1` object aliases.
* The ESP disk is **virtio-mmio** (`-device virtio-blk-device,drive=esp0`), not PCIe. Decision in
  §9; no PCIe host bridge is modelled in P2.4.
* PSCI is the `HVC` conduit; the machine answers the 32-bit and 64-bit function IDs listed in §7.
* Display is not required for P2.4: serial-only (`-display none`) is the acceptance path, and the
  fw_cfg device and its DT node are created so that the firmware can find fw_cfg, and the machine
  instantiates `ramfb` itself in P2.5 (no command-line change needed).

## 1. Address map

| Region | Base | Size | Notes |
|---|---|---|---|
| pflash bank 0 (code) | `0x00000000` | 64 MiB | `-drive if=pflash,readonly=on,file=$AAVMF_CODE.fd`; reset vector and EDK2 code live here |
| pflash bank 1 (vars) | `0x04000000` | 64 MiB | `-drive if=pflash,format=raw,file=$vars.fd`; UEFI variable store |
| GIC distributor | `0x08000000` | 64 KiB | engine-owned GICv3 model; DT `arm,gic-v3` first reg entry; mirrors `virt`'s `VIRT_GIC_DIST`. No QEMU `TYPE_ARM_GICV3` device is created. |
| GIC redistributor | `0x080A0000` | 128 KiB per vCPU | engine-owned; P2.6 instantiates `smp.cpus` frames (`-smp 4` ⇒ 4 × 128 KiB = 0x80000, `0x080A0000`–`0x080A7FFF`) and the DT `reg` follows the vCPU count. The `0xF60000` window `virt` reserves has room for 123 frames; frames 0..N-1 are modelled, a foreign frame answers only its `GICR_TYPER` so firmware can enumerate them |
| PL011 UART | `0x09000000` | 4 KiB | serial console, `-serial stdio` |
| fw_cfg | `0x09020000` | 0x18 | data `+0x00`, selector `+0x08`, DMA `+0x10` (`virt` uses the same layout, hw/arm/virt.c:1283-1302: `fw_cfg_init_mem_wide(base + 8, base, 8, base + 16)`) |
| virtio-mmio transports | `0x0A000000` | 32 × `0x200` | slot *i* at `0x0A000000 + i*0x200`, same as `virt` (hw/arm/virt.c:1052-1090) |
| loader payload | `0xF0000000` | payload size | written by `-device loader`, see §6 |
| RAM | `0x40000000` | `-m` bytes | 12 GiB ⇒ `0x40000000..0x340000000`; 7 GiB ⇒ `..0x200000000` |
| DTB | `0x40000000` | ≤ 512 KiB | inside RAM at its base, written before the guest starts |
| stack (fixture mode only) | RAM top − 8 MiB | 8 MiB | P1's `-kernel` fixtures; not used in firmware mode |

Ordering matters: the pflash banks are below the GIC, the GIC and UART sit in the first 256 MiB of
the address space, and RAM starts at 1 GiB exactly as on `virt`. Keeping the same map is what makes
the xnuloader's compiled platform table (`gic_dist 0x08000000`, `gic_redist 0x080A0000`,
`uart 0x09000000`) work unchanged.

### vCPU count: resolved in P2.6

`-M xlt` now runs `min(smp.cpus, 4)` guest vCPUs cooperatively on the single `xlt-guest` host
thread (see [`SMP-PLAN.md`](SMP-PLAN.md) §0 and the P2.6 status block there): 20,000-instruction
round-robin slices, per-vCPU `CpuRegs`/system registers/GICR frame/timers, one process-wide block
cache and one process-wide translation cache. `-smp 1` is unchanged byte-for-byte in the P2
fixture suite; `-smp 4` boots EDK2 to an 800×600 ramfb console.

The analysis below is kept as the decision record.

### (historical) one vCPU vs the baseline's four

P2.3 delivered a single-vCPU engine GIC. The captured HomeScreen baseline (`-smp 4`, guest
`cpus=4`) reaches the UI that this spec is meant to reproduce, while the single-vCPU probe only
reached the boot logo; HakiOS also expects four processor entries, and with one it runs its clock
about 8× slow. P2.4 must therefore decide, before implementing more devices, between:

* **Four vCPUs, time-sliced cooperatively on one host thread** (recommended to evaluate first for
  P2.5 parity). The guest sees four CPUs; the engine switches between them at block or timer
  boundaries. No true concurrency, so no atomic-ordering exposure and no TCG-style HMP races.
  Cost: four GICR frames, four CPU contexts (x0–x30/SP/EL/DAIF), four timer instances, PSCI
  `CPU_ON`/`AFFINITY_INFO` answers per CPU, and a scheduler that keeps the guest from starving.
* **Four vCPUs as real parallel engine threads** (P3, not P2.5). Closest to hardware, but it
  re-introduces exactly the TCG HMP-style races that produced iosvm's `_pset0` panic; it needs
  per-vCPU block caches, explicit memory-ordering barriers and a real interrupt/shootdown protocol
  before it can be trusted.

Whichever is chosen, the address map changes the same way: four GICR frames are
`4 × 128 KiB = 0x80000` bytes, so the redistributor range grows from `0x080A0000` + 128 KiB to
`0x080A0000`–`0x080A7FFF` (still inside `virt`'s `0xF60000` REDIST window — 123 frames fit), and
the DT needs four `/cpus/cpu@0..3` nodes (each with `reg` = its MPIDR affinity) plus the `/psci`
capability cells `cpu_on = 0xC4000003`, `cpu_off = 0x84000002`, `migrate`, which is the node shape
`virt` emits and EDK2 + HakiOS already accept for four CPUs. The alternative — convincing
XNU/HakiOS to run with one processor — is cheaper to build but must be validated against the ~8×
clock slowdown before it can be called parity.

Until that decision the address map is written for one vCPU and is marked provisional. This is a
scope question, not a bug in P2.3.

### The DTB-vs-RAM-base conflict

EDK2 reads the device tree from the fixed address `0x40000000`
(`PcdDeviceTreeInitialBaseAddress`, ArmVirtQemu.dsc:204) and separately requires the `/memory`
node's base to equal `0x40000000` (QemuVirtMemInfoPeiLibConstructor.c:33-89). So the DTB cannot be
moved to a "safe" address outside RAM without breaking the firmware, and RAM cannot start anywhere
else without breaking the memory assertion.

`virt` resolves this by writing the FDT into the first bytes of RAM
(`virt_machine_done()` → `arm_load_dtb(info->dtb_start, ...)`, hw/arm/virt.c:1668-1686) and
letting EDK2 consume it during PEI, before general-purpose memory allocation starts. `-M xlt`
must do the same:

1. build the FDT after RAM and devices exist (machine init), with `qemu_fdt_*` helpers;
2. write it to `0x40000000` (RAM base) and keep the total size ≤ 512 KiB;
3. start the guest only afterwards — starting from `accel_setup_post` guarantees this ordering
   (system/vl.c:2621 machine init → 2713 CLI devices realize → 3764 `accel_setup_post`);
4. never place machine-owned data (payload copies, framebuffer, stacks) in the first 512 KiB of
   RAM; everything the machine itself needs goes above, e.g. the loader payload at `0xF0000000`
   and the fixture stack at the top of RAM.

Where EDK2 moves its working copy of the DTB is an EDK2 internal; xlt only has to honour the
placement contract above. (Unverified detail, not load-bearing: whether ArmVirt PrePi copies the
DTB or the firmware simply never reuses the first pages. The empirical evidence is that `virt`
boots with the DTB inside RAM, and so do the reduced-DT runs T2/T3.)

### Device deltas vs the reference capture

The reference capture ([`BOOT-BASELINE.md`](BOOT-BASELINE.md) §7) ran on stock `virt`, which has
more devices than `-M xlt`. The ones that differ, and why they are safe to omit:

| `virt` device | Address | `-M xlt` | Why / risk |
|---|---|---|---|
| GICv3 ITS | `0x08080000` + 128 KiB | **not provided** | only needed for MSI (PCIe/virtio-pci); EDK2 boots without it and the firmware path uses virtio-mmio. **P2.5+ risk**, not a P2.4 gate |
| PL031 RTC | `0x09010000` + 4 KiB | **not provided** | EDK2's RTC driver uses the `pl031` DT node and falls back to the generic timer when absent; add only if a boot stage stalls on RTC/date access |
| PCIe host bridge + ECAM | ECAM `0x10000000` (low) / `0x4010000000` (high, RAM > 3 GiB) | **not provided** | the ESP is virtio-mmio; PCIe would drag in ECAM, ranges, INTx/MSI and an ITS model (§8) |
| ITS `msi-map`, PIO window | — | **not provided** | same PCIe bucket |
| `fw_cfg` ACPI tables (`etc/table-loader`) | via fw_cfg | **not provided** (fw_cfg exists only for ramfb) | EDK2's `PlatformHasAcpiDtDxe` then installs the DeviceTree protocol instead of ACPI; firmware-side discovery is DT-driven in ArmVirtQemu either way, and XNU gets its DT from xnuloader, so DT-only is the intended P2.4/P2.5 configuration. Verify on the first full boot |
| `ramfb` | via fw_cfg DMA | provided option | needed for screenshot parity, not for serial markers (§3) |
| 12 GiB RAM at `0x40000000`, file-backed | `0x40000000` | same (with `-m 12G`) | the payload and the APFS image assume the documented RAM size |

The GIC redistributor also grows with the vCPU count (`0x80000` for four vCPUs), see
TODO(vCPU count) above.

## 2. Device wiring

| Device | MMIO | IRQ (DT form) | INTID |
|---|---|---|---|
| PL011 | `0x09000000` 4 KiB | `<0 1 4>` (SPI 1, level-high) | 33 |
| virtio-mmio slot *i* | `0x0A000000 + i*0x200` | `<0 16+i 1>` (SPI 16+i, edge) | 48+i |
| generic timer, secure EL1 physical | — | `<1 13 4>` (PPI 13) | 29 |
| generic timer, NS EL1 physical | — | `<1 14 4>` (PPI 14) | 30 |
| generic timer, virtual | — | `<1 11 4>` (PPI 11) | 27 |
| generic timer, NS EL2 physical | — | `<1 10 4>` (PPI 10) | 26 |

Notes:

* DT `interrupts` cells are `<type number flags>`: type 0 = SPI (INTID = number + 32), type 1 = PPI
  (INTID = number + 16); flags 4 = level-high, 1 = edge-rising. This is the standard GIC binding
  and matches QEMU's own nodes (hw/arm/virt.c:862-905 and 1052-1120).
* **The GIC is engine-owned; the machine only routes IRQ lines.** The distributor, the
  redistributor (including `WAKER`) and the entire `ICC_*` CPU interface are modelled inside
  `xlt/src/p2.cpp`, reached through the GICD/GICR MMIO windows above and through trapped system
  registers. The machine implements no GIC register and creates no GIC device: QEMU
  `TYPE_ARM_GICV3` must not be instantiated because its CPU interface needs a real ARMCPU
  (`hw/intc/arm_gicv3_common.c:395,401`, `hw/intc/arm_gicv3_cpuif.c:2807`), and `-M xlt` has none.
  Devices deliver through the QEMU-side ABI `xlt_engine_set_irq(engine, intid, level)`
  (`xlt/src/libxlt_c.h:55`), which takes the architectural INTID directly. PL011 is wired as
  INTID 33 (SPI 1) by `xltm_irq_handler()` at `hw/arm/xltm.c:225`/`:232`; TX and RX share the PL011
  line. virtio-mmio slot *i* must use INTID 48+i in P2.4. There is no `gicv3_set_irq()`
  line-number translation in xlt — the SPI→INTID conversion (`+32`) happens at the call site. The
  delivered P2.3 model and its quirks are summarised in
  [`docs/xlt-translator.md`](../../../docs/xlt-translator.md) and in [NOTES.md](NOTES.md).
* The four timer PPIs are exactly what EDK2's `ArmVirtTimerFdtClientLib` expects: it reads four
  `<type number flags>` triples and sets `PcdArmArchTimerSecIntrNum/IntrNum/VirtIntrNum/HypIntrNum`
  (ArmVirtPkg/Library/ArmVirtTimerFdtClientLib/ArmVirtTimerFdtClientLib.c:46-104). The virtual timer
  is **PPI 27**, not 30 — PPI 30 is the non-secure EL1 physical timer. (The task brief's "PPI 30
  virtual timer" is off by three; keep the mapping in the table above.)
* PSCI needs no interrupt. fw_cfg needs no interrupt.

### pflash properties

Both banks are `cfi.pflash01` devices, created and mapped exactly as `virt` does
(hw/arm/virt.c:1119-1187):

```c
DeviceState *dev = qdev_new(TYPE_PFLASH_CFI01);
qdev_prop_set_uint64(dev, "sector-length", 256 * KiB);   /* VIRT_FLASH_SECTOR_SIZE */
qdev_prop_set_uint8 (dev, "width", 4);
qdev_prop_set_uint8 (dev, "device-width", 2);
qdev_prop_set_bit (dev, "big-endian", false);
qdev_prop_set_uint16(dev, "id0", 0x89);
qdev_prop_set_uint16(dev, "id1", 0x18);
qdev_prop_set_uint16(dev, "id2", 0x00);
qdev_prop_set_uint16(dev, "id3", 0x00);
qdev_prop_set_string(dev, "name", "xlt.flash0");         /* or virt.flash0 */
qdev_prop_set_uint32(dev, "num-blocks", bank_size / (256 * KiB));
object_property_add_child(OBJECT(machine), name, OBJECT(dev));
object_property_add_alias(OBJECT(machine), "pflash0", OBJECT(dev), "drive");
```

with `bank_size = 64 MiB` → `num-blocks = 256`, bank 0 mapped at `0x0` and bank 1 at
`0x04000000` (nonsecure address space). The `pflash0`/`pflash1` aliases are what makes
`-drive if=pflash` attach; without them the drives are rejected.

**Correction to the brief:** `virt` uses 256 KiB sectors, not 64 KiB. EDK2's `NorFlashQemuLib`
hard-codes `QEMU_NOR_BLOCK_SIZE` to 256 KiB and builds the `VirtNorFlash` device from the DT node,
so the machine and the firmware must agree. Use 256 KiB; the DT node (`bank-width = 4`, both banks
in one `reg`) is unchanged by this choice.

The firmware code bank must be mapped **read-only**; QEMU's pflash honours the drive's `readonly`
flag, and EDK2 will not touch it. The vars bank is writable; a fresh copy of `AAVMF_VARS.fd` is
mandatory for reproducible tests (§8).

## 3. fw_cfg and display

fw_cfg is created unconditionally during machine init, like `virt`:

```c
FWCfgState *fw_cfg = fw_cfg_init_mem_wide(base + 8, base, 8, base + 16,
                                          &address_space_memory);
fw_cfg_add_i16(fw_cfg, FW_CFG_NB_CPUS, 1);
```

with `base = 0x09020000` (data at +0, selector at +8, 8-byte data port, DMA at +16). This is
cheap, matches `virt`, and makes the display path work later without touching the machine:

* QEMU's `ramfb` device finds the fw_cfg through `fw_cfg_find()`, requires DMA to be enabled, and
  publishes the `etc/ramfb` file (hw/display/ramfb.c:138-155). `-device ramfb` therefore attaches
  to `-M xlt` with no additional machine code.
* EDK2's `QemuRamfbDxe` turns that file into a GOP (OvmfPkg/QemuRamfbDxe/QemuRamfb.c:255-260), and
  the xnuloader writes its own 1125×2436 configuration through the same file.
* P2.4's acceptance run is `-display none` + serial. If the loader finds no GOP it prints
  `no display` and the kernel still boots; SpringBoard rendering is a P2.5 concern (screenshot
  parity).

The machine also instantiates the `ramfb` display by default, so `-display none` plus a QMP
screendump always has a console, and P2.5 does not have to add `-device ramfb` on the command line
(an explicit `-device ramfb` is still honoured and is not duplicated; the machine scans the
remaining `-device` options with `qemu_opts_foreach()` and skips its own). The device stays a
dynamic sysbus child (`machine_class_allow_dynamic_sysbus_dev()`), which is what makes the
`graphic_console_init(dev, 0, …)` in `hw/display/ramfb-standalone.c:41` map to console 0.

The fw_cfg **device-tree node is required**, not cosmetic: ArmVirtQemu links `OvmfPkg`'s
`QemuFwCfgLibMmio`, whose `QemuFwCfgInitialize()` finds the registers with
`FdtClient->FindCompatibleNodeReg(FdtClient, "qemu,fw-cfg-mmio", …)`
(`OvmfPkg/Library/QemuFwCfgLib/QemuFwCfgLibMmio.c`) and leaves both addresses zero when the node is
missing. `QemuFwCfgIsAvailable()` then returns FALSE, `QemuRamfbDxe` bails out with
`EFI_NOT_FOUND` *before* it writes `etc/ramfb` (`OvmfPkg/QemuRamfbDxe/QemuRamfb.c`, "Ramfb: no
FwCfg"), EDK2 reports `Error: Image at … start failed: Not Found`, and a QMP screendump can only
ever return QEMU's 640×480 placeholder. The machine therefore publishes `/fw-cfg@9020000` (data
`0x09020000`, `size 0x18`, `dma-coherent`), the same shape `hw/arm/virt.c` emits; see
`patches/0003-hw-arm-xlt-ramfb-display.patch`. The reduced-DT boots in FDT-NOTES §4 only exercised
serial markers and so could not observe this.

## 4. Boot handoff

The machine starts the guest from `AccelClass::setup_post` (P1 behaviour, kept), i.e. after machine
init and after all `-device` options have realized. That ordering is load-bearing; see §6.

### CPU reset state for the firmware path

There is no `ARMCPU` in xlt, so the machine itself must present the state a real reset would:

| State | Value | Why |
|---|---|---|
| `PC` | `0x00000000` | reset vector in pflash bank 0; EDK2's entry point |
| `PSTATE` | `EL1h`, `DAIF` all masked, `SPSel=1` | reset EL; `virt` with no EL3/EL2 starts at EL1h |
| `MMU` | off (`SCTLR_EL1.M = 0`) | firmware enables it itself |
| `x0` | `0` | `virt` does **not** pass the DTB in x0; EDK2 reads the fixed address. Leave 0 (a future firmware following the arm64 boot protocol may expect `x0 = 0x40000000`, but EDK2 2024.02 does not) |
| `VBAR_EL1` | `0` | firmware installs its own vectors |
| `CNTFRQ_EL0` | `62500000` | 62.5 MHz, matches `virt` and QEMU's virtual-clock scaling |

With `-kernel <elf>` (fixture mode) the machine keeps P1's semantics instead: load the ELF, set
`PC` to its entry, put the stack at the top of RAM, and start from `setup_post`. `-kernel` is not
combined with pflash in P2.4; if both are given, fail with a clear message rather than silently
picking one (see FDT-NOTES §3 for what `virt` does with fw_cfg in that case).

### `-bios`

Do not implement `-bios` as a RAM load at `0x0`: bank 0 is a pflash device and EDK2 needs its CFI
semantics (and the `/flash` node) to keep variables. If a `-bios` convenience is wanted, map it to
"load this file into pflash bank 0's backing store" and document it; the supported contract is and
stays `-drive if=pflash`.

### `-device loader`

`-device loader,file=payload.bin,addr=0xF0000000,force-raw=on` is a `TYPE_LOADER` device that
registers a ROM blob; the blob is written into guest RAM by `rom_reset()` with
`address_space_write_rom()` (hw/core/loader.c:1250-1300) as part of the initial machine reset. No
CPU object is involved, so nothing extra is needed on a CPU-less machine except that `0xF0000000`
must be inside RAM — which it is for every `-m ≥ 7G` (`0x40000000 + 7 GiB = 0x200000000`). The
machine must not reserve the payload area or copy over it afterwards.

## 5. Device tree for `-M xlt`

Build the tree in this order with the `qemu_fdt_*` helpers (`include/sysemu/device_tree.h`); the
values are the ones the reduced-DT experiments validated. `RAMSIZE` is the `-m` value and
`RAMEND = 0x40000000 + RAMSIZE`.

```dts
/ {
    compatible = "linux,dummy-virt";
    #address-cells = <0x2>;
    #size-cells = <0x2>;

    psci {
        compatible = "arm,psci-1.0", "arm,psci-0.2", "arm,psci";
        method = "hvc";
        cpu_suspend = <0xc4000001>;
        cpu_off     = <0x84000002>;
        cpu_on      = <0xc4000003>;
        migrate     = <0xc4000005>;
    };

    memory@40000000 {
        device_type = "memory";
        reg = <0x0 0x40000000 RAMSIZE_HI RAMSIZE_LO>;   /* one node, even across 4 GiB */
    };

    cpus {
        #address-cells = <0x1>;
        #size-cells = <0x0>;
        cpu@0 {
            device_type = "cpu";
            compatible = "arm,cortex-a76";
            reg = <0x0>;
        };
    };

    timer {
        compatible = "arm,armv8-timer", "arm,armv7-timer";
        always-on;
        interrupts = <0x1 0xd 0x4>, <0x1 0xe 0x4>, <0x1 0xb 0x4>, <0x1 0xa 0x4>;
    };

    intc@8000000 {
        compatible = "arm,gic-v3";
        #interrupt-cells = <0x3>;
        interrupt-controller;
        #address-cells = <0x2>;
        #size-cells = <0x2>;
        reg = <0x0 0x08000000 0x0 0x10000>,
              <0x0 0x080a0000 0x0 0x20000>;   /* 128 KiB, one vCPU; 4 vCPU => 0x80000 */
        #redistributor-regions = <0x1>;
    };

    pl011@9000000 {
        compatible = "arm,pl011", "arm,primecell";
        reg = <0x0 0x09000000 0x0 0x1000>;
        interrupts = <0x0 0x1 0x4>;
    };

    flash@0 {
        compatible = "cfi-flash";
        reg = <0x0 0x0 0x0 0x4000000>,
              <0x0 0x4000000 0x0 0x4000000>;
        bank-width = <0x4>;
    };

    virtio_mmio@a000000 {        /* one node per transport, 0..31 */
        compatible = "virtio,mmio";
        reg = <0x0 0xa000000 0x0 0x200>;
        interrupts = <0x0 0x30 0x1>;    /* SPI 16 = INTID 48, edge-rising */
        dma-coherent;
    };

    chosen {
        stdout-path = "/pl011@9000000";
    };
};
```

Mandatory for the payload path (each one is read by an EDK2 driver; see FDT-NOTES §2):
`/memory`, `/intc`, `/timer`, `/pl011` (+ `/chosen/stdout-path`), `/flash`, `/psci` with
`arm,psci-0.2` and `method = "hvc"`, and at least the `/virtio_mmio` node that carries the ESP.

Optional / omitted on purpose: `/pmu`, `/its`, `/platform-bus`, `/pl031`, `/apb-pclk`,
`/chosen/bootargs`, `cpu-map`. The reduced-DT boots in FDT-NOTES §4 removed all of them without
losing the payload. `/chosen/bootargs` in particular is not consumed by the xnuloader — it builds
XNU's command line itself — so emit it only if `-append` is given, and do not rely on it.

`/chosen/stdout-path` is not decorative: `FdtSerialPortAddressLib` uses it to choose the serial
node (OvmfPkg/Library/FdtSerialPortAddressLib/FdtSerialPortAddressLib.c:168), and without it the
firmware has no console.

## 6. PSCI

The machine answers ``HVC`` calls from EL1 with the ARM PSCI 0.2/1.1 encodings (see ARM-DETAILS §3
for the conventions):

| Function | ID | Answer |
|---|---|---|
| `PSCI_VERSION` | `0x84000000` | `0x00010001` (1.1) |
| `PSCI_FEATURES` | `0x8400000A` | `0` for VERSION/SYSTEM_OFF/SYSTEM_RESET/CPU_ON/CPU_OFF/AFFINITY_INFO, `-1` otherwise |
| `SYSTEM_OFF` | `0x84000008` | machine exit, code 0; never returns |
| `SYSTEM_RESET` | `0x84000009` | machine reset/exit, code 0; never returns |
| `CPU_ON` | `0xC4000003` | `0` and the target vCPU starts at EL1h with `PC = entry`, `X0 = context`; `-4` (`ALREADY_ON`) if it is already on; `-2` (`INVALID_PARAMS`) for an MPIDR ≥ `smp.cpus` |
| `AFFINITY_INFO` | `0xC4000004` | `0` (ON) for a running vCPU, `1` (OFF) for a parked one, `-2` (`INVALID_PARAMS`) for an MPIDR ≥ `smp.cpus` or level ≠ 0 |
| `MIGRATE_INFO_TYPE` | `0x84000006` | `2` (no trusted OS); not required by the EDK2 sources cited here — answer it for completeness (hypothesis: firmware that probes migration support expects `2`) |

Both the 32-bit and the 64-bit forms must be accepted: EDK2's reset library sends the 32-bit
`SYSTEM_RESET`/`SYSTEM_OFF` IDs, while the loader and (hypothesis) XNU use the 64-bit
`CPU_ON`/`AFFINITY_INFO` forms. Unknown IDs return `-1` and must not crash the machine.

## 7. Test procedure

Run every step with a **fresh copy** of `AAVMF_VARS.fd`. A reused vars file keeps a boot order from
a previous device topology and silently falls back to the UEFI Shell; that produced false negatives
during the t26 research and will do the same here.

(a) **EDK2 boots with the reduced DT, virt + TCG.**

```
cp /usr/share/AAVMF/AAVMF_VARS.fd /tmp/vars.fd
# single-vCPU variant shown; the HomeScreen baseline uses -smp 4 (see TODO(vCPU count))
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 7G \
  -accel tcg,tb-size=384 -dtb /tmp/xlt-m24.dtb \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.fd \
  -drive if=pflash,format=raw,file=/tmp/vars.fd \
  -drive file=fat:rw:/tmp/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=/tmp/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -serial file:/tmp/serial.log -monitor none -no-reboot
```

Pass when the log shows the UEFI banner and the mapping table with `FS0:` (or the loader); fail if
it drops to `Shell>` with `map: No mapping found` (that means the DT lost the virtio transport or
`/pcie` was needed, i.e. the ESP was not virtio-mmio).

(b) **The same DT boots the payload.** Add `-device ramfb` only in P2.5. Pass when the log contains
`XNULOADER` and `Darwin Kernel Version` (the five-markers list in PLAN.md §5 is the P2.5 target).

(c) **Parity checklist for `-M xlt` once the machine exists.** Compare against a `virt` run with the
same payload, RAM and devices: same UEFI boot path, same `FS0:`/disk discovery, same loader output
up to the first XNU print, serial output byte-identical up to that point, exit code equal for
`SYSTEM_OFF`. Record any divergence in the order it appears.

## 8. ESP transport decision

**Decision:** the ESP is virtio-mmio. The `-M xlt` recipe attaches it with
`-drive file=fat:rw:esp,format=raw,if=none,id=esp0 -device virtio-blk-device,drive=esp0`.

Evidence: with a reduced DT (no `/pcie`), `-M virt` cannot see a `-drive if=virtio` disk (UEFI
Shell, no mapping), but boots the same payload when the disk is virtio-mmio (FDT-NOTES §4, T1 vs
T2/T3). `if=virtio` binds to virtio-pci on `virt`; xlt has no PCIe model.

If PCIe is ever needed (e.g. a future virtio-gpu-pci or NVMe path with the stock recipe), it would
drag in: an ECAM host bridge (low ECAM `0x10000000`, moving to `0x4010000000` once RAM passes
3 GiB), the PCIe memory window and PIO window, legacy INTx routing or a `msi-map` + ITS model for
MSI, `pci-host-ecam-generic` DT node, and a virtio-pci device model on top. That is a P3-scale
change and is **out of scope for P2.4**; the project recipe for `-M xlt` must use the virtio-mmio
form until then.

## 9. Three things most likely to be wrong

1. **DTB placement vs RAM.** Writing the FDT after the guest starts, above RAM, or at an address
   other than `0x40000000` breaks EDK2 twice (header read and memory-base assertion). Build it in
   machine init, write it at RAM base, and start the guest only in `setup_post`.
2. **pflash details.** 256 KiB sectors (not 64 KiB), `width 4`, `device-width 2`, `num-blocks =
   bank_size / 256 KiB`, the four id bytes, and the `pflash0`/`pflash1` object aliases. Getting the
   aliases wrong makes `-drive if=pflash` fail at startup; getting the sector size wrong makes
   EDK2's `VirtNorFlash` disagree with the device and corrupt variables.
3. **Interrupt numbering.** The DT uses SPI/PPI numbers with the type cell, the GIC's internal line
   numbering is different, and the virtual timer is PPI 27 (not 30). A wrong `interrupts` cell or a
   missing `/chosen/stdout-path` shows up as "firmware runs but nothing works" rather than a clear
   error.

Acceptance for P2.4 itself, beyond the payload: `make test-open` must not depend on building QEMU
(INTEGRATION.md rule); the machine must still boot the P1 fixtures unchanged under `-M xlt -accel
xlt`; and the `-M xlt` help string should name the firmware recipe.

## 10. P2.5 device plan and boot sequence

P2.4 proves that EDK2 and the xnuloader boot on serial. P2.5 adds the devices the home screen needs
and then checks the frame, so this section fixes the device set, the exact command line, the fw_cfg
and framebuffer contracts, and the boot timeline. Everything below is either already implemented in
the P2.4 machine (`hw/arm/xltm.c` in the patched tree) or is the delta P2.5 must add.

### 10.1 Needed for the first full payload boot, versus deferred

| Component | Status | Why it is in that column |
|---|---|---|
| pflash code + vars, generated DTB | **needed** (already in P2.4) | the CPU resets at `0x0` into EDK2; the DTB at `0x40000000` is EDK2's memory/GIC/timer contract (§1, §5) |
| virtio-mmio ESP | **needed** | EDK2 finds the disk only through `virtio,mmio` DT nodes (`OvmfPkg/Fdt/VirtioFdtDxe`) |
| PL011 | **needed** | all serial markers, and the harness reads them |
| GICv3 + generic timer | **needed** | `ArmGicDxe`/`TimerDxe` and XNU's clock |
| fw_cfg with DMA | **needed** | `-device ramfb` refuses to work without it (`hw/display/ramfb.c:138-155`); EDK2 reads it too |
| ramfb | **needed for parity, not for boot** | GOP + QMP screendump; without it the loader prints `no display (QEMU without -device ramfb)` and the kernel still boots |
| virtio tablet + keyboard | **needed for the input path** | the reference recipe passes both; SpringBoard's touch/idle behaviour is part of the home-screen target |
| virtio-mmio bus, 32 slots | **needed** | transports for the ESP and both input devices |
| PCIe/ECAM | deferred | ESP is virtio-mmio; the drag-in list is §9 |
| GICv3 ITS | deferred | MSI/PCIe only; EDK2 boots without `/its` ([FDT-NOTES.md](FDT-NOTES.md) §4) |
| PL031 RTC | deferred | optional; EDK2 falls back to the generic timer |
| virtio-gpu + host GL/metal replay | deferred to P3 | ramfb is the parity path; real GPU replay is ADR-013 work |
| virtio-net | deferred | nothing in the boot path needs it; the baseline recipe passes no NIC |

### 10.2 Per-device command line, transport and interrupt

The machine creates the transports, PL011 and fw_cfg itself; the command line only adds the drives,
the payload and the optional display/input devices.

| Device | How it is created | Transport / window | IRQ → INTID | Engine injection |
|---|---|---|---|---|
| firmware code | `-drive if=pflash,format=raw,readonly=on,file=<EDK2 CODE>` | `cfi.pflash01`, `0x00000000` + 64 MiB | — | — |
| firmware vars | `-drive if=pflash,format=raw,file=<vars.fd>` | `cfi.pflash01`, `0x04000000` + 64 MiB | — | — |
| DTB | machine-generated, no CLI | RAM `0x40000000`, ≤512 KiB | — | — |
| ESP disk | `-drive file=fat:rw:<tree>/esp,format=raw,if=none,id=esp0` + `-device virtio-blk-device,drive=esp0` | `virtio-mmio` slot, `0x0a000000 + 0x200*i` | SPI 16+i → INTID 48+i, edge | `xltm_virtio_irq_handler()` → `xlt_engine_set_irq(engine, 48 + n, level)` |
| serial | `-serial stdio` or `-serial file:<run>/serial.log` supplies the chardev; `serial_hd(0)` | `pl011_create()` sysbus, `0x09000000` + 4 KiB | SPI 1 → INTID 33, level | `xltm_pl011_irq_handler()` → `xlt_engine_set_irq(engine, 33, level)` |
| GICv3 | no QEMU device; engine model | GICD `0x08000000` + 64 KiB, GICR `0x080A0000` + 128 KiB per vCPU | PPIs 27/30 delivered at EL1; 26/29 in the DT | internal to the engine (no QEMU line) |
| generic timer | no QEMU device; engine model | — (CNTFRQ 62.5 MHz) | PPI 27 (virtual), PPI 30 (NS-EL1 physical) | internal to the engine |
| fw_cfg | machine: `fw_cfg_init_mem_wide(base + 8, base, 8, base + 16, &address_space_memory)` | sysbus MMIO regions: data `0x09020000`, selector `+0x08`, DMA `+0x10` | — | — |
| ramfb | `-device ramfb` | sysbus device, no MMIO; registers QEMU console 0 | — | — |
| tablet | `-device virtio-tablet-device` | `virtio-mmio` slot | SPI 16+i → INTID 48+i | same handler as the ESP |
| keyboard | `-device virtio-keyboard-device` | `virtio-mmio` slot | SPI 16+i → INTID 48+i | same handler as the ESP |

Notes that matter in practice:

* **`-global virtio-mmio.force-legacy=false` is part of the reference command line.** QEMU's default
  is `true` (`hw/virtio/virtio-mmio.c:750`); `virt` never sets it, the project recipe overrides it.
  Keep the override on `-M xlt` until a run proves the payload accepts the legacy transport —
  **hypothesis — verify at first boot** (the EDK2 driver reads the version field and accepts both,
  but the guest-side driver is what the recipe was tuned for).
* **Virtio slot numbering is allocation order, not address order.** `virt` creates the transports
  forwards but `qbus_realize()` prepends, so the first `-device` lands on a transport with a
  *higher* base address (`hw/arm/virt.c:1058-1072`). The machine must therefore put the matching
  IRQ in the DT node for every slot (SPI `16+i` for node `i`), which it does; do not assume the ESP
  is slot 0. **Hypothesis — verify at first boot** with `info qtree` or a `virtio*` trace.
* The PL011 is a `pl011_create()` sysbus device, not a machine-coded UART; RX and TX share one line
  and the engine only needs the INTID-33 injection. Input events reach the guest from QMP
  `input-send-event` (or a real display frontend); the harness does not need to send any to reach
  the home screen.
* The four timer PPIs are described in §2; the engine owns both counter and comparator state, so no
  QEMU timer device exists.

### 10.3 fw_cfg contract

The machine keeps the standard QEMU fw_cfg device; it is not hand-rolled, because `ramfb_setup()`
does `fw_cfg_find()` and rejects a machine without one, and because the DMA protocol and the file
directory are already there (`hw/nvram/fw_cfg.c:1177-1205`).

* Registers: data port at `0x09020000` (8 bytes wide), selector at `+0x08` (16-bit, big-endian),
  DMA address register at `+0x10` (16 bytes, little-endian descriptor). Passing a DMA address space
  is what sets `dma_enabled` (the machine does, matching `virt`'s `create_fw_cfg()`,
  `hw/arm/virt.c:1283-1302`).
* Files that matter: `etc/ramfb`, published by the `ramfb` device itself and written by EDK2's
  `QemuRamfbDxe` and again by the xnuloader; `FW_CFG_NB_CPUS`, which the machine sets (today `1`,
  must become the vCPU count); and the standard `FW_CFG_RAM_SIZE`/`FW_CFG_FILE_DIR` the device adds.
  `etc/table-loader` is intentionally absent, which is what puts EDK2's `PlatformHasAcpiDtDxe` on
  the DeviceTree path instead of ACPI ([FDT-NOTES.md](FDT-NOTES.md) §7). `etc/system-states` is
  only for S3 and `etc/e820` is x86-only; neither is needed.
* The fw_cfg DT node is **mandatory** for the firmware we boot. The `ramfb` *device* uses
  `fw_cfg_find()`, but EDK2's `QemuRamfbDxe` first calls `QemuFwCfgIsAvailable()`, and
  `QemuFwCfgLibMmio` only finds the registers through the DT node compatible with
  `qemu,fw-cfg-mmio` (§3). Without `/fw-cfg@9020000` the file is never written, `QemuRamfbDxe`
  returns `EFI_NOT_FOUND`, and the screenshot gate sees the 640×480 placeholder even though fw_cfg
  and the ramfb device both exist. Publish the node (data `0x09020000`, `size 0x18`, `dma-coherent`)
  as `hw/arm/virt.c` does.

### 10.4 Framebuffer and screendump

* **Programming the display.** The guest writes a 32-byte big-endian `RAMFBCfg` (`addr`, `fourcc`,
  `flags`, `width`, `height`, `stride`) to `etc/ramfb`; QEMU maps that guest RAM and creates a
  `DisplaySurface` with **exactly** the requested width, height and stride — there is no scaling or
  letterboxing anywhere in the path (`hw/display/ramfb.c:22-31`, `:47-104`, `:106-120`).
* **Resolution.** Three distinct things must not be conflated. **Panel:** the reference recipe
  programs the ramfb panel to `1125×2436` XR24 (`xnuloader/loader.c:4080-4081`,
  `ramfb_phone_screen()`), and the captured reference frame is 1,125×2,436; QMP `screendump`
  returns exactly this guest-programmed size, QEMU never scales. **Guest GL client:** the
  guest-side GL path draws into its own `750×1624` IOSurface (`host/metalwire/README.md:16`,
  `host/metalwire/PROTOCOL.md:23` and `:154`, `docs/gpu-acceleration-stage13-plan.md:142`,
  `docs/zh/stage29-metal-translation.md:77`); the guest composites that surface into the
  1125×2436 panel, so the two sizes differ by design and the ratio is not a coincidence. **Parity
  rule:** P2.5 byte/size parity is against the ramfb 1,125×2,436 capture from
  [BOOT-BASELINE.md](BOOT-BASELINE.md); the harness crops the top-left
  `min(1125, w) × min(2436, h)` of whatever QEMU returns, so a different *panel* resolution —
  including 750×1624 — is not comparable byte-for-byte (it fails parity rather than being
  rescaled). The 750×1624 client size is context for P3 host-GL replay, not for the P2.5 ramfb
  gate.
* **QMP `screendump` preconditions** (`ui/ui-qmp-cmds.c:331-397`): console 0 must exist (the
  `ramfb` device registers it with `graphic_console_init(dev, 0, …)`,
  `hw/display/ramfb-standalone.c:41`); the console must have a surface, i.e. the guest must have
  written `etc/ramfb` already (otherwise QMP returns `no surface`); the VM must be running and QMP
  must be in the `qmp_capabilities` state. No `device` argument is needed. The default output is PPM;
  `-display none` is fine because the console is software-only — no host window is required.
* **Machine default.** `-M xlt` instantiates `ramfb` itself (§3), so `-display none` is enough both
  for `boot.sh` and for `p2/display-selftest.sh`, a payload-free gate (EDK2 only, no 12 GiB image)
  that polls `screendump` and passes once the surface is at least 800×600 with >=1% lit pixels —
  the size EDK2's `QemuRamfbDxe` programs. It fails on the 640×480 placeholder, which is exactly
  what a missing fw_cfg DT node produces.
* **Harness check** ([BOOT-HARNESS.md](BOOT-HARNESS.md)): capture PPM via QMP, convert to PNG, crop,
  then require both PNG ≥ 30,000 bytes and a lit fraction ≥ 0.5 %, where "lit" means a pixel whose
  maximum channel is > 32. The size test alone false-positived on a 67,975-byte black-noise frame,
  so both conditions are the gate; the reference home screen is 322,078 bytes with lit 0.4339.

### 10.5 P2.5 boot sequence

1. **Machine init** (QEMU, before the guest): RAM from `-m`, pflash pair, 32 virtio-mmio transports,
   PL011, fw_cfg; the generated DTB blob is written at `0x40000000`; `-device loader` writes the
   payload at `0xF0000000` during the device reset (`hw/core/loader.c:1250-1300`).
2. **Guest start**: the accelerator's `setup_post` starts the engine at PC `0x0` (the pflash reset
   vector). EDK2's `QemuVirtMemInfo` reads the DTB at `0x40000000`, takes RAM size from `/memory`,
   and its GIC/timer/serial/virtio drivers consume the DT nodes from §5.
3. **EDK2 shell/BDS**: no ACPI tables (no `etc/table-loader`), so the DeviceTree protocol is
   installed and PCIe is not enumerated; the virtio-mmio ESP appears as a block device, the FAT
   driver reads `EFI/BOOT/BOOTAA64.EFI`, which is the xnuloader.
4. **XNULOADER**: finds the `XNUP` payload (loader device at `0xF0000000` or the ESP in
   `QEMU_ESP=1` mode), programs ramfb to 1125×2436, builds the Apple device tree and `boot_args`,
   copies the Mach-O kernel to its physical range, brings secondary CPUs up with PSCI `CPU_ON`
   (P2.5 SMP work), and jumps to XNU at EL1 with the MMU off.
5. **XNU**: early boot and `vm_page_bootstrap`, IOKit drivers, `MAC Framework successfully`, `lsd`
   (informational), framebuffer frames, home screen — the markers and timings are captured in
   [BOOT-BASELINE.md](BOOT-BASELINE.md) §5.

Deltas against `virt` and whether P2.5 accepts them:

| Delta | Acceptable? | Evidence / action |
|---|---|---|
| no ACPI tables, DT-only firmware | yes | EDK2 picks the DeviceTree protocol without `etc/table-loader`; FDT-NOTES §4 T2 boots this way |
| ESP on virtio-mmio instead of virtio-pci | yes | FDT-NOTES §4 T2 boots to XNULOADER; the PCIe/ITS drag-in is deferred (§10.1) |
| no ITS, no PL031 | yes for now | both are absent from the reduced-DT boots; add PL031 only if a boot stage stalls |
| fw_cfg DT node absent | yes | fixed MMIO base is what drivers use |
| 32 virtio-mmio slots | yes | same count and layout as `virt` |
| virtio tablet/keyboard present | required | part of the reference recipe; verify SpringBoard accepts input once the frame is up |

### 10.6 Hypotheses to verify at the first full boot

* `force-legacy=false` is truly required by the guest virtio drivers (if not, the flag can go).
* The first `-device` lands on a transport whose DT node carries the matching IRQ (all nodes do, so
  the payload should work either way; confirm the ESP's slot in `info qtree`).
* SpringBoard needs the virtio tablet/keyboard before the home screen is usable; if the frame comes
  up without them, they can move to P3 with the input path.
* Four vCPUs require four GICR frames (`0x080A0000–0x080A7FFF`) and `FW_CFG_NB_CPUS = 4`; both are
  pending the vCPU-count decision in §"TODO(vCPU count)".

## 11. References

* QEMU 8.2.2: `hw/arm/virt.c` (memmap 136-167, GIC node 536-612, timer 323-379, PL011 862-905,
  virtio 1052-1120, pflash 1119-1187, fw_cfg 1283-1302, machine_done 1668-1686, bootinfo
  2329-2336), `hw/arm/boot.c` (firmware path 1145-1200, PSCI node 435-508, memory node 412-437),
  `hw/core/loader.c` (rom_reset 1250-1300), `system/vl.c` (ordering 2621/2713/3764),
  `hw/intc/arm_gicv3.c` (input-line convention 324-350), `include/hw/intc/arm_gicv3_common.h:45`
  (`GICV3_REDIST_SIZE 0x20000`), `hw/display/ramfb.c` (fw_cfg contract 140-155, surface 59-130),
  `hw/display/ramfb-standalone.c` (console registration 41), `hw/nvram/fw_cfg.c` (mem-wide init
  1177-1205), `hw/virtio/virtio-mmio.c` (force-legacy default 750), `hw/input/virtio-input-hid.c`
  (tablet/keyboard types 317/535), `ui/ui-qmp-cmds.c` (screendump 331-397).
* EDK2 `edk2-stable202402`: `ArmVirtQemu.dsc:204` (DTB address), `QemuVirtMemInfoPeiLibConstructor.c`
  (memory node asserts), `ArmVirtTimerFdtClientLib.c`, `ArmVirtGicArchLib.c`,
  `ArmVirtPsciResetSystemLib.c`, `NorFlashQemuLib.c`, `VirtioFdtDxe.c`,
  `FdtSerialPortAddressLib.c`, `QemuRamfbDxe/QemuRamfb.c`.
* Local: [PLAN.md](PLAN.md) phases P2.4/P2.5, [FDT-NOTES.md](FDT-NOTES.md) experiments and
  per-node table, [BOOT-BASELINE.md](BOOT-BASELINE.md) the TCG reference capture this machine must
  reproduce, [ACCEPTANCE.md](ACCEPTANCE.md) the P2.5 gate,
  [ARM-DETAILS.md](ARM-DETAILS.md) GIC/timer/PSCI encodings,
  [../INTEGRATION.md](../INTEGRATION.md) accelerator hooks, `xlt/qemu/p1/NOTES.md` for the current
  machine, `xnuloader/loader.c` (payload magic, platform table, ramfb path) in the XNU tree.
