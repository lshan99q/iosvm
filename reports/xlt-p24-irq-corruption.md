# xlt P2.4: timer-IRQ-context corruption isolation (t114)

Status: evidence collection complete, root cause narrowed but not pinned to a single store.
Date: 2026-12-05
Attempt: d8ce224c-a648-4bd0-9cad-c0ddfbe9146d
Host: 2x Intel Xeon E5-2698B v3, Linux 7.0.0-42-generic, QEMU 8.2.2 (patched xlt build), engine `xlt/build/xlt` built from the current worktree.

Firmware: `edk2-minimal/QEMU_EFI_64M.fd`
sha256 `39143b63e52bf91ba2d9ad1235b4c61ac678d911468de3cc76b897ab513bd725` (minimal DEBUG ArmVirtQemu, 64 MiB pflash, graphics off, clear-memory 0x00), 2 GiB RAM, `-M xlt -accel xlt -cpu cortex-a76 -smp 1`.

## TL;DR

- xlt has no host-side IRQ interception. The engine polls its minimal GICv3 model before every instruction; when `PSTATE.I == 0` and a Group-1 interrupt is pending, `take_irq()` synthesizes the exception (SPSR/ELR/`PSTATE |= 0x3c0`) and sets `PC = VBAR + 0x280` (EL1, SP_ELx) / `+0x200` (EL1t) / `+0x480` (EL0). The guest vector runs as ordinary translated code.
- 17,476 timer interrupts in a 900 s run: all `el=1 intid=27`; no misaligned `sp`; no `SPSR.I=1` on entry; first IRQ at 270.83 s, pool/handle assert at 272.63 s (only ~1.8 s and ~23 IRQs later).
- Handler entry is **identical** in xlt and TCG: `0xbfd35a80` (IrqSPx) → `0xbfd35208` (ExceptionHandlersEnd) → `0xbfd34d40` (CommonCExceptionHandler) → `br x16` to `0xbfdb2330` (GicV3IrqInterruptHandler). At the branch, xlt has `x2 = x16 = 0xbfdb2330`, exactly like TCG (`x0 = 1`, same x30). An earlier apparent “dispatch divergence” was a trace-window artifact: the GIC handler at `0xbfdb2330` lies outside `XLT_TRACE` window `0xbfd34000-0xbfd36000`, so its PCs are not logged and the next in-window PC (`0xbfd34f20`, ArmDisableInterrupts called *from* the GIC handler) appeared as if it were the branch target.
- Corruption evidence: `XLT_IRQ_CHECK` snapshots all pool blocks at the first IRQ; the first bad entry is the nested IRQ (`seq=2`, ELR `0xbfd34f18`): a live pool tail word at `0xbf30a000` changes from `0x6c617470` (`'ptal'`) to `0x6c646e68` (`'hndl'`). The same page shows pool-allocator writes during the first IRQ (`'phd0'` at `0xbf30a000`, `4` at `0xbf30a008`).
- The exact corrupting store is **not** in the engine store log: the 150 captured stores for `seq=2` are all stack/small, and the outer IRQ’s store ring is cleared when the nested IRQ begins (`irq_begin`), losing the stores that precede the nested entry — i.e. exactly the window where the corruption happens.
- Assert sites are nondeterministic across runs (`Handle.c:1605`, `Locate.c:318`, `Handle.c:72`, all “CR has Bad Signature”; serial occasionally drops bytes, e.g. “Bad Sinature”), and IRQs keep firing after the assert.

## 1. How xlt delivers an IRQ (engine mechanism)

Source (clean snapshot `1b4d96a`, `xlt/src/p2.cpp`; current worktree same logic):

- `take_irq()` (p2.cpp:933-947):
  - `spsr = pack_spsr(); elr = regs->pc;`
  - from EL0: switch to the saved active SP, `pstate = 0x3c0 | 0x5`, `pc = (vbar & ~0x7ff) + 0x480`;
  - from EL1: `pstate |= 0x3c0` (D/A/I/F masked), `pc = (vbar & ~0x7ff) + (uses_sp_elx() ? 0x280 : 0x200)`;
  - `has_exception = true` (the guest vector then executes as normal translated code).
- Polling loop (p2.cpp:1559-1561, 1616-1617): before each instruction, `timer_update()` advances CNTV, then
  `if ((pstate & 0x80u) == 0 && gic_irq_pending(&irq)) { take_irq(); continue; }`.
- `gic_irq_pending()` (p2.cpp:292-303) requires GICD_CTLR bit 4 (EnableGrp1) and ICC_IGRPEN1 bit 0; the pending ID is the highest-priority Group-1 enabled interrupt (`gic_highest_pending()`).
- Acknowledge/EOI live in the GIC model (`gic_ack()` at p2.cpp:306+): IAR1 read clears pending and sets active; EOIR1 clears active. The guest handler at `0xbfdb2330` does the normal GICv3 ack/EOI sequence.
- VBAR writes are tracked in `sysreg_write` (p2.cpp:1181 read, 1397 write); xlt’s final VBAR `0xbfd35800` equals TCG’s, so the vector base itself is right.

There is no “interception” step to inspect: the engine only changes PC/ELR/SPSR and lets the guest vector do the work. Consequently a missing EOI or a wrong handler pointer would have shown up as a PC/register divergence at the branch — it does not.

## 2. IRQ statistics and timing (xlt, M0, 2 GiB)

Run `xlt-m0-assertn` (`XLT_EXCLOG=1`, 900 s timeout, serial `xlt-m0-assertn.serial`):

- 17,476 `IRQ` lines and 17,476 `ERET` lines.
- All entries `el=1 intid=27` (PPI27 / CNTV timer).
- No entry with `sp & 0xf != 0`; no entry with `SPSR.I = 1` (engine log never shows a masked IRQ being taken).
- First IRQ at host time 270.83 s after launch; pool assert at 272.63 s; serial 9,942 B ends
  `ASSERT [DxeCore] .../Hand/Handle.c(1605): CR has Bad Signature`.
- Only ~23 IRQs occur before the assert; each timer tick produces a pair of deliveries:
  outer entry at the interrupted PC (e.g. `0xbfd2cef4`), then a nested IRQ at `0xbfd34f18`
  (the `isb` after `msr DAIFClr,#3` in ArmEnableInterrupts) while the handler has I=0; two ERETs
  (nested first, outer second) restore correctly to `0xbfd2cef4`/`0x4795dd20`.
- Assert site varies between runs (`Handle.c(1605)`, `Locate.c(318)`, `Handle.c(72)`) and serial
  occasionally drops a byte (“Bad Sinature”, “Bad ignature”), consistent with random pool metadata
  damage by the time the debug assert walks the handle list.

## 3. A/B handler sequence (xlt vs TCG)

Collectors: TCG via gdbstub RSP single-step (`/home/lshan/xlt/t114/capture_stream.py`, 3 hits × 800
steps, `tcg-irq-stream.json`); xlt via `XLT_TRACE` window `0xbfd34000-0xbfd36000`
(`xlt-m0-traceA2.err`, 283,261 trace lines; first handler entry at trace index 173,265).

| step | TCG (hit 0) | xlt (A) |
|---|---|---|
| 0 | `0xbfd35a80` IrqSPx | `0xbfd35a80` |
| 21 | `0xbfd35208` | `0xbfd35208` |
| 53 | `0xbfd34d40` CommonCExceptionHandler | `0xbfd34d40` |
| 61 | `0xbfd34d60` (handler table base in x2) | `0xbfd34d60` |
| 67 | `0xbfd34d78`, `x2 = 0xbfdb2330`, `x16 = 0` | `0xbfd34d78`, `x2 = x16 = 0xbfdb2330`, `x0 = 1` |
| 68 | `0xbfdb2330` GicV3IrqInterruptHandler | next *logged* PC `0xbfd34f20` (outside-window GIC code is invisible) |

Register checks at the branch:
- TCG: `x0=1`, `x1=0x4785e9e0`, `x2=0xbfdb2330`, `x3=0`, `sp=0x4785e9e0`, `x30=0xbfd352b0`.
- xlt: `x0=1`, `x1=0x4795d9f0`, `x2=0xbfdb2330`, `x3=0x60000205`, `sp=0x4795d9f0`, `x30=0xbfd352b0`.
  The `0x100000` offset is the expected DxeCore/ArmCpuDxe load-address shift; x3 differs because
  xlt’s stub saved the guest PSTATE in x3 at a slightly different point, and does not affect the branch.
- Steps 53-67 match PC-for-PC; the first 100 handler-region steps of TCG are identical across its 3 hits.

Correction of the earlier “dispatch divergence”: `0xbfd34f20` is ArmDisableInterrupts, called by the
GIC handler at `0xbfdb2330` (which is outside the trace window and therefore unlogged); `0xbfd34f14`
(ArmEnableInterrupts) is its matching re-enable, after which the nested IRQ is delivered. There is no
wrong handler pointer, wrong `x0`, or missing GIC dispatch at the entry path.

## 4. Corruption evidence (pool/handle metadata)

`XLT_IRQ_CHECK=1` snapshots all pool blocks at the first IRQ and re-checks them at every IRQ entry
(`xlt-m0-irqchk.err`):

```
P2IRQIDX entries=2902 ram=40000000..c0000000
P2IRQBAD seq=2 intid=27 kind=pool-tail addr=bf30a000 old=6c617470 new=6c646e68 elr=bfd34f18 sp=4795d9e0 pstate=305
P2IRQSUM seq=1 intid=27 elr=bfd2cef4 sp=4795dd20 pstate=205
P2IRQSUM seq=2 intid=27 elr=bfd34f18 sp=4795d9e0 pstate=305
P2IRQSUM seq=3 intid=27 elr=47968f0c sp=4795dd90 pstate=205
P2IRQSUM seq=4 intid=27 elr=bfd34f18 sp=4795da50 pstate=305
P2IRQSUM seq=5 intid=27 elr=4797d170 sp=4795d930 pstate=205
```

- `old = 0x6c617470` = `'ptal'` (EDK2 `POOL_TAIL` signature), `new = 0x6c646e68` = `'hndl'`
  (EDK2 `IHANDLE` signature). The word is overwritten during the first timer IRQ, between the outer
  entry (`seq=1`, interrupted at `0xbfd2cef4`) and the nested entry (`seq=2`, at `0xbfd34f18`).
- A narrow store watch on the block head (`0xbf30a000-0xbf30a010`) caught only the pool allocator
  during the first IRQ: `pc=0x4796d9fc addr=0xbf30a008 size=4 val=4` and
  `pc=0x4796da10 addr=0xbf30a000 size=4 val=0x30646870` (`'phd0'`). The tail word that flips to
  `'hndl'` is at a different offset in the page (the block’s `size-16`), so this range was too narrow.
- The engine’s per-IRQ store log (`P2IRQST`) captured 150 stores for `seq=2`, all stack/small; none
  target `0xbf30a000`. The log is cleared by the nested `irq_begin`, so the outer handler’s stores
  before the nested delivery are lost — that is exactly the interval where the tail word flips.
- `XLT_WATCH_SIG=1` (watch for `'hndl'` writes) hit its 5,000-line cap before the timer IRQ and
  logged only stack writes at `0x4795dd68` (`pc=0x47963888`, `0xbfd35ab4`); no `0xbf3…` write.
  The signature watch is unusable for a late corruption.
- `XLT_WATCH_RANGE=0xbf300000-0xbf310000` (64 KiB around the suspected pool/handle area) was
  launched twice, and a narrower page watch (`0xbf30a000-0xbf30b000`) once. All three runs stall
  deterministically at the **second DxeIpl load** (`Loading PEIM at 0x00047FF0160`, serial
  1,574 B, no further output) as soon as `XLT_WATCH_RANGE` is set, with an empty stderr. This is a
  separate bug in the worktree's WIP range watcher (not part of HEAD), not a property of the IRQ
  path; the range-watch approach is therefore unusable for this investigation until the watcher
  is fixed.

## 5. Interpretation

- The IRQ entry/vector/dispatch path is faithful: VBAR, stub, common handler, handler-table read,
  branch target, and register file at the branch all match TCG.
- The damage happens inside the first timer IRQ, in the window between the outer handler entry and
  the nested IRQ entry (`ArmEnableInterrupts` inside the handler). The word that changes is a live
  pool tail signature, and a handle signature (`'hndl'`) lands on it — consistent with a handle
  structure being written into a pool block that the allocator still believes live, i.e. a
  pool/handle allocator state divergence rather than a GIC-entry divergence.
- Since the vector and dispatch registers match, the most likely remaining engine-side causes are:
  1. a store instruction in the handler path that xlt executes with different address/size/value
     (the store log must be kept across the nested entry to catch it);
  2. a GIC ack/EOI side effect difference that lets the guest’s timer handler run a second time
     (double allocation/free), rather than a wrong branch;
  3. nested-IRQ SPSR/ELR semantics that differ from TCG and let the handler’s event queue be
     processed twice (the paired outer/nested delivery is normal in TCG too, but TCG acks/EOIs the
     same intid once).

## 6. Follow-ups (for the engine fix / next verifier)

1. **Keep stores across nested IRQs**: in the `XLT_IRQST` ring, on nested `irq_begin` do not clear
   the outer buffer; tag entries with the seq and flush the outer entries when the outer ERET
   happens. This alone should reveal the corrupting store (address/size/value/PC).
2. **Tail-word watch**: compute the block tail from the snapshot (`head + size - 16`) and watch that
   exact word, but only after fixing the WIP `XLT_WATCH_RANGE` stall at the second DxeIpl load
   (three identical stalls at serial 1,574 B), otherwise the watcher cannot reach the timer IRQ.
3. **TCG differential writer**: run the same firmware under TCG with a store-writer plugin filtered
   to `0xbf300000-0xbf310000`, first timer IRQ only, and compare the store list (address, size,
   value, PC) against xlt’s flushed log. The P2IRQBAD observation predicts a TCG store of
   `'hndl'` at the same offset from handle allocation, but with a different allocator state.
4. **Ack/EOI audit**: confirm xlt’s ICC_IAR1/EOIR1 model clears pending/active exactly once for
   intid 27 per delivery; a stuck pending bit would let the nested delivery re-enter the timer
   handler early (matches the “paired delivery 1.8 s before assert” timing).
5. **Assert nondeterminism**: with only ~23 IRQs before the assert, a deterministic reproducer needs
   a fixed pool layout; consider padding boot allocations so the corrupted block is predictable.

## 7. Artifacts

- `/home/lshan/xlt/t114/xlt-m0-assertn.{serial,err}` — EXCLOG statistics, assert timing.
- `/home/lshan/xlt/t114/xlt-m0-irqchk.{serial,err}` — `P2IRQBAD`/`P2IRQSUM` evidence.
- `/home/lshan/xlt/t114/xlt-m0-traceA2.err` — 283,261-line xlt trace, A sequence.
- `/home/lshan/xlt/t114/tcg-irq-stream.json` — TCG B stream (3 hits × 800 steps).
- `/home/lshan/xlt/t114/tcg-m0-int.log` — TCG `-d int` reference (53,694 lines).
- `/home/lshan/xlt/t114/capture_stream.py` — RSP single-step client.
- `/home/lshan/xlt/t114/xlt-m0-watchsig.err`, `/home/lshan/xlt/t114/xlt-m0-pagewatch.{serial,err}`
  — signature/page watches.
- Firmware: `/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd` (sha256 `39143b63…`).
- No repository code was modified for this task.
