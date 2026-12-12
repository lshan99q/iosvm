# P2.4 BdsDxe stall: GIC group gate investigation

Status: root cause narrowed, trial fix regressed at a later DxeCore assert. Not an
accepted P2.4 boot. No commit.

## Symptom

AAVMF `DEBUG` firmware on `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 2G`
reaches BdsDxe, prints all drivers, then four ANSI screen clears and becomes
completely silent. The short 24,866-byte serial tail is the same with and
without the virtio-blk ESP; qtree confirms the ESP transport is
`virtio-mmio-bus.31` and all 32 virtio-mmio slots exist. Removing the ESP does
not remove the stall, so the fault is not virtio-blk enumeration.

PC sampling (`XLT_P2_PC=1`) shows the guest is executing, not WFI-suspended,
at 500-610M instructions. Samples are in DxeCore's event code, consistent with
`BdsWait` calling `WaitForEvent(2)` and `CoreWaitForEvent` busy-polling
`CoreCheckEvent` plus `CoreSignalEvent(gIdleLoopEvent)`. The one-second timer
event created by Bds never expires.

## GIC state

Disabled-event injection showed PPI 27 (virtual timer) pending, enabled,
priority 0x80, PMR 0xff, but:

    gicd=0x12 igrpen=1 pmr=0xff iena=0x6c000000 grp=0 prio=0x80

`grp=0` is Group 0; only Group 1 is enabled in IGRPEN1. Therefore no IRQ.

QEMU's GICv3 without security extensions resets `GICD_CTLR` to `DS|ARE`
(0x50; DS=0x40, ARE=0x10), while the P2 engine initialised it to 0.
`ArmGicV3Dxe.c` only reconfigures all interrupts to non-secure Group 1 when it
observes `GICD_CTLR.DS` set. With DS clear, the firmware leaves PPIs in Group 0.

Trial: initialise the engine's `GICD_CTLR` to `0x50`. The firmware then reads
0x50, writes 0x52, and IGROUPR0 becomes 0xffffffff.

## Result of the trial

`-m 2G` DEBUG now reaches 10,660 bytes and loads `ArmTimerDxe.efi`, then:

    ASSERT [DxeCore] .../MdeModulePkg/Core/Dxe/Hand/Handle.c(72):
        CR has Bad Signature

GIC state after the reconfiguration is:

    gicd=0x52 igrpen=1 pmr=0xff iena=0x6c000000 grp=0xffffffff prio=0x80

PPI 27 remains pending, but no `P2IRQ` was recorded. The new assert replaces the
Bds stall and is not accepted. The trial reset is therefore **not** committed.

## Other checks

* CNTPCT_EL0 (0xdf01) is present in this worktree and returns a nonzero delta;
  it was missing from committed 1b4d96a. The firmware selects
  `ArmGenericTimerVirtCounterLib`, so Bds uses CNTVCT/CNTV and PPI27, not CNTPCT.
  A separate virtual-timer PPI27 fixture passes with `xlt-p2.3-ok` 1..3 ticks.
* `make -C xlt test`: 5/5 pass.
* `xlt/qemu/p2/run.sh`: PASS 259/19/419/316/26 B.
* `xlt/qemu/p1/run.sh`: PASS.
* Distro AAVMF 60 s: 78-byte banner unchanged.

## Files / reproduction

Worktree changes are diagnostic only in `xlt/src/p2.cpp`: GICD_CTLR reset trial,
`XLT_TIMER`, `XLT_IRQ`, `XLT_GICDBG`, `XLT_P2_PC`, CNTPCT probe. QEMU was rebuilt
as `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64`.

## Next

1. Decide whether the GICD_CTLR DS reset is a valid engine fix; the Handle.c
   assert and missing `P2IRQ` must be understood first. Revert to 0 for the
   baseline if the regression cannot be resolved.
2. Recheck why `gic_irq_pending` does not call `take_irq` after group1 is set
   (pstate I bit, `CoreCheckEvent`/TPL, ICC state), and compare with the
   working PPI27 fixture.
3. Add CNTPCT_EL0 to the committed timer path if it is still absent at HEAD.
4. Only then target 12G + ESP + XNULOADER acceptance.
