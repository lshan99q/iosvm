# xlt QEMU 8.2.2 patch series

Apply the patches in order to an unmodified QEMU 8.2.2 tree:

```sh
cd /path/to/qemu-8.2.2
for p in /path/to/xlt/qemu/patches/*.patch; do
    git apply "$p"
done
```

- `0001-accel-add-xlt-accelerator.patch`: the `xlt-accel` accelerator class,
  its mandatory `xlt-accel-ops` object, `CONFIG_XLT` wiring and the PL011
  dependency.
- `0002-hw-arm-add-xlt-machine.patch`: the `xlt-machine` board, PL011, ELF
  loader, host callbacks, the P2.1 `ArmSysRegs`/MMIO/BQL/semihosting
  handshake used by the MMU and semihosting fixtures, the P2.3 PL011 IRQ
  callback (`xltm_irq_handler` -> `xlt_engine_set_irq`, INTID 33), and the
  P2.4 firmware-mode pflash/DTB/fw_cfg/virtio-mmio devices.  The P2.4 EDK2
  boot gate is not yet met; see `xlt/qemu/p2/P2.4-STATUS.md`.
- `0003-hw-arm-xlt-ramfb-display.patch`: publishes the `qemu,fw-cfg-mmio` DT
  node (the firmware's DT-driven fw_cfg client needs it before
  `QemuRamfbDxe` will program `etc/ramfb`) and instantiates `ramfb` by
  default, so `-M xlt` has a real framebuffer for QMP screendumps.  See
  `xlt/qemu/p2/MACHINE-SPEC.md` §3/§10.3-10.4 and
  `reports/xlt-p25-framebuffer.md`.

- `0005-xlt-dma-wstore.patch`: reports every virtio-blk read segment
  (destination PA, length and source file offset) through
  `xlt_wstore_dma_seg()`, so `XLT_WSTORE`/`XLT_DMA_LOG` can tell a page whose
  bytes came from the device apart from one the guest stored itself. See
  `reports/xlt-memory-consistency-audit.md` and `src/wstore.h`.

`xlt/qemu/build-xlt.sh` performs this sequence on a disposable copy in
`$QEMU_WORK_DIR/qemu-8.2.2-xlt`, so the pristine tree stays untouched. On a
host where `git apply` is run from a parent repository that also contains the
QEMU source, use `git apply --directory=qemu-8.2.2 <patch>` from that parent,
or `patch -p1 -d qemu-8.2.2 < <patch>`.
