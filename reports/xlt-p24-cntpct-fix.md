# CNTPCT_EL0 and EDK2 timer waits

Status: CNTPCT_EL0 implemented and verified through both engines; the 12G DEBUG
boot still stops at 24,947 bytes with no `[Bds]Booting`, so this is not
sufficient for acceptance. No commit.

## Fix

`xlt/src/p2.cpp` now handles raw system register `0xdf01` (CNTPCT_EL0) in the
same `monotonic_ticks()` path as `0xdf02` (CNTVCT_EL0). `monotonic_ticks()` is
`CLOCK_MONOTONIC` nanoseconds / 16, i.e. 62.5 MHz, so CNTPCT and CNTVCT are
derived from one clock. The QEMU machine's `xltm_read_sysreg` already mapped
`0xdf01`/`0xdf02` to `QEMU_CLOCK_VIRTUAL/16`.

Timer sysregs audited:

| register | raw | state |
| --- | --- | --- |
| CNTFRQ_EL0 | 0xdf00 | implemented, 62500000 |
| CNTPCT_EL0 | 0xdf01 | **added** |
| CNTVCT_EL0 | 0xdf02 | implemented |
| CNTP_CTL/TVAL/CVAL | 0xdf11/0xdf10/0xdf12 | implemented |
| CNTV_CTL/TVAL/CVAL | 0xdf19/0xdf18/0xdf1a | implemented |
| CNTKCTL_EL1 | 0xc708 | read/write, value preserved |

Other timer-related encodings outside this set remain unimplemented and fall
through to the host callback (which currently returns 0). They are not used by
ArmVirtQemu's `ArmGenericTimerVirtCounterLib`.

WFI/WFE already set `wait_yield`; the interpreter then calls `timer_update()`,
raises pending PPIs 30/27 and takes a GIC IRQ if unmasked, otherwise sleeps
1 ms and retries. No additional WFI code was needed.

## Verification

Probe `/home/lshan/xlt/t95/cntprobe/cntprobe.elf`:

* `xlt run` rc0:
  `cntpct0=0x000002efabf9ce69`, `cntpct1=0x000002efac1b9da4`,
  `cntvct0=0x000002efabf9ce6c`, `cntvct1=0x000002efac1b9dab`.
* `-M xlt -accel xlt` rc0:
  `cntpct0=0x000002f043343725`, `cntpct1=0x000002f043560715`,
  `cntvct0=0x000002f043343727`, `cntvct1=0x000002f04356071f`.
  Both counters advance and agree.

Regressions:

* `make -C xlt test`: 5/5 (decode 654, exclusive 36, p2_idregs 66, p2_irq 35,
  vector smoke).
* `xlt/qemu/p2/run.sh --engine xlt`: PASS 259/19/419/316/26 B.
* `xlt/qemu/p1/run.sh`: PASS.
* Distro AAVMF 60 s: 78-byte banner unchanged.

## DEBUG run

The 12G DEBUG recipe was run with the QEMU 8.2.2 DEBUG firmware, ESP
`\\EFI\\BOOT\\BOOTAA64.EFI` (XNULOADER), startup.nsh and
`-device loader,file=/tmp/xltboot/payload.bin,addr=0xF0000000`.
Serial is `/tmp/t97debug/serial.log`.

Result: 24,947 bytes, stops after the fourth ANSI clear; no `[Bds]Booting`,
`BdsDxe:` or `== XNULOADER v3 ==`. The wait did not complete. This is the t94
GIC finding: PPI27 can stay Group0 because the engine resets `GICD_CTLR` to 0
and ArmGicV3Dxe only reconfigures groups when it sees `GICD_CTLR.DS`; the
t101 oracle additionally shows the group state lives in GICR_IGROUPR0, not
GICD_IGROUPR0. t100 must implement the GIC reset/group semantics plus the WFI
deadline check. CNTPCT was necessary but not sufficient.
