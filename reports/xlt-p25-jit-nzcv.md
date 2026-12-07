# t206 — JIT lazy NZCV invalidation on `MSR NZCV`

## Conclusion

The JIT's `MSR NZCV` path called `xlt_sysreg_write(0xda10, …)` but left the region's
SSA flag cache valid and its `a_nz` slot stale. Every subsequent flag consumer in the
same region (ADC/SBC/CSEL/CSET/CCMP/conditional branch) re-used the pre-`MSR` flags.
P2 was already correct because it stores `regs->nzcv` directly.

Fix: after the sysreg helper call, reload `CpuRegs.nzcv` into the region flag slot and
mark the cache invalid, so the next consumer re-derives N/Z/C/V.

## Reproduction

`xlt/tests/fixtures/p2/msrnzcv/msrnzcv.c` writes PSTATE with `msr nzcv, xN` and
immediately consumes it. Pre-fix (block temporarily removed, rebuilt):

| case | TCG/P2 | JIT (pre-fix) | JIT (fixed) |
|---|---|---|---|
| `msr nzcv,#0x20000000; cset eq` | 0 | **1** | 0 |
| `msr nzcv,#0x40000000; cset eq` | 1 | **0** | 1 |
| `msr nzcv,#0x20000000; adc 0x100+0x200` | 0x301 | 0x301 (carry read correctly once Z was stale-free) | 0x301 |

The random differential from t205 (seed 20261207, 200 ADDS/SUBS + 120 ADCS/SBCS)
was also re-run: 321 lines, TCG/JIT/P2 identical (`fafac5c5…`).

## Fix

`xlt/src/lift.cpp`, `case Opcode::kMsr` (sysreg path):

```cpp
b.CreateCall(f, {c32(r, (uint32_t)sr), v});
if (sr == 0xda10) {
    storeNZ(r, b.CreateAlignedLoad(i32T(r),
                                   cpuField(r, (unsigned)offsetof(CpuRegs, nzcv)),
                                   Align(4)));
    r.fl.valid = false;
}
```

`storeNZ` updates the per-region flag slot; clearing `r.fl.valid` forces `ensureFlags()`
to re-derive the bits. The epilogue's conditional flag store (`any_flag_write`) remains
untouched: if a later instruction writes flags, the SSA value wins; otherwise the helper's
architectural store is already in `CpuRegs.nzcv`.

## Verification

| item | result |
|---|---|
| msrnzcv fixture (12 lines) | TCG = JIT = P2, sha256 `9efd19d59a655e87f1c2664801b30d7a491a5dd9d1dfdd1a668f5881b1bf5941` |
| msrnzcv ELF | `0c00d9aca047c9c0876e81c9bce958618c7f1f2b3abd894e81625de221c54850` (76,328 B) |
| t205 random differential (seed 20261207) | 321 lines, TCG = JIT = P2, sha256 `fafac5c5a7a4ead66c71d879a7fd20c53ea1fe5c396a32879bf301ee72babfa6` |
| `make -C xlt test` | PASS, 25 test binaries (decode_test 1,450 checks) |
| P1 runner | PASS |
| P2 runner | PASS — 259/19/419/316/26 B |
| mmu16k (TCG and `-M xlt`) | 470 B, sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` |
| distro AAVMF 60 s | 78 B, sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124) |
| xlt binary | `940910db1cdf50068e19a52b41f29cb3fafc429ab296c505af263df46a54357d` (11,715,768 B) |

## Notes / limitations

- No kernel 7G run was required for this task; the fix is instruction-local and covered by
  the fixture plus the t205 differential. The next 7G ladder item remains t210
  (`thread_func+0x18` data abort, FAR `0xfffffff298764000`).
- Other `MSR` targets that can change architectural state used by later instructions
  (`SPSR_EL1`, `SCTLR_EL1`, `TTBR*`) keep their existing behaviour: SPSR only takes effect
  on `ERET` (separate path), SCTLR/TTBR writes already end the flat region.
- No commit/push; t206 work is staged for the t208 commit series.
