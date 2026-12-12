# t126 — first pool/handle metadata writer (not captured)

Status: **failed / inconclusive**. No commit.

## What was instrumented

`XLT_IRQ_CHECK=1` now installs a checked-store path:

- P2 interpreter `write_phys` RAM writes call `xlt_checked_store`.
- JIT `emitStore` branches on exported `xlt_check_store_active` and calls
  `xlt_checked_store(addr,value,size,pc)` instead of the direct store.
- The QEMU machine `xltm_write_mem` hook calls `xlt_check_host_write` after a
  completed MMIO write when the address is guest RAM.
- The check path keeps a startup signature index (`pool`, `ptal`, `prte`,
  `hndl`, `phd0`, `phd1`), a 64-entry write ring, and verifies the index after
  each IRQ/ERET. New signatures written by the guest are added dynamically.
- Stack addresses within ±2 MiB of the IRQ SP are excluded from indexing.

The path is env-gated; with `XLT_IRQ_CHECK` unset the JIT branch is not taken
and P2 uses its normal direct store.

## M0 2G results

Two 500 s runs, M0 2 GiB pflash, no ESP:

| run | rc | serial | stderr | result |
|---|---|---|---|---|
| 1 | 124 | 10,154 B | 26,804 B | `Handle.c(72) CR has Bad Signature` |
| 2 | 124 | 10,238 B | 26,804 B | `Handle.c(112) CR has Bad Signature` |

Both logged `P2IRQIDX entries=0` at the first IRQ, then only host-side changes
on DxeCore stack locations:

```
P2SIGCHANGE where=host seq=0 addr=4795dd28 old=65747270 new=4 new_signature=0
P2SIGCHANGE where=host seq=0 addr=4795dd48 old=65747270 new=aff new_signature=0
```

These are **false positives**: the locations are DxeCore stack slots that held a
transient `prte` value, not pool metadata. The host callback also sees MMIO
writes, not virtio DMA. No pool/IHANDLE signature index was established before
the failure.

After excluding the SP window and not checking before the first IRQ, a 180 s
probe only reached DxeIpl and produced no index or mismatch, so the final
configuration was not re-run to the same failure point before priority moved to
t128.

## Uncovered paths

- QEMU virtio DMA writes directly into the RAM MemoryRegion; `xltm_write_mem`
  only sees P2-initiated MMIO. Full DMA coverage requires replacing the RAM
  region with `MemoryRegionOps` (or an equivalent listener).
- JIT store coverage exists but the final check runs forced the P2 interpreter,
  so JIT checked stores were not exercised by the M0 capture.
- Host writes to pflash/MMIO are not guest RAM writes and are intentionally not
  indexed.

## Verification

- `make -C xlt test` passes 5/5 with the instrumentation in place.
- No commit; the worktree contains the t126 instrumentation only.
- Next: t128 (EL1t JIT bank fix) takes priority; after that, rerun with a real
  DMA write listener and capture the first non-signature metadata change.
