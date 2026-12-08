# P2.5 framebuffer: `-M xlt` publishes fw_cfg in the device tree and owns a ramfb console

Status: QEMU side complete and verified; the payload screenshot (1,125×2,436 panel parity)
still needs the exp 7G run described in §6.
Base: `feat/xlt-translator` @ `2ea6fa6`.  Patch: `xlt/qemu/patches/0003-hw-arm-xlt-ramfb-display.patch`.

## 1. Symptom

`xlt/qemu/p2/boot.sh` already passes `-device ramfb` for both machines, and P2.4 added fw_cfg to
`-M xlt`.  Nevertheless every `-M xlt` capture was QEMU's **640×480 placeholder**: a QMP
`screendump` returned a surface of exactly 640×480 with `lit = 1044 / 307,200` pixels (0.34 %),
identical at t = 1 s and t = 240 s, and QEMU never printed a `RAMFBWRITE`, i.e. the guest never
wrote `etc/ramfb`.  `-M virt` captures the real panel, so the harness and the firmware assets were
not the problem.

The firmware log explains the guest side: `QemuRamfbDxe` was rejected while dispatching —

```
Error: Image at 000BFD3E000 start failed: Not Found
```

and EDK2's `QemuRamfbDxe` contains exactly one such path:

```c
if (!QemuFwCfgIsAvailable ()) {
  DEBUG ((DEBUG_ERROR, "Ramfb: no FwCfg\n"));
  return EFI_NOT_FOUND;
}
```

## 2. Root cause: the firmware's fw_cfg client is DT-driven

ArmVirtQemu links `OvmfPkg`'s `QemuFwCfgLibMmio`, not the x86 port-I/O library.  Its
`QemuFwCfgInitialize()` locates the registers through the device tree:

```c
Status = FdtClient->FindCompatibleNodeReg (FdtClient, "qemu,fw-cfg-mmio",
                                           &Node, &Reg, &RegSize);
if (EFI_ERROR (Status)) {
  return;                        /* mFwCfgSelectorAddress = mFwCfgDataAddress = 0 */
}
```

(`OvmfPkg/Library/QemuFwCfgLib/QemuFwCfgLibMmio.c`.)  `-M xlt` had the fw_cfg *device* but no
`/fw-cfg` node, so both addresses stayed 0, `QemuFwCfgIsAvailable()` returned FALSE, and
`QemuRamfbDxe` bailed out **before** it writes `etc/ramfb`
(`OvmfPkg/QemuRamfbDxe/QemuRamfb.c`, `InitializeQemuRamfb`).  The `ramfb` device model itself only
needs `fw_cfg_find()` (`hw/display/ramfb.c:140-155`) — that is why the device could be present and
still never receive a configuration: the device and the firmware's fw_cfg client have different
requirements, and P2.4 documents (MACHINE-SPEC §3/§10.3, FDT-NOTES §2/§6) only encoded the
device-side one.  The DMA path has the same dependency: it also reads `FW_CFG_F_IS_DMA` from the
interface-version bitmap, which needs the register base in the first place.

So the earlier statement "the fw_cfg DT node is optional" was wrong; the P2.4 reduced-DT runs
never disproved it because they only looked at serial markers.  Those docs are corrected in this
change.

## 3. Fix (`hw/arm/xltm.c`, 49 added lines)

1. `xltm_build_fdt()` publishes the same node `hw/arm/virt.c` emits, before `/flash@0`:
   `/fw-cfg@9020000`, `compatible = "qemu,fw-cfg-mmio"`, `reg = <0x0 0x09020000 0x0 0x18>`,
   `dma-coherent`.
2. The machine instantiates `ramfb` by default (dynamic sysbus child, already allowed by
   `machine_class_allow_dynamic_sysbus_dev()`), so `-display none` alone always has console 0 for
   QMP `screendump`.  An explicit `-device ramfb` is still honoured: the machine walks the
   remaining `-device` options with `qemu_opts_foreach()` and skips its own instantiation.
   This part carries over the approach exp prototyped in `/data2/xlt-work/t252/xltm-ramfb.diff`;
   its debug `error_report()` in `hw/display/ramfb.c` is **not** carried over (that file is
   pristine).

## 4. Evidence

EDK2-only boot (`-M xlt -accel xlt -m 1G -smp 1 -display none -no-reboot`, pflash code + fresh
vars, QMP socket; no payload, no 12 GiB image), `p2/display-selftest.sh`:

| build | t = 1.1 s | t = 19.5 s | t = 38.3 s | verdict |
|---|---|---|---|---|
| pre-fix binary `fab4218b…` | 640×480, lit 1044 (0.34 %) | 640×480, lit 1044 | 640×480, lit 1044 | placeholder for the whole boot |
| this patch `980e0128…` | 640×480, lit 1044 (0.34 %) | **800×600**, lit 0 (surface just published) | **800×600, lit 18,405 (3.83 %)** | PASS |

The 800×600 frame is the TianoCore boot logo with `Start boot option` underneath (the boot manager
console) — i.e. the EDK2 GOP on ramfb, which is the same path the payload's loader uses.  The
sequence 640×480 → 800×600 → lit is exactly the transition from QEMU's placeholder to a
guest-programmed surface.  Both the implicit-device path and an explicit `-device ramfb` produce
the identical result; the pre-fix binary does not, which isolates the DT node as the cause.

Fixtures with this binary:

```
xlt/qemu/p1/run.sh                      PASS (parity, determinism, failure behaviour)
xlt/qemu/p2/run.sh                      PASS 5/5 — p2-mmu 259 B, p2-semihost 19 B,
                                        p2-exc 419 B, p2-irq 316 B, p2-exc-off 26 B
                                        (xlt output byte-identical to TCG)
p2/display-selftest.sh                  PASS both with and without -device ramfb
```

## 5. Artifacts

| artifact | value |
|---|---|
| patch | `xlt/qemu/patches/0003-hw-arm-xlt-ramfb-display.patch`, 124 lines, sha256 `f5036404acb76d356b2767772d91e564f6f7cd485f7ec46a933a03f4ea33e6fa` |
| applies | `git apply` cleanly onto pristine `qemu-8.2.2` after 0001+0002; result byte-identical to the built tree |
| QEMU binary | sha256 `980e0128ba18ac349baf7bdf6b3b318769facd2cb567fd011fcdc5254aa95461`, 116,722,448 B |
| libxlt.a used | sha256 `1278f97e7799bf3c4b7988cbf8ad6864480806709f1693bd5979784752d9e75f` |
| selftest | `xlt/qemu/p2/display-selftest.sh` (payload-free: EDK2 only, 240 s cap, 800×600 + 1 % lit pixel gate) |
| frames/logs | `/data3/xlt-work-t252/{run-before,run2,selftest-auto,selftest-dev}/` |

Patch series order: `0001` accelerator, `0002` machine, `0003` this change; `build-xlt.sh` keeps
applying `patches/*.patch` in order, so no build-script change was needed.

## 6. What is still open (exp / P2.5)

* **Payload panel.** This proves the firmware can program ramfb; it does not prove the payload
  programs 1,125×2,436 XR24 and that the capture matches `xlt/qemu/p2/BOOT-BASELINE.md`.  The exp 7G run needs
  the patched QEMU (0001–0003) and should assert the first frame is ≥1,125×2,436 before comparing
  any sha256 — a 800×600 or 640×480 capture means the payload has not reached `ramfb_phone_screen()`.
* **Placeholder window.** Before the guest programs the surface, QMP returns QEMU's 640×480
  placeholder with non-zero pixels (0.34 % lit).  A capture gate must therefore key on the
  *dimensions* (and ideally the TianoCore→payload transition), not on "non-black".
* **Guest GL replay.** The 750×1624 IOSurface and host-GL replay remain P3 (MACHINE-SPEC §10.4);
  this change only makes the P2.5 ramfb capture meaningful.  virtio-gpu / PCIe is still absent and
  is not on the P2.5 critical path.
* **SMP.** P2.5 parity still needs the cooperative four-vCPU machine; `max_cpus` is 1 today and the
  framebuffer fix is independent of that.

## 7. Delivery (isolated, not merged)

Work happened in a throwaway copy, `/data3/xlt-work-t252/repo`, seeded from `git archive 2ea6fa6`;
the shared worktree was only read.  Two commits on top of the snapshot:

1. `hw(xlt): give the xlt machine a firmware-visible fw_cfg and a ramfb console` — the QEMU patch
   file under `xlt/qemu/patches/`, `p2/display-selftest.sh`, the corrected P2 docs, and the patches
   README entry.
2. `docs(xlt): report the P2.5 framebuffer root cause and measurements` — this report.

Exports in `/data3/xlt-work-t252/out/`: `0001-*.patch`, `0002-*.patch` (`git am` cleanly onto
`2ea6fa6`), `p25-all.diff`, and `0003-hw-arm-xlt-ramfb-display.patch` for the pristine QEMU tree.

Gates on the isolated tree: `tools/provenance-check.py` clean (837 tracked files),
`tools/check-links.py` 57 problems / 432 references (baseline 57/432), `tools/check-spdx.py`
72 of 203 unlabelled (baseline).  `bash -n` on the new script; the committed `display-selftest.sh`
was re-run from a fresh checkout and printed `PASS (guest owns an 800x600 ramfb surface)`.
