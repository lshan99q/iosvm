# xlt P2 insert-path disassembly (t67)

Task: t67 (attempt 405b82a0-b23c-4359-8655-65857562702d). Scratch-only investigation; efi64/AAVMF
pflash + /tmp/t61/xlt.dtb + 7 GiB, TCG = QEMU 8.2.2 `-M virt,gic-version=3 -accel tcg
-cpu cortex-a76 -smp 1`, xlt = `-M xlt -accel xlt` at commit e1169c6. Blobs under /tmp/t67/.

## 1. Blobs (guest RAM, module delta 0x43000)

| file | bytes | sha256 |
| --- | --- | --- |
| tcg-code-478d0000.bin | 131072 | 1015e80c975df8b0a87c07f08e61e289c444785793b05ac35e27db53fbd05814 |
| tcg-code-478e7000.bin | 8192 | 9c44a8bedba91c4731e0841dc902949a2a0bf4e8d3a369c2085f5a6ef0a87dec |
| tcg-heads-478ee000.bin | 4096 | 91019e815af6e06a6299d7e2ef08e58247c6b71767fd8c41b33a61ca663833b8 |
| tcg-event.bin | 256 | 89c2a6e1babb6310df5fe5f2271fc2bf28c1ba63cc7a26701b53adebd377cf0a |
| tcg-queue-heads.bin | 256 | 5341e6b2646979a70e57653007a1f310169421ec9bdd9f1a5648f75ade005af1 |
| xlt-code-47918000-4k.bin | 4096 | d901d48d44ea894aff8890d43a157ca55f3102411f40172294b65a5e0cf2d115 |
| xlt-code-47927000-4k.bin | 4096 | 8a3efc90b97ae3183a49429507c74e0de7f8770221c62c758e1c4c808252023d |
| xlt-heads-47931000.bin | 4096 | 891abd7e9dc1dca59b97921dc498ea024a3ead3547a5643b134c2b56d5e35656 |
| xlt-event.bin | 256 | 8c6f5ad6db40d9717506b9a1e8825634e9a70436e7e7023b05ec7721025ffe71 |

xlt dumps: `xlt-code-47913000.bin` (131072, de0a2012bf320088deae5ae1e1ac21d8e0e86c272c63d35f028a99d343883468) and
`xlt-code-4792a000.bin` (8192, sha 9c44a8be…, identical to the TCG 8 KiB window), extracted from
/tmp/t61/canon/region2.bin (base 0x47000000); xlt-event from /tmp/t66/xlt/heap.bin (base 0x1ffff0000).

Two 4 KiB windows are byte-identical between engines (same bytes, so any miss is execution, not code):
- CoreInsertEvent window: TCG 0x478e4000-0x478e5000 == xlt 0x47927000-0x47928000, sha 8a3efc90…
- Registration helper window: TCG 0x478d5000-0x478d6000 == xlt 0x47918000-0x47919000, sha d901d48d…

## 2. What 0x478d5648 actually is

It is the **protocol-notify registration helper** (CoreRegisterProtocolNotify internals), not CreateEventEx
and not the gEventQueue insertion. Called by dispatcher 0x478e7608 as
`0x478d5648(x0=node->GUID, x1=node->Event, x2=&node->Registration)`:
- calls 0x478d5630 and 0x478d4a04(GUID, 1) to get the protocol database notify list;
- allocates a 0x30-byte node via 0x478e0e10, writes signature 0x6e747270 ("prtn"), event at +0x20;
- links the node into the protocol notify list with `bl 0x478e4b18` (InsertTailList);
- stores the node pointer into `[x2]` and returns 0.

The event objects themselves are created just before by the dispatcher via 0x478e75fc -> 0x478e75d0
(CoreCreateEventEx core), with `w0=0x200` (EVT_NOTIFY_SIGNAL), `x1=8` (TPL), `x2=0x478e52ec`
(NotifyFunction), `x3=node` (NotifyContext), `x4=node+0x10` (&Event).

## 3. The gEventQueue[Tpl] insertion (the missing write)

`CoreInsertEvent` at **0x478e4b68** (xlt 0x47927b68). Annotated (TCG; xlt = +0x43000):

```
478e4b68  mov  x4, x0              ; x4 = Event; node = Event+0x48 (SignalLink)
478e4b6c  stp  x29,x30,[sp,#-0x10]!
478e4b70  mov  x3, x0              ; x3 = Event
478e4b78  ldr  x0, [x4,#0x48]!     ; pre-index: x0 = Event->SignalLink.Flink
478e4b7c  cbz  x0, 0x478e4b8c
478e4b80  mov  x0, x4
478e4b84  bl   0x478df974          ; RemoveEntryList(&Event->SignalLink)
478e4b88  str  xzr,[x3,#0x48]      ; Event->SignalLink.Flink = 0
478e4b8c  ldr  x2, [x3,#0x20]      ; x2 = Event->Tpl
478e4b90  adrp x0, 0x478ee000
478e4b94  add  x0, x0, #0x6f0      ; x0 = gEventQueue base
478e4b98  mov  x1, x4              ; x1 = &Event->SignalLink
478e4b9c  add  x0, x0, x2, lsl #4  ; x0 = &gEventQueue[Tpl]
478e4ba0  bl   0x478e4b18          ; InsertTailList(head, &Event->SignalLink)  <-- queue write
478e4ba4  ldr  x2, [x3,#0x20]      ; x2 = Tpl
478e4ba8  adrp x1, 0x47908000
478e4bac  mov  w0, #1
478e4bb0  ldp  x29,x30,[sp],#0x10
478e4bb4  lsl  w0, w0, w2           ; w0 = 1 << Tpl
478e4bb8  ldr  x2, [x1,#0xa08]      ; x2 = gEventPendingMask
478e4bbc  sxtw x0, w0
478e4bc0  orr  x0, x0, x2
478e4bc4  str  x0, [x1,#0xa08]      ; pending bit set  <-- second missing write
478e4bc8  ret
```

`InsertTailList` at 0x478e4b18 (xlt 0x47927b18) with x0=head, x1=node:
`str x0,[x1]` (node->flink=head); `ldr x2,[x0,#8]` (x2=head->blink); `str x2,[x1,#8]`
(node->blink=tail); `str x1,[x2]` (tail->flink=node); `str x1,[x0,#8]` (head->blink=node).

Call chain to this write: protocol install/notify -> walk function 0x478e4bcc (xlt 0x47927bcc; walks the
list at 0x478ed538) -> `0x478e4b68(Event)` -> InsertTailList -> `gEventQueue[Tpl]` -> pending mask.
Callers of CoreInsertEvent: 0x478d5b70, 0x478d6f7c, 0x478d6fbc, 0x478d7018, 0x478d89e8, 0x478e4c24,
0x478e4ca4, 0x478e5070. Which caller runs for our EVT_NOTIFY_SIGNAL registration events is exactly what
the target window below will show.

## 4. Expected state at the write (TCG ground truth)

| item | TCG | xlt (+0x43000) |
| --- | --- | --- |
| Event (x3) | 0x1ffa32c98 | 0x1ffff9c98 |
| Tpl (x2) | 8 | 8 |
| gEventQueue[Tpl] head (x0) | 0x478ee770 | 0x47931770 |
| node (x4 = Event+0x48) | 0x1ffa32ce0 | 0x1ffff9ce0 |
| pending mask | 0x47908a08 | 0x4794ba08 |
| after insert | node.flink=head, node.blink=head->blink, head.blink=node, pending |= 1<<8 | same |

The xlt event object is field-identical to TCG (sig "evnt", Type 0x200, Tpl 8, NotifyFunction
0x479282ec, NotifyContext 0x4792fee8, SignalCount 2), except Event+0x48/+0x50 = 0/0 (TCG 0/0x478ee770):
the node was never inserted and later removed by the dispatcher. So the bug is "CoreInsertEvent not
reached", not a bad argument/decoder: the two 4 KiB code windows are byte-identical.

## 5. Single window for code

Trace xlt **0x47927b68-0x47927bc8** (CoreInsertEvent entry through the pending-mask store), with
`XLT_TRACE_LIMIT` large (2e9). Expected hit: x3=0x1ffff9c98, x2=8, x0=0x47931770, x1=0x1ffff9ce0.
If it is never hit, probe the callers in this order: 0x47927bcc (walk, 0x478e4bcc+0x43000), then
0x47918b70 (0x478d5b70+0x43000) and the dispatcher 0x4792a608. If it is hit but the writes do not
stick, dump 0x479316f0-0x479317f0 and 0x1ffff9c98-0x1ffff9d20 immediately after.
