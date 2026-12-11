# t100 — GICv3 reset/group model and Bds IRQ delivery

## Result (current)

The engine-side GICv3 model now follows the t101 TCG oracle for the distributor,
redistributor and CPU interface reset/group state, and the distributor bitmap
registers use architectural absolute INTIDs (SPI 33 is word 1 bit 1, not word 0
bit 1).  P1/P2/tests pass, but the DEBUG AAVMF boot still stops before
`[Bds]Booting`; the t94 `Hand/Handle.c(72)` assertion is gone and the next stop is
a DxeCore pool assertion after `ArmTimerDxe.efi`.  This is **not** a completed
acceptance.

## Oracle and implementation

| State | Oracle (t101) | Implementation |
|---|---|---|
| GICD_CTLR reset / after firmware | 0x50 / 0x52 | reset `0x50`, firmware writes `0x52` |
| GICD_TYPER | 0x037a0008 | `0x037a0008` |
| GICD_IIDR | 0x43b | `0x43b` |
| GICD_IGROUPR0 | 0 (RAZ/WI) | read 0, write ignored |
| GICR_CTLR | 0x2 | `0x2` |
| GICR_TYPER | 0x01000011 | `0x01000011` |
| GICR_WAKER | 0x6 | `0x6` |
| GICR_IGROUPR0 | 0xffffffff | reset `0xffffffff` |
| GICR_ISENABLER0 | 0x6c000000 | firmware programmed |
| ICC_BPR1_EL1 | 7 | reset 7 |
| ICC_PMR_EL1 / IGRPEN1 | 0xff / 1 | firmware programmed |

Source references:
- `hw/intc/arm_gicv3_common.c:480-485` (GICR_IGROUPR0 reset; ffffffff when
  `irq_reset_nonsecure`, else 0), `:507` (no-security GICD_CTLR = DS|ARE = 0x50).
- `hw/intc/arm_gicv3_common.c:470` (GICR_WAKER reset 0x6).
- `hw/intc/arm_gicv3_dist.c:421-435` (GICD_IGROUPR: RAZ/WI for SGI/PPI; DS
  required for the group view), `:438-446` (ISENABLER bitmap).
- `hw/intc/arm_gicv3_redist.c:357-380` (WAKER / IGROUPR0).
- PPI delivery is from GICR_IGROUPR0 + GICR_ISENABLER0/ISPENDR0 + PMR +
  IGRPEN1, not GICD_IGROUPR0.

The distributor bitmap helpers previously used `(id - 32) / 32` and
`(id - 32) % 32` for SPIs.  With that bug SPI 33 lived in word 0 bit 1 while
firmware writes word 1 bit 1 in GICD_ISENABLER1; PL011 and virtio SPIs were
never seen.  They now use `id / 32` and `id % 32`, and the unit tests target
`0x08000084` (IGROUPR1) and `0x08000104` (ISENABLER1) for SPI 33.

## Verification

- `make -C xlt clean && make -C xlt -j8`: pass.
- `make -C xlt test`: 5/5 pass (decode 654, exclusive 36, p2_idregs 66,
  p2_irq 35, vector smoke).
- `xlt/qemu/p2/run.sh --engine xlt`: PASS, 259/19/419/316/26 B.
- `xlt/qemu/p1/run.sh`: PASS.
- distro AAVMF 60 s: 78 B banner, unchanged.
- DEBUG AAVMF 2G with ESP: after the GIC fixes it reaches
  `Loading driver ... ArmTimerDxe.efi` and 10,482 B, then
  `ASSERT [DxeCore] .../Core/Dxe/Mem/Pool.c(730): Tail->Signature == ...`;
  no `[Bds]Booting`, no XNULOADER.

## Remaining failure

The t94 `Hand/Handle.c(72)` assertion is replaced by a pool-tail assertion at
the ArmTimerDxe stage.  The current run was made with `dc zva` also aligned to
its 64-byte cache line (an engine correctness fix independent of GIC); that
run is still being evaluated.  If the pool assertion persists, it is a separate
memory-corruption/timer-IRQ issue and must not be attributed to the GIC group
model.  No commit.

## Follow-up: timer IRQ / SP-bank root cause (uncommitted)

Two further engine bugs were found while chasing the ArmTimerDxe stage:

1. `take_irq` did not save the interrupted stack bank when the IRQ came from
   EL1.  An IRQ from EL1 keeps the same stack, but the shadow `SP_EL1` must be
   synchronised before the handler runs and before `ERET` reloads it.
2. `eret()` called `save_active_sp()` *before* restoring SPSR, overwriting the
   interrupted `SP_EL1` with the handler's current SP.  Remove that save;
   exception entry already saved the interrupted bank.
3. `mov sp, xN` at EL1h only updated `regs->sp`, not the shadow `SP_EL1`; the
   next exception/IRQ then ran on the stale bank.  Sync the active bank on SP
   writes.  This bug was invisible to flat fixtures without exceptions but is
   required by the P2.2 fixture and by EDK2's timer handler.

After (1)+(2)+(3), `p2/run.sh` is green including P2.2 (419 B) and P2.1
(259 B); `make -C xlt test` is 5/5.  DEBUG AAVMF 2G still does **not** reach
Bds: at 10,406 B, after `ArmTimerDxe.efi`, it asserts
`ASSERT [DxeCore] .../MdePkg/Library/BaseLib/LinkedList.c(594): !IsListEmpty (Entry)`.
Before the SP-bank sync, the same stage produced a Synchronous Exception at
PC `0x74707572` with `SPSR=0`, a stack dump full of firmware strings, and
`ESR=0x8200000E` (instruction abort, lower EL) -- another indication that the
timer-handler return context is still not correct.  This is **not** accepted
as passing; the remaining failure is a timer/exception-return or linked-list
corruption, not the GIC group model.  No commit.

