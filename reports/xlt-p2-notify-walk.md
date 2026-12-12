# P2 notify walk: why xlt dispatches 2 events vs TCG 539

Commit: `cd80f07`; builds: `xlt/build/xlt` 20:18, `qemu-8.2.2-xlt-build/qemu-system-aarch64` 20:19
Scratch: `/tmp/t65/` (gdbstub client, dumps, traces). No repo changes besides this report.

## 1. What was measured

### TCG side (gdbstub, `-M virt,gic-version=3`, `/tmp/t61/xlt.dtb`, 7 GiB)
Breakpoints on the module-init signal path and the dispatcher:

| PC | role | count in a 120 s run |
|---|---|---|
| 0x478e7b70 | CoreSignalEvent entry | 1 (only call is x30=0x478de8a8, the module-init call) |
| 0x478e7c54 | notify-list walk head load | 464 (walk iterations, all signals) |
| 0x478dfa7c | notify dispatcher `blr x2` | 17+ (run cut while boot was still in DXE) |

At the module-init CoreSignalEvent the recorded state was:
* flag byte [0x479089f8] = 0 (reentrancy guard clear)
* list head 0x478eced8: flink=0x1ff884220, blink=0x1ff2b2020 (non-empty)
* walk proceeds over the linked nodes (x22 sequence 0x1ff87c029, 0x1ff87cbcd, ...),
  i.e. the signal list itself is populated and walked.
* callback invocations 0x478e52ec = 8 (from t63), dispatch targets seen first:
  0x478dbab0, 0x478e7f60, 0x478dec28.

### xlt side (XLT_TRACE window 0x4792ab70-0x4792ad80, LIMIT=2e9, same input set)
29 trace lines; the function is entered from the module-init call site and returns normally:

* entry 0x4792ab70 (x30=0x479218a8); raises TPL (bl 0x47929ad8, returns 0);
  flag at the *rebased* address 0x4794b9f8 reads 0 (TCG 0x479089f8; the earlier
  report's raw 0x479089f8 was the TCG address — xlt's is +0x43000).
* sets the flag, creates its internal event (handle 0x1ffff08a8, type 0x200,
  TPL 0x10, callback 0x4792...), stores it, then calls the dispatch entry
  0x47922944 (= TCG 0x478df944) exactly like TCG.
* walks the list head 0x4792fed8: flink=0x1ffff0220 (non-empty), iterates nodes
  (x22: 0x1ffff0220 -> 0x1ffe8... -> ...), returns at 0x4792acac.
* the notify dispatcher 0x47922a7c is never entered for this call: the events
  created by the registration dispatcher (15 events, x2=0x479282ec) are not in
  the queue the dispatcher walks.

So the core-signal walk and the dispatch entry are both exercised by xlt; the
gap is that the 15 protocol-notify events created by dispatcher 0x4792a608 are
not enqueued for notify dispatch.

## 2. Event/node state (persistent, at fault)

| item | TCG (VA) | xlt (VA, +0x43000) |
|---|---|---|
| registration node | 0x478ecee8 | 0x4792fee8 |
| node+0x10 (event handle) | 0x1ffa32c98 | 0x1ffff9c98 |
| node+0x18 | 0x1ffa37098 | 0x1ffffe098 |
| node+0x20 notified flag | 1 | **0** |
| node+0x8 interface storage | 0x1ffe06088/0x1ffe060a0/0x200/1 | 0/0/0x200/0 |
| notify list head at signal | 0x1ff884220/0x1ff2b2020 | 0x1ffff0220/0x1ff86a020 |
| reentrancy flag | 0 (0x479089f8) | 0 (0x4794b9f8) |

The first persistent memory word that differs on this path is the event's
notified/interface state: node+0x20 = 1 (TCG) vs 0 (xlt) and the interface word
[node+8] = 0x1ffe06088 (TCG) vs 0 (xlt). Both are written by the callback
0x478e52ec (`str x1,[x0]` at 0x478e5330, x0=[node+8]) — i.e. they differ
*because* the callback never ran; they do not cause the walk to skip.

## 3. Walk counts per signal

* TCG module-init CoreSignalEvent: list non-empty, walk iterates; dispatch entry
  0x478df944 runs and invokes the queued notify callbacks (callback 0x478e52ec
  invoked 8x across boot).
* xlt module-init CoreSignalEvent: same list head 0x4792fed8, flink non-empty,
  walk iterates the same shape of nodes, dispatch entry 0x47922944 runs, but the
  dispatch loop only ever sees 2 queued entries across the whole boot
  (0x47922a7c hits: x2=0x4791eab0, 0x4792af60 — both TCG-early targets), never
  the 15 protocol-notify events.

## 4. Verdict and next probe (causal chain not fully closed)

* Not the signal list and not the walk: xlt builds/enters/walks the list
  (head 0x4792fed8 non-empty, nodes iterated) and calls the dispatch entry.
* Not DAIF/timer (previous report): PSTATE 0x3c5 both, dispatch chain software.
* The drop 539->2 happens at **event notification enqueue/signal**: the 15
  events created at 0x4792a648 with x2=0x479282ec are created successfully but
  never appear in the dispatch loop. TCG gets them into the queue via the
  dispatcher's signal call (0x478d5648, xlt 0x47928648) and the TPL lowering.
* Smallest instrumentation target: trace xlt 0x47928648-0x47928840 (the signal
  call made by the registration dispatcher at 0x4792a658) and the event object
  for one of the 15 events (event handle at [node+0x10], e.g. node 0x4792fee8 ->
  0x1ffff9c98, identity-mapped PA 0x1ffff9c98) to compare its NotifyList/TPL/
  SignalCount words with TCG's event (0x1ffa32c98). The first word that differs
  between those two event objects *before* the dispatch is the fix target; the
  engine-side fix is wherever that word is produced (CreateEventEx/signal path),
  not the faulting load.
* For code: the registration dispatcher does run in xlt; focus on the event
  signal path (0x47928648) and the event object fields, not on the dispatcher or
  the notify walk.

## 5. Reproduction

* TCG: `/tmp/t65/tcgbp3.py <port> <outdir> 120` (spawns QEMU with
  `-M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 7G`,
  pflash AAVMF, `-dtb /tmp/t61/xlt.dtb`, breakpoints 0x478e7b70/0x478dfa7c/0x478e7c54).
* xlt: the `/tmp/t65/sig` command (window 0x4792ab70-0x4792ad80), 420 s timeout,
  `XLT_P2_FAULT=1`; the same recipe with window 0x47928648-0x47928840 is the next run.
* Artifacts: `/tmp/t65/{sig/,walk/,tcg3/tcgbp3.json,tcgbp3.py}`; prior dumps
  `/tmp/t61/{xlt.dtb,canon/region2.bin,tcg-at-fault.bin}`.

## 6. Walk-body trace (addendum, /tmp/t65/walk)

Window 0x4792ad78-0x4792af40 (CoreSignalEvent walk body, LIMIT=2e9, 420 s) produced
8,606 XLTTRACE lines before the same `Synchronous Exception at 0x479219D4`:

* the walk iterates a long node chain under x22: head 0x4792fed8 -> 0x1ffff0220 ->
  0x1ff86a020 -> 0x1ff89c020/120/220/420/cc20 -> 0x1ff8c8020/... -> 0x1ff8e7320/...
  (818 iterations at each of 0x4792adf0-0x4792adfc, 817 at 0x4792ae0c-0x4792ae1c);
* the notify dispatcher 0x47922a7c is **not executed once** during this walk
  (`grep -c pc=0000000047922a7c = 0`);
* the walk leaves via 0x4792ae2c (`b` back into 0x4792adxx) and the run ends in the
  same fault at 0x479219d4.

So xlt does walk the list, but the walk's nodes never lead to a dispatch. TCG's
equivalent walk is bounded (464 iterations at 0x478e7c54) and dispatches elsewhere
(0x478dfa7c = 539 hits across boot). The next single probe is still the dispatcher
entry call from CoreSignalEvent (0x4792ac1c -> 0x47922944) with the event/notify
node contents at that moment: xlt calls it, but its queue is empty for the 15
protocol-notify events.
