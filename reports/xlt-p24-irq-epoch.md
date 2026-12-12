# P2.4 BdsDxe pool corruption: IRQ epoch and timer-rate A/B

Date: 2026-12-05
Status: **diagnosis complete; no fix**. No commit.

## Question

The M0 DEBUG firmware (2 GiB, no ESP) reaches `ArmTimerDxe.efi` and then
asserts in DxeCore (`Pool.c(730)` tail signature, `Pool.c(731)` head/tail
size, or `Hand/Handle.c(72)` bad handle signature). Earlier timer-IRQ
necessity showed only that boot needs timer events; it did not show that
IRQs corrupt memory. This experiment separates those hypotheses.

## Engine instrumentation

All are opt-in and disabled by default in normal runs:

- `XLT_IRQ_CHECK=1`: at the first timer IRQ, scan guest RAM for 8-byte pool
  signatures (`pool`, `phd0`, `phd1`, `ptal`, `prte`, `hndl`, `plst`), cap
  200k entries. After every IRQ-handler ERET, re-read indexed signatures and
  validate live `phd0` heads (`Tail->Signature == ptal`,
  `Tail->Size == Head->Size`). Mismatch prints IRQ sequence, INTID,
  address, old/new value, ELR/SP/PSTATE.
- `XLT_IRQ_LOG=1`: one line per IRQ (`P2IRQ seq intid pc pstate sp`).
- `XLT_TIMER_SCALE=<0.x|1|2>`: multiplies only the engine's timer-expiry
  rate (`monotonic_ticks()` used by `timer_update()`); guest-visible
  CNTFRQ/CNTVCT are unchanged.

QEMU command (fresh vars each run):

```
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=vars.fd \
  -display none -serial file:serial.log -monitor none -no-reboot
```

## Timer-rate A/B (first run)

| scale | serial bytes | IRQs to stop | stop |
|---|---:|---:|---|
| 0.5x | 23,519 | 0 | Bds driver/ANSI clears, no pool assert |
| 1x | 9,990 | 40,577 | `Pool.c(730): Tail->Signature == ptal` |
| 2x | 9,996 | 152 | `Synchronous Exception at 0xBFD35A10`, recursive exception dump |

First IRQ at 1x/2x: `seq=1 intid=27 pc=bfd2cef4 pstate=205 sp=4795dd20`.
Most later IRQs: `pc=bfd34f18 pstate=305`.

The failure mode changes with IRQ density: sparse IRQs (0.5x) let the boot
pass the point; nominal IRQs hit the pool assert; double IRQs corrupt the
exception state (recursive exception). This is strong evidence that the
defect is in IRQ context / interrupt-time state, not in the load path alone.

A second run at each scale (`/tmp/t115ab2`) reproduced the ordering:

| scale | serial bytes | IRQs to stop | stop |
|---|---:|---:|---|
| 0.5x | 23,519 | 0 | Bds path, no pool assert |
| 1x | 9,938 | 29,323 | `Page.c(363): CR has Bad Signature` (same corruption family) |
| 2x | 9,996 | 152 | recursive exception after `ArmCpuDxe` |

At 1x the second run hit the page-list signature instead of the pool tail;
both are DxeCore pool/page metadata corruption. At 2x both runs failed
identically with a recursive exception. At 0.5x both runs reached the same
Bds driver/ANSI point without a metadata assert. The ordering is stable.

## First signature/index mismatch

`XLT_IRQ_CHECK=1` (1x), index size 2,902 entries:

```
P2IRQIDX entries=2902 ram=40000000..c0000000
P2IRQPOOL head=bf30a000 size=40028 tail=bf34a018 tsig=6c646e68
P2IRQBAD seq=2 intid=27 kind=pool-tail addr=bf34a018 \
  old=6c617470 new=6c646e68 elr=bfd34f18 sp=4795d9e0 pstate=305
P2IRQPRE n=0
```

Interpretation: between IRQ 1 and IRQ 2 the low 32 bits at tail
`0xbf34a018` changed from `ptal` to `hndl`. The head `0xbf30a000` still had
the same `0x40028` size at both scans, so the head-reuse filter did not
retire it. The first reported epoch is therefore **IRQ #2 (INTID 27,
virtual timer PPI)**.

Caveat: **no store to `0xbf34a018` was captured**. The IRQ-window store log
(`P2IRQPRE n=0`) and the handler-window log contain only DxeCore stack
stores at `0x4795d6b0..0x4795d9e0`; no guest store to the pool tail
appeared through the P2 `write_phys` path. This means one of:

1. the overwrite was made on a path not instrumented by P2 `write_phys`
   (for example a JIT/host helper path), or
2. the tail is a stale/reused pool object and the structural check is a
   false positive despite unchanged head size.

The repeated `Pool.c(730)`/`Pool.c(731)` asserts and the IRQ-density
dependence make (1) more likely than a pure false positive, but a writer
was **not** proven. This is the remaining gap.

## Invariants checked

- Ordinary tests: `make -C xlt test` 5/5 (decode, exclusive, p2_idregs,
  p2_irq, vector smoke).
- P1/P2 parity: 259/19/419/316/26 bytes, PASS.
- P1 `run.sh`: PASS.
- No engine changes were applied for the timer-rate experiment; all
  instrumentation is uncommitted.

## Next step

Instrument stores from BOTH the P2 and JIT paths (or run the check on a
boot path forced entirely through P2) and re-run at 1x. If the tail store
then appears, use its PC/SP/value to identify the IRQ-context bug. If it
does not, treat the seq=2 tail as a false positive and add pool-object
generation tracking.
