# P2.4 DEBUG DxeCore Out of Resources — root cause and result

## Summary

The DEBUG AAVMF stop at `MdeModulePkg/Core/Dxe/Misc/DebugImageInfo.c:83`
(`ASSERT_EFI_ERROR (Status = Out of Resources)`) was caused by a P2
interpreter/lifter bug, not by a missing EFI memory range.

`CoreInternalAllocatePages.part.0` computes the page mask with:

```
0x4793c79c  cb5433f6  neg x22, x20, lsr #12
0x4793c7a0  8b543042  add x2, x2, x20, lsr #12
0x4793c7a4  8a0202d6  and x22, x22, x2
```

`x20` is the 0x1000 alignment and `x22` is `NumberOfPages` (0x401). P2
and the lifter treated `kNeg` as a plain negation and ignored the shifted
register operand. They produced `-0x1000` instead of `-(0x1000 >> 12) = -1`,
so the following `AND` zeroed `NumberOfPages`. `FindFreePages` was then
entered with `pages=0` and returned `EFI_OUT_OF_RESOURCES` even though the
memory map contained large conventional ranges.

## Fix

- `xlt/src/p2.cpp` `kNeg`: evaluate operands with shift:
  `eval(op(insn, 1), w)` instead of `read(1)`.
- `xlt/src/lift.cpp` `kNeg`: `opValue(r, op(1), w)` instead of `read(1)`.

The t83 `dc zva` fix (select the register operand rather than the SYS
operand) is also required for this run and remains in the worktree.

## Verification

- `make -C xlt -j8`: pass.
- `make -C xlt test`: decode 633, exclusive 36, p2_idregs 66, p2_irq 35,
  vector smoke — 5/5 pass.
- `xlt/qemu/p2/run.sh --engine xlt --only p1` and `--only p2`: PASS;
  P2 serial oracles 259/19/419/316/26 bytes identical to TCG.
- Distro firmware 60 s: rc124, 78 bytes, banner unchanged:
  `UEFI firmware (version 2024.02-2ubuntu0.10 built at 15:40:28 on Sep 23 2026)`.
- DEBUG `QEMU_EFI_64M.fd` (2 GiB, fresh vars): rc70, serial 3,548 bytes.
  HOBLIST is printed, allocation succeeds, and the last serial line is:
  `Loading driver at 0x000BFE11000 EntryPoint=0x000BFE1A6E0 DevicePathDxe.efi`.
  The next stop is a separate, explicit FP-unsupported instruction:
  `xlt: unsupported P2 instruction 6d06a408 at 4794cc88`
  (`stp d8, d9, [x0, #0x68]`, a double-precision pair store). This is
  outside the DxeCore allocator fix and is the next engine task.

## Not included

No commit was made. Debug-only allocator logging was removed from
`xlt/src/p2.cpp`; the diagnostic worktree changes (p2/lift) are otherwise
the intended fix. The DC ZVA fix from t83 is also still uncommitted.
