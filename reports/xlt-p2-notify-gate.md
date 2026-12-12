# P2 notify gate: annotated dispatch site and the missing queue insertion

Commit: `cd80f07`; builds: `xlt/build/xlt` 20:18, `qemu-8.2.2-xlt-build` 20:19.
Scratch: `/tmp/t66/` (disasm, TCG event dump, xlt heap dump). No repo changes besides this report.

## 1. Annotated disassembly (TCG module-relative 0x478df8f0–0x478dfaa0)

Region is the dispatch function `0x478df988` (xlt `0x47922988`). The walk code is
byte-identical between engines (448/448 bytes equal; see §4).

```
478df988  stp x29,x30,[sp,#-0x60]!        ; dispatch(Tpl)
...
478df99c  adrp x21,#0x47908000 ; add x21,#0xa08   ; pending-TPL mask global (TCG 0x47908a08)
478df9a0  adrp x22,#0x478ee000 ; add x22,#0x6f0   ; gEventQueue[] heads (16 B stride)
478df9b0  adrp x23,#0x478ec000 ; add x24,#0xb70   ; current TPL global (0x478ecb70)
478df9c0  ldr x0,[x21]                          ; pending mask
478df9c4  cbz x0,#478df9d4
478df9c8  bl 0x478decec ; cmp x20,x0 ; b.lo 0x478dfa00
478df9d8  cmp x20,#0x1e ; b.hi ret
478dfa00  str x0,[x24]                          ; save old TPL
478dfa14  ldr x25,[x24]                          ; tpl
478dfa18  bl 0x478df2f0                          ; acquire lock
478dfa1c  lsl x27,x25,#4 ; add x26,x22,x25,lsl#4 ; head = &gEventQueue[tpl]
478dfa24  mov x0,x26 ; bl 0x478df944              ; IsListEmpty(&gEventQueue[tpl])
478dfa2c  tst w0,#0xff
478dfa30  b.eq 0x478dfa54                        ; <-- GATE: dispatch only if list NON-empty
478dfa34  ... clear pending bit, release lock, loop next TPL
478dfa54  ldr x19,[x22,x27]                      ; x19 = head->flink (list node)
478dfa58  mov x0,x19 ; bl 0x478df974              ; RemoveEntryList(node)
478dfa60  str xzr,[x19],#0xffffffffffffffb8       ; node->flink=0; x19 -= 0x48 -> event
478dfa64  ldr w0,[x19,#8]                        ; event->Type
478dfa68  tbz w0,#9,0x478dfa70                    ; bit9 = EVT_NOTIFY_SIGNAL
478dfa6c  str wzr,[x19,#0xc]                      ; SignalCount = 0
478dfa70  bl 0x478df2d8                          ; release lock / lower TPL
478dfa74  ldp x2,x1,[x19,#0x28]                   ; x2=event->NotifyFunction, x1=event->NotifyContext
478dfa78  mov x0,x19                             ; x0=event
478dfa7c  blr x2                                 ; <-- THE DISPATCH CALL (539 hits in TCG)
478dfa80  bl 0x478df2f0 ; b 0x478dfa24            ; re-lock and continue
```

Gate summary: the dispatch call at `0x478dfa7c` is reached only when
`IsListEmpty(&gEventQueue[Event->Tpl])` returns 0, i.e. the event's TPL queue is
non-empty. The queue head array is `0x478ee6f0 + 16*Tpl` (TCG), TPL 0..30.
For TPL 8 the head is `0x478ee770` (xlt `0x47931770`).

## 2. Event objects at the same module-relative point

TCG event `0x1ffa32c98` (from `/tmp/t66/tcg3/event.bin`, PA dump at Shell) and
xlt event `0x1ffff9c98` (from `/tmp/t66/xlt/heap.bin`, PA dump at fault) are both
the callback event created by dispatcher `0x4792a648` with `x2=0x479282ec`:

| offset | field | TCG | xlt |
|---|---|---|---|
| +0x00 | Signature | 0x746e7665 "evnt" | 0x746e7665 "evnt" |
| +0x08 | Type | 0x200 (EVT_NOTIFY_SIGNAL) | 0x200 |
| +0x10 | SignalLink.flink | 0x1ffa32028 | 0x1ffff9ba8 |
| +0x18 | SignalLink.blink | 0x1ffa32da8 | 0x1ffff9da8 |
| +0x20 | Tpl | 8 | 8 |
| +0x28 | NotifyFunction | 0x478e52ec | 0x479282ec |
| +0x30 | NotifyContext | 0x478ecee8 (node) | 0x4792fee8 (node) |
| +0x38/+0x40 | — | 0 | 0 |
| +0x48 | queue node flink | 0 | 0 |
| +0x50 | queue node blink | **0x478ee770 (gEventQueue[8] head)** | **0** |
| +0x58 | SignalCount | 2 | 2 |

So the event is created and signalled (Type/Tpl/NotifyFunction/Context/SignalCount
all correct), but xlt's event has never been linked into `gEventQueue[8]`:
its queue node blink is 0, while TCG still carries the TPL-8 head address
`0x478ee770` from the insertion/removal.

## 3. Why xlt skips the dispatch

`IsListEmpty` at the gate reads `[gEventQueue[Tpl]]` flink; with the event never
inserted, every TPL list stays empty (checked all 31 heads in both dumps at fault:
all `flink == head`), so the gate at `0x47922a30` always takes the "empty" path and
`0x47922a7c` never runs (xlt: 2 hits in the whole boot, both other events; TCG 539).

The missing operation is the queue insertion in the signal path called from the
registration dispatcher: TCG `0x478d5648` / xlt `0x47928648` (called at
xlt `0x4792a658` with x0=event). The event object is valid, so the divergence is in
that function's list-insert sequence or the TPL/flag test preceding it — i.e. an
engine mis-execution/lift gap in guest code, not a data-layout difference in the
event.

## 4. Code byte comparison

Module-relative walk region `0x478df8f0–0x478dfab0` (448 bytes) is identical
between the TCG RAM dump and xlt `region2.bin` at +0x43000 (`region bytes equal:
True`). The guest code containing the gate is not corrupted; the difference is
runtime state reaching the gate.

## 5. Verdict and fix target

* Gate: `bl 0x478df944` (IsListEmpty) + `tst w0,#0xff; b.eq 0x478dfa54` at
  `0x478dfa28/0x478dfa30`; dispatch `blr x2` at `0x478dfa7c` (TCG), `0x47922a7c` (xlt).
* Gating data: `gEventQueue[Event->Tpl=8]` at `0x478ee770` (TCG) / `0x47931770` (xlt);
  the event's queue node (`event+0x48/+0x50`) is never linked in xlt
  (blink 0 vs TCG 0x478ee770).
* Smallest fix target: the guest signal/insert path at xlt `0x47928648`
  (= TCG `0x478d5648`, called from the registration dispatcher at `0x4792a658`);
  trace it and the TPL-8 head write `0x47931770`. The event fields prove the
  CreateEventEx side is fine, so the bug is in the subsequent insert/list code, not
  in the walk or the notify callback.
* Supporting artifacts: `/tmp/t66/tcg3/{serial.log,event.bin}`,
  `/tmp/t66/xlt/{serial.log,heap.bin}`, `region2.bin` from `/tmp/t61/canon/`.
