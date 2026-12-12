# Scalar FP D-form / lane FMOV fixes (t217) — independent verification

Task: t219. Status: **FAIL** (one high-severity gap; everything else PASS).

t217 has no commit of its own. The fix was committed as
`571c6a2ddac9c147f70c9a24ddc724a47929a056` ("fix(xlt): handle SIMD scalar
add/sub and lane FMOV", the focused commit verified in t224), so this
verification uses a clean `git archive 571c6a2` snapshot. That is the only
published tree containing the t217 changes.

## 1. Snapshot / build identity

| Item | Value |
|---|---|
| Snapshot | `/data2/xlt-work/t224/verify` from `git archive 571c6a2` (809 files) |
| xlt | 11,721,760 B, sha256 `66b760ae54ed84e9a5fdd18bd5505d185579f052a4e1709357f6d2c3429ccaca` (clean rebuild reproduced the same sha) |
| Build | `make -C xlt -j16` 16.83 s, 159 warnings all from LLVM headers, 0 from xlt sources |
| QEMU | `/data2/xlt-work/t224/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`, sha256 `30c6d199…` (pristine 8.2.2 + repo patches) |

## 2. fpscalar2 — four-engine parity: PASS

Fixture built from the snapshot: `fpscalar2.elf` sha `d95d7446…` (67,280 B).
Guest output is 396 B; CLI appends the `xlt: wall=…` status line, so the
comparison uses the TCG-sized prefix.

| Engine | Guest sha256 (prefix) |
|---|---|
| TCG | `8c791ffe08047d87…` (matches t217's expected) |
| xlt CLI (JIT) | same |
| xlt CLI `XLT_P2_FORCE=1` | same |
| QEMU `-M xlt` | same |

This covers the lane-1 insert write form (`fmov v0.d[1],xN` preserving the low
half), `fmov d0,xN` upper-zeroing, the integer scalar `add/sub d0,d0,d2`
forms (upper-zero result) and the FP D/S scalar rows.

## 3. `fmov_d1.elf` — FAIL

Artifact: `/data2/xlt-work/t209/sem/fmov_d1.elf`, sha
`6185aad380b82f16e27535420697717b164f842af5e2b477b9d92e33f3e3a5f3`
(single line of output; instructions at 0x400813f4-0x4008140c:
`movi v0.16b,#0; mov x0,#0x1234; fmov d0,x0; mov x0,#0x5678; fmov v0.d[1],x0;
fmov x11,d0; fmov x9,v0.d[1]`).

| Engine | Output | Verdict |
|---|---|---|
| TCG | `lo=0x0000000000001234 hi=0x0000000000005678` | reference |
| xlt CLI (JIT) | `lo=0x0000000000001234 hi=0x0000000000001234` | **FAIL** — lane-1 read returns the low half |
| xlt CLI `XLT_P2_FORCE=1` | `lo=0x0000000000001234 hi=0x0000000000001234` | **FAIL** |
| QEMU `-M xlt` | `lo=0x0000000000001234 hi=0x0000000000001234` | **FAIL** |

The write direction is correct (fpscalar2 row 1 proves the inserted high half
survives and `fmov d0` zeroes the top). The bug is the **read** form
`fmov xN, vD.d[1]` (word `0x9eae0009` in this ELF), which is decoded by the
generic `kFmov` path (`xlt/src/decode.cpp:2433-2472`, last branch) without a
`vec_index`/lane-1 extraction. Both consumers then use the low 64 bits:

- JIT: `xlt/src/lift.cpp:1651-1653` `writeRegRef(..., readFp(r, op(1)))` reads
  lane 0 of the D register (the `Fmov` op is not rewritten to an extract).
- P2: `xlt/src/p2.cpp:2682-2684` `write_reg(..., read_fp(op(insn, 1)))` does
  the same.

Suggested fix: in `decode.cpp` detect the GPR-destination / 128-bit-V-source
read form and rewrite it to a lane-1 64-bit extract (analogous to the write
form handled at lines 2437-2448), then make JIT/P2 read `vec_index == 1`.
`add d0,d0,d2` behaves correctly (implemented, not a no-op) in fpscalar2.

## 4. Scalar FP D-form spot check: PASS

`/data2/xlt-work/t143/fp/fp_oracle.elf` (sha `2ff7e0ef…`) exercises
fadd/fsub/fmul/fdiv/fmax/fmin/fcmp/fcvt/fcvtas/frint/fcvtl etc. Guest output
is 5,387 B.

| Engine | Guest sha256 |
|---|---|
| TCG | `3cac1e8607d4b49d…` |
| xlt CLI / `XLT_P2_FORCE=1` / `-M xlt` | same (`3cac1e86…` prefix) |

## 5. Regressions

| Check | Result |
|---|---|
| `make -C xlt test` | PASS 28/28 |
| P1 `xlt/qemu/p1/run.sh` | PASS (parity, determinism, failure behaviour) |
| P2 `xlt/qemu/p2/run.sh` | PASS (P2.1/P2.2/P2.3, 259/19/419/316/26 B) |
| mmu16k (`-M xlt`) | 470 B, sha `3e5b9b540138eb89…` |
| AAVMF distro | 78 B, sha `b143e9d5f021b525…`, rc 124 (timeout) |
| FP oracle | `3cac1e8607d4b49d…` (all engines) |

Logs: `/data3/xlt-logs/t219/` (`fx/*`, `test.log`, `p1.log`, `p2.log`,
`distro/serial3.log`).

## 6. Findings

1. **High (blocker)** — `fmov xN, vD.d[1]` (lane-1 read) is not modelled by
   JIT or P2; it reads lane 0. `fmov_d1.elf` therefore prints
   `hi=0x1234` instead of `0x5678` on every xlt path. The t217 fix covered
   only the write form.
2. Low — the t219 card's `git archive <t217 sha>` step cannot be executed
   literally because t217 was never committed; used `571c6a2` (the t224
   focused commit carrying the t217 changes). This should be stated in the
   report/task record.
3. Info — CLI/QEMU output comparisons must use the guest prefix because
   `xlt run` appends a `xlt: wall=…` line.

## Verdict

**FAIL** — the scalar FP D-form work, lane-1 insert write form, `add d0,d0,d2`
behaviour and all regressions pass, but the required `fmov_d1.elf` case fails
on JIT, P2 and QEMU because the lane-1 FMOV read form is unimplemented.
