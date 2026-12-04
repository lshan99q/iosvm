# xlt P2 protocol-notify path (t68)

Task t68 (attempt 2644cdd0-0c9a-498c-81ac-1fe31a78c2b9). One TCG run + xlt traces, plus the
already-dumped guest RAM. TCG = QEMU 8.2.2 `-M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1`
with /tmp/t61/xlt.dtb, AAVMF pflash, 7 GiB; xlt = `-M xlt -accel xlt` (engine 20:59). Module base:
TCG 0x478d3000, xlt 0x47916000 (delta 0x43000). Dumps: /tmp/t61/tcg-at-fault.bin,
/tmp/t61/canon/region2.bin (base 0x47000000), /tmp/t66/tcg3/event.bin (0x1ffa30000, 0x8000),
/tmp/t66/xlt/heap.bin (0x1ffff0000, 0x10000).

## 1. Registration is identical in both engines

The dispatcher 0x478e7608 creates 13 events (w0=0x200, Tpl=8, fn=0x478e52ec, ctx=node) and
registers each via 0x478d5648(GUID, event, &node+0x18). Dispatcher node table (stride 0x28,
TCG 0x478ecee8 / xlt 0x4792fee8):

| # | TCG node | TCG reg | xlt reg | TCG flag +0x20 | xlt flag +0x20 |
|---|---|---|---|---|---|
| 0 | 0x478ecee8 | 0x1ffa37098 | 0x1ffffe098 | 1 | 0 |
| 1 | 0x478ecf10 | 0x1ffa32e98 | 0x1ffff9e98 | 1 | 0 |
| 2 | 0x478ecf38 | 0x1ffa37798 | 0x1ffffe798 | 1 | 0 |
| ... (13 total, terminator at #13) | ... | ... | ... | 1 | 0 |

Registration node ("prtn", 0x30 B) fields for #0:
- TCG 0x1ffa37098: sig 0x6e747270, +8 ProtocolEntry 0x1ffa37a98, Link +0x10/+0x18 =
  0x1ffa37ad0/0x1ffa37ad0, Event +0x20 = 0x1ffa32c98, +0x28 = 0x1ff2a1f38.
- xlt 0x1ffffe098: sig 0x6e747270, +8 0x1ffffea98, Link = 0x1ffffead0/0x1ffffead0,
  Event = 0x1ffff9c98, +0x28 = 0x1ffffeac0.

The nodes are linked in both engines (Link flink==blink==list head, i.e. only element). Protocol
Entry 0x1ffa37a98 / 0x1ffffea98 ("prte") fields are identical modulo layout: +8 0x1ffa32b20 /
0x1ffff9b20, +0x10 0x1ffa37520 / 0x1ffffe520, +0x18 GUID bytes identical
(0x49f14617a46423e3…), +0x28 registration array 0x1ff2a1f38 / 0x1ffffeac0.

The first 0x478d5648 hit dumped earlier: out x2=0x478ee658 contains
[0x1ffa37c18, 0x1ffa37b18 (event), 0x478ecb78 (GUID), 0x44021508, 0x1fffd0018, 0x1ffa37f98, 0x1fffdff18, 0].
So registration returns success and the node is inserted; **registration insertion is not the break**.

## 2. Dynamic counts: TCG vs xlt

TCG gdbstub run (70 s window after boot): breakpoints accepted, counts and first backtraces:

| PC | meaning | hits | first callers |
|---|---|---|---|
| 0x478e4bcc | notify walk: walk list at 0x478ed538, CompareGuid(entry+0x28, arg), then queue-insert | 431 | 0x478d5b74 (register/event path), deeper 0x478d2e40/0x478dd708 |
| 0x478e4c30 | signal routine: checks "evnt" signature at +0, locks, reads Type/E->[0xc] | 38 | 0x478e311c, 0x478e7c38 |
| 0x478e4b68 | queue insert (gEventQueue[Tpl]) — see t67 | 38 | 0x478e4ca8 (inside 0x478e4c30), 0x478e4c28 (inside 0x478e4bcc) |
| 0x478d5648 | protocol-notify registration | 27 | 0x478ddef4, 0x478de75c (dispatcher 0x478e7608), 0x478e765c |

So in TCG the 13 registrations (dispatcher) are followed by 431 notify-walk calls and 38
signal/insert pairs — the registered events are signalled and queued.

xlt side (t63/t65 + code's t68 probe): the same dispatcher code runs (17 loop passes,
15 CreateEventEx + 15 register calls), but the per-event callback 0x479282ec is never entered,
the dispatcher's `blr x2` fires only 2 times vs 539 in TCG, queue insert 0x47927b68 fires 2 times
for unrelated events, and the 13 events' notified flag stays 0 (TCG all 1). Our fresh xlt trace of
0x47927bcc-0x47927d00 (900 s, build 20:59) produced 0 XLTTRACE lines, i.e. the window was never
reached before the run was stopped; treat that as consistent-but-not-conclusive (the engine did not
reach the fault in that run).

## 3. Install -> notify path

Install helper 0x478d88d8 (called from module init 0x478de640) walks an interface array and, for
each protocol, calls `0x478e4bcc` at 0x478d89e8 with x0 = GUID. The notify walk (0x478e4bcc):

```
478e4bcc  stp x29,x30,[sp,#-0x30]!
478e4be0  bl   0x478df2f0        ; lock
478e4be4  adrp x2, 0x478ed000
478e4be8  add  x20, x2, #0x538   ; list head mProtocolDatabase (or notify list)
478e4bec  ldr  x19, [x2,#0x538]  ; first entry
478e4bf0  cmp  x19, x20
478e4bf4  b.ne 0x478e4c08
... done -> 0x478df2d8 (unlock/return)
478e4c08  sub  x22, x19, #0x10   ; node base
478e4c0c  mov  x1, x21           ; x21 = GUID arg
478e4c10  add  x0, x19, #0x28    ; GUID field
478e4c14  bl   0x478e0acc        ; CompareGuid
478e4c18  tst  w0, #0xff
478e4c1c  b.eq 0x478e4c28
478e4c20  mov  x0, x22
478e4c24  bl   0x478e4b68        ; gEventQueue insertion (t67)
478e4c28  ldr  x19, [x19]        ; next
478e4c2c  b    0x478e4bf0
```

xlt counterpart: +0x43000 -> 0x47927bcc (walk), 0x47927c30 (signal), 0x47927b68 (insert),
install call at 0x4791b9e8 (0x478d89e8+0x43000). The 4 KiB windows are byte-identical
(0x478e4000-0x478e5000 vs 0x47927000-0x47928000, sha 8a3efc90…; t67), so the code/decoder is not
the differentiator.

## 4. Verdict and the window code should trace

- Registration insertion works in both engines: the 13 "prtn" nodes are allocated, filled and linked
  into their protocol entries' notify lists; dispatcher nodes differ only in the notified flag (1 vs 0).
- The 13 registered events are **never signalled** in xlt: no signal/insert calls for them, the
  firmware callback 0x479282ec never runs, and all notified flags stay 0. In TCG the same
  registrations are followed by the notify walk and signal/insert path.
- The break is therefore on the **notification side after registration**, not in the registration
  insertion itself and not in the event-queue code (byte-identical, and the insert path works for
  other events): either the install-time notify walk never reaches these entries or the
  registration-time "protocol already installed -> signal immediately" check fails.

Single window for code (xlt):
`XLT_TRACE_START=0x47927b68 XLT_TRACE_END=0x47927d00 XLT_TRACE_LIMIT=2000000000`.
Expected on hit: notify walk x0=GUID (compare with node+0 [0x4792f120]); signal routine
x0=Event 0x1ffff9c98; insert x3=Event, x2=8, x0=gEventQueue[8] head 0x47931770.
Second window for the install call: 0x4791b9e0-0x4791ba00, expect x21=GUID at 0x4791b9e8.
If neither window is ever hit, the firmware never installs those protocols in xlt (install path
missing), which would make the fix an install-path/lock/TPL issue rather than notify matching.

## 5. Artifacts

/tmp/t68/tcg/tcgbp.json (counts + backtraces), /tmp/t68/xlt/{serial.log,err.log} (trace run),
/tmp/t68/tcgmon (Raw TCG 0x1ff00000 dump attempt; not required for the result above).
