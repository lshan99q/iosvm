# P2.4 GICv3 IRQ lifecycle, level-source semantics and store watch

Date: 2026-12-05
Status: **lifecycle fix implemented; boot gate NOT met**. No commit.

## Implemented

`xlt/src/p2.cpp` only (plus `xlt/tests/p2_irq_test.cpp`):

1. **IAR/EOI/active**
   - `ICC_IAR1_EL1` read keeps the existing `gic_ack()` path: clear the
     pending bit, set `ISACTIVER`, return the INTID.
   - `ICC_EOIR1_EL1` clears `ISACTIVER`.
   - `gic_pending()` returns false while the INTID is active.

2. **Separate latch and level state**
   - Software `ISPENDR/ICPENDR` writes remain a latch in
     `gicr_ispendr0`/`gicd_ispendr`.
   - Device/timer lines live in `gic_line[256]` (`set_irq` and timer).
   - Pending = `latch || (line && line_armed)`; active suppresses both.

3. **Level deassert and rearm**
   - `timer_update()` now recomputes PPI27/PPI30 lines every pass:
     `ENABLE && !IMASK && now >= CVAL`; no sticky pending.
   - Every `CNTV_*`/`CNTP_*` write calls `timer_rearm()` →
     `timer_update()`, so moving the deadline into the future deasserts
     the line immediately.
   - A delivered level source must be deasserted (fresh 0→1 edge) before it
     can be delivered again; this is the explicit no-back-to-back rule.

4. **Exception guard**
   - `take_exception()` and `take_irq()` set `in_exception`.
   - `eret()` clears it after restoring PSTATE/PC.
   - The dispatch loop only delivers an IRQ when
     `PSTATE.I==0 && !in_exception`. Guest DAIF clears inside a handler
     cannot re-enter the same exception window.

5. **Diagnostic table**
   - `XLT_IRQ_LIFE=1` prints `P2IRQLIFE` for the first 64 IRQs:
     deliver/IAR/EOI, INTID, pending before/after, active, line, ELR, PSTATE.
   - `XLT_IRQ_CHECK=1` keeps the signature index / pool-tail check and
     forces the interpreter so every guest store reaches `write_phys`
     (`P2IRQPRE`).

## Unit tests

`xlt/tests/p2_irq_test.cpp` now covers IAR→active, EOI, pending suppression
while active, level deassert, fresh-assert redelivery, and timer
assert→EOI→rearm. Result: **59 checks pass**; `make -C xlt test` 5/5.

P2 fixture: `p2/run.sh` PASS, p2-irq **316 B byte-identical** (TCG/xlt);
P1 PASS; parity 259/19/419/316/26 B.

## DEBUG 2G result (M0 minimal, no ESP)

Run `/tmp/t116b` with `XLT_IRQ_CHECK=1 XLT_IRQ_LIFE=1`:

- serial **9,868 B**; last lines:
  `Loading driver ... ArmTimerDxe.efi`
  `STACK FAULT: Buffer Overflow at 0x4796E08C.`
- No `Pool.c(730)` this run; no Shell.
- With `XLT_TIMER_LOG=1` the sequence is: seq=1 IAR 0x1b → EOI 0x1b →
  `P2TIMER wr=cval ... line=0` (guest rearm, line deasserted) → a later
  seq=2 IRQ. There is **no overlapping IAR/EOI window and no nested
  delivery**; seq=2 is a later timer interrupt after rearm. The TCG oracle
  additionally re-arms before EOI and returns IAR=0x3ff for a truly
  spurious ack; xlt's seq=2 returns 0x1b because the timer line has
  legitimately re-asserted.
- The pool check still reports `P2IRQBAD seq=1 tail=bf34a018 ptal→hndl`,
  but this is **before any IRQ**: `P2IRQPRE n=4096` (capped, all pre-IRQ
  stores) and the tail already holds `hndl` at the first scan. This is a
  stale/reused object false positive, not an IRQ-local corruption.
- No store to `0xbf34a018` appears in the pre-IRQ or handler store log.
- The actual failure moved to `STACK FAULT: Buffer Overflow at 0x4796E08C`;
  the pool-tail mismatch was a pre-existing false positive.

## Verdict

The IRQ lifecycle semantics and level/latch split are implemented; the
IAR/EOI windows are 1:1 and no nested delivery occurs in the traced run.
The M0 boot gate is nevertheless **not** passed: xlt stops at
`STACK FAULT: Buffer Overflow at 0x4796E08C` at 9,868 B. The
remaining blocker has moved to a DxeCore stack fault at
`0x4796E08C` immediately after `ArmTimerDxe.efi`; the t115 pool-tail
seq=1/seq=2 evidence was a structural false positive (tail already
`hndl` before the first IRQ).

No commit. Worktree contains the lifecycle implementation and the
XLT_IRQ_LIFE/XLT_IRQ_CHECK diagnostics; no unrelated files were staged.
