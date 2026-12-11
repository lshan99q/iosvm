# Pool / protocol-node corruption watch (t110)

SPDX-License-Identifier: MIT

## Result

I did **not** find a guest store that overwrites a pool `pool`/`ptal`,
protocol `prte`, or handle `hndl` signature in the 2G DEBUG boot I could
run. The signature-filter store watch recorded 308 hits, but every hit was
a store into the **current DxeCore stack** (q = 0x4792d2f8..0x4792dd88,
SP nearby), where a stack slot temporarily contains a handle value. No hit
was in the protocol/pool allocations at 0xbfa... or the xlt protocol
database nodes.

The 0xAF-filled `remove-symbol-file` path is therefore **not** explained
by a guest store over a pool signature. It is consistent with exp t111's
TCG ordering evidence: TCG does `Print(valid path) -> Clear(0xAF)`, while
xlt reaches the Clear/free state first and then prints the 0xAF-filled
buffer. That is a **use-after-free/order divergence in the unload/print
path**, not a silent pool overwrite caught by this watch.

## Runs

- Signature watch (`XLT_WATCH_SIG=1`, `XLT_STOP_PC=4793b248`, 2G DEBUG):
  serial 10,288 B, ended at `xlt: guest MMIO read failed` after
  `Loading driver ... ArmTimerDxe.efi`; no `Pool.c`/`Handle.c` assert.
  stderr 25,893 B = 308 P2SIG lines + the fatal.
- Pool scan run (`XLT_STOP_PC=0x4793b248`, `XLT_SCAN_POOL=1`,
  `XLT_PDB_WALK=47956380`, 2G DEBUG, 600 s timeout): serial **10,660 B**,
  after `remove-symbol-file` with a long 0xAF fill, then
  `ASSERT [DxeCore] Hand/Handle.c(72): CR has Bad Signature`; the stop PC
  did not fire (`CpuDeadLoop` was not at 0x4793b248), so no P2PDB/pool dump
  was produced.
- A corrected stop at DxeCore `CpuDeadLoop` offset 0xd248 was attempted;
  the run reached 10,419 B and stopped at
  `ASSERT [DxeCore] .../BaseIoLibIntrinsic/IoLibArmVirt.c(686):
  (Address & 3) == 0` without triggering the stop (the assert path does
  not reach that CpuDeadLoop in this build).
- The 2G path remains nondeterministic: earlier runs hit
  `Pool.c(730) Tail->Signature`, `Handle.c(72)`, or IoLib(686); 12G hits
  the 0xAF path followed by Handle.c(72).

## Interpretation

The protocol database static head is not being overwritten: earlier
mProtocolDatabase Flink low-32 matched TCG exactly and no late write to the
head was observed. The failure moves between pool/handle/IO asserts across
runs, which points to **stack/heap corruption from the unload path or to
the 0xAF free-before-print buffer**, not to a deterministic pool writer.
The next useful comparison is exp t111's TCG print/clear PC pair versus the
xlt unload call chain (CoreUnloadImage/CoreRemoveImage/symbol cleanup).

## Reproduction knobs

- `XLT_WATCH_SIG=1` filters writes whose target currently holds a 32-bit
  `pool`/`ptal` or 64-bit `hndl`/`prte` value; logs PC, qword address,
  width, value, SP.
- `XLT_PDB_WALK=<head>` dumps protocol-list nodes at a stop.
- `XLT_SCAN_POOL=1` scans for `pool` heads and checks each computed tail
  `ptal` signature at a stop.
- `XLT_NO_IRQ=1` skips IRQ delivery for the IRQ-path control experiment
  (a full run did not complete in the time available; no conclusion).

No engine fix was made and no commit was created. Existing debug
instrumentation remains in `xlt/src/p2.cpp`; P1/P2/tests were not changed
by this diagnostic build (`make -C xlt test` PASS 5/5).
