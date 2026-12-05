# t128 — EL1t SP bank across JIT regions

Status: **pass**. Commit `32983079f39eaaddd10a9bf52ec409d5b4c14b51`
(`fix(xlt): preserve EL1t SP bank across JIT regions`), 6 files +55/−4,
pushed `a27d394..3298307`; remote matches.

## Root cause

The JIT keeps `CpuRegs.sp` in an alloca for the lifetime of a region.  An
`msr spsel` / `msr sp_el0` / `msr sp_el1` helper changes the active bank and
`CpuRegs.sp`, but the region epilogue then stored the stale cached SP over it.
Separately, a lifted `mov sp, xN` only updated the JIT cache and `CpuRegs.sp`
without synchronising the EL1t SP_EL0 shadow.

In addition, the P2 interpreter checked asynchronous IRQs on every
instruction.  TCG services an IRQ at translation-block granularity; per
instruction checks shifted the EL1t fixture's saved ELR by one loop body, so
the scenario was not byte-comparable.

## Fix

- Reload `CpuRegs.sp` and refresh the cached SP after SPSel and SP_EL0/SP_EL1
  helper calls, preventing the epilogue from reviving the pre-switch value.
- Every lifted SP write calls `xlt_sp_write`, which updates the active shadow
  bank (SP_EL0 for EL1t) as well as `CpuRegs.sp`.
- P2 takes asynchronous IRQs only at block boundaries (branch, call, return,
  exception-generating instruction), matching TCG's TB granularity.

## Verification

EL1t fixture: `/data2/xlt-work/t125/el1t/el1t.elf`
(sha256 `c4c2f737148ece70b37946f97a77264a8f15b29af8307ca3698ef833b1ddfd11`).

| path | runs | stdout sha256 | result |
|---|---|---|---|
| TCG oracle | 3 | `233c4977ea5510160487ac37eb7f14f82e04cfcbf0b7be79cf54316907992df5` | `sp_after=0x400ff000`, `sp_ok=1`, `el1t-ok` |
| xlt CLI | 3 | same | same |
| `-M xlt -accel xlt -kernel` | 3 | same | same |

`XLT_OPT=0/1/2/3` CLI runs also match the same hash.

Other gates:

- `make -C xlt test`: 5/5 (decode 654, exclusive 36, p2_idregs 66,
  p2_irq 79, vector smoke).
- `xlt/qemu/p2/run.sh --engine xlt --only p1`: PASS.
- `xlt/qemu/p2/run.sh --engine xlt --only p2`: PASS, oracles
  259/19/419/316/26 B.
- Distro AAVMF 60 s: 78 B, banner unchanged.

## Changed files

`xlt/src/p2.cpp`, `xlt/src/p2.h`, `xlt/src/lift.cpp`, `xlt/src/lift.h`,
`xlt/src/libxlt.cpp`, `xlt/src/jit.cpp`.
