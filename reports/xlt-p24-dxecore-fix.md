# P2.4 DxeCore 0x4794CE08 write-fault fix

Status: engine fault fixed; next DxeCore blocker found. No commit.

## Root cause and fix

The DEBUG AAVMF fault at `0x4794CE08` was:

- instruction `dc zva, x3` (`0xd50b7423`) inside
  `MdeModulePkg/Core/Dxe/.../BaseMemoryLibOptDxe` `InternalMemZeroMem`.
- Capstone 4.0.2 exposes operand 0 as `ARM64_OP_SYS` (`zva`, sys=1) and
  operand 1 as `ARM64_OP_REG` x3.
- The old P2 `kDc` path read operand 0 via `read(0)`. A SYS/immediate
  operand has no register value, so it returned 0 and the engine zeroed
  64 bytes at address 0. That produced the level-3 write fault with
  `FAR=0`, `ESR=0x96000047`, and the `CoreProcessFvImageFile` backtrace.

The fix in `xlt/src/p2.cpp` finds the first `OperandKind::kReg` operand and
zeroes a 64-byte block (`DCZID_EL0=4`) at that address, preserving the
software-TLB invalidation.

## Verification

- `make -C xlt -j8`: pass.
- `make -C xlt test`: pass, 5 binaries:
  decode 633 checks, exclusive 36, p2_idregs 66, p2_irq 35, vector smoke.
- `xlt/qemu/p2/run.sh --engine xlt --only p1`: pass.
- `xlt/qemu/p2/run.sh --engine xlt --only p2`: pass; 259/19/419/316/26 B
  TCG/xlt identical.
- Distro AAVMF, 60 s: 78 B serial, banner unchanged.
- DEBUG AAVMF, 420-600 s: 2,209 B serial, no `Synchronous Exception`,
  no `0x4794CE08`. This is progress beyond the previous 1,864 B
  (`Loading DXE CORE` line end).

## New blocker

After the DC fault is gone, DxeCore stops at:

```
Loading DXE CORE at 0x0004792E000 EntryPoint=0x000479368F8
ASSERT_EFI_ERROR (Status = Out of Resources)
ASSERT [DxeCore] .../Misc/DebugImageInfo.c(83):
  !(((INTN)(RETURN_STATUS)(Status)) < 0)
```

There is no `HOBLIST` serial line (TCG's next gate at 2,056 B) and no
BdsDxe/Shell/XNULOADER. Serial ends at the assert.

Control experiment: running with DC zeroing skipped (`XLT_P2_DC_NOZERO`,
temporary, removed) produced the same 2,209 B serial and same
`DebugImageInfo.c(83)` Out of Resources assert. Therefore the new stop is
not caused by the DC zeroing in this engine. The DC fix itself is valid.

A RAM inspection at the assert showed DxeCore's `gMemoryMap` containing a
large `EfiConventionalMemory` range (0x44020000..0x4790cfff), so the
failure is not explained by an entirely empty map; the next task is to
trace `CoreAllocatePages`/GCD state and compare it with TCG.

DC/vector temporary debug switches were removed; the worktree still has
unrelated SMP/PCTRACE/event-log WIP. No commit or push was made.

## Files changed for this investigation

- `xlt/src/p2.cpp`: DC ZVA operand fix (final), temporary DC debug removed.
- `reports/xlt-p24-dxecore-fix.md`: this report.

No QEMU machine or patch changes were required for the fix.
