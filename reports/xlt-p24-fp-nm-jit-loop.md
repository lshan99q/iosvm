# xlt P2.4 — FMINNM/FMAXNM and the JIT movz/movk+subs deviation (t165)

Date: 2026-12-06. Tree: worktree on top of `d7be3da` (committed SIMD batches
in `def9d24`), no commit made by this task.

## Scope

1. **FMINNM/FMAXNM** — ARMv8 NaN-propagating min/max, scalar S/D and
   Advanced SIMD 2S/4S/2D (FP16 `.4h/.8h` deliberately out of scope: different
   opcode group, needs `fullfp16`).
2. **JIT `movz/movk` + `subs` loop deviation** — the t155/`xlt-p24-commit-verify`
   observation: a JIT-path program that builds a >32-bit counter with
   `movz/movk` and loops with `subs/b.ne` reportedly exits after one iteration
   under the JIT while the interpreter loops correctly.

## FMINNM/FMAXNM semantics and implementation

Arm rule (QEMU `fpu/softfloat-parts.c.inc:1321`, `minmax_isnum` path; ARM NaN
selection in `fpu/softfloat-specialize.c.inc:390`):

- one operand qNaN and the other numeric → the numeric operand (NM forms only;
  plain FMIN/FMAX always propagate the NaN);
- any sNaN, or both NaN → ARM `pick_nan`: A if A is sNaN, else B if B is sNaN,
  else A if A is qNaN, else B; sNaN is quietened; with FPCR.DN=1 the default
  NaN is returned instead;
- equal zeros: FMIN returns −0 if either operand is −0; FMAX returns −0 only
  when both are −0; otherwise compare by value.

Implementation:

- `xlt/src/fp.cpp` — `minmax_bits(op, a, b, is_double, fpcr)` with op codes
  0=fmin, 1=fmax, 2=fminnm, 3=fmaxnm; `is_quiet_nan_bits`,
  `pick_nan_bits`; `xlt_fp_minmax` delegates to it. New
  `xlt_vec_fp_minmax(op, eb, lanes, alo, ahi, blo, bhi, fpcr, *dlo, *dhi)`
  applies it lane-wise on 16-byte vectors (byte-offset lane extraction, so no
  UB for eb=8 in the high half). sNaN raises the model's IOC flag
  (`g_flags |= 1`).
- `xlt/src/xlt_insn.h` — `kFminnm`, `kFmaxnm`, `kVecFpMinMax`.
- `xlt/src/decode.cpp` — `FMINNM/FMAXNM` in `map_opcode`; scalar forms accepted
  by the existing 3-operand FP block (`vec_width` 4/8, `vec_width`→ S/D);
  vector forms are converted by the SIMD three-same block to
  `kVecFpMinMax` with `vec_op` 0..3, `access_width = element bytes`,
  `access_count = lanes`. A capstone-failure fallback `decode_fp_minmax_nm()`
  decodes the raw word (scalar mask `0xdfa00c00 == 0x1e200800`, opc 4..7;
  vector mask `0xbf200400 == 0x0e200400`, fpopcode `bit23<<5 | bits15-11` =
  0x3e/0x1e/0x38/0x18). Note: capstone 4.0.2 *does* decode these instructions;
  an earlier probe wrongly read "unsupported" only because `map_opcode` had no
  case and decode returned before filling operands.
- `xlt/src/lift.cpp` — `case kVecFpMinMax` (helper call with FPCR from
  `xlt_sysreg_read(0xda20)`); scalar `kFminnm/kFmaxnm` added to the FP binary
  chain (fop 7..10 → `xlt_fp_minmax(fop-7, ...)`).
- `xlt/src/p2.cpp` — `kVecFpMinMax` case and scalar `kFminnm/kFmaxnm`
  (`mmop` 0..3).
- `xlt/src/jit.cpp` — registers `xlt_vec_fp_minmax`.
- **Immediate-zero form:** A64 has none. `fmin s0,s1,#0.0`, `fmaxnm d0,d1,#0.0`,
  `fminnm h0,h1,#0.0` and `fmin v0.4s,v1.4s,#0.0` are all rejected by clang and
  GNU as; QEMU's a64.decode has no FMNMX immediate patterns. The only "zero"
  operands are registers or FMOV immediates, so none was implemented.

Bug found and fixed during verification: the max-of-zeros rule used
`(a & b) & ~sign`, which turned max(−0,−0) into +0. Correct: min → `a|b|sign`,
max → `a & b` (sign is the AND of the operand signs).

## Fixture and evidence

`xlt/tests/fixtures/p2/fpmin/` (start.S, link.ld, build.sh, expected.txt):
15 lines covering scalar S/D qNaN/1, 1/qNaN, sNaN/1, qNaN/qNaN, ±0 min/max,
±inf, the non-NM propagation contrast, vector 4S/2D NaN and ±0 lanes, and a
DN=1 both-NaN case. `xlt/tests/fpmin_engine_test` compares JIT and P2 against
`expected.txt` (TCG-recorded).

- fpmin ELF sha256 `8cdfc349960481609c752f23d7e8d7044a81b71ca1d56c5423c9fa340e7ab8ff`.
- Output (15 lines / 495 B) sha256
  `a4b0b09453b2990f2d30bd377261907c02f7945a0304929a304e6dff76a3889f`
  identical on TCG, xlt JIT, xlt P2 and `-M xlt -accel xlt`.
- FP oracle `/data2/xlt-work/t143/fp/fp_oracle.c` extended with
  `fminnm/fmaxnm` rows (D_BIN/S_BIN plus 18 kv/kv32 rows: qNaN/1, 1/qNaN,
  qNaN/qNaN, sNaN/1, ±0, both −0, ±inf, and the S variants). Rebuilt oracle
  produces 194 lines; TCG (semihosting output on the capture stream), xlt JIT
  and xlt P2 all sha256
  `0a744f607cfcb85ae073e38c325e504bdc05c066977af388022bd958978b7d70`.

## JIT `movz/movk` + `subs` loop deviation

Attempted reproductions (all under `/data2/xlt-work/t165/movk/`, printed
loop counts and/or values through semihosting):

- counter built by `movz #imm, lsl #16/32/48` + `movk`, decremented by
  `subs x2, x2, #1` until zero (small, 0x10000 and >2³² values);
- same with `subs x2, x2, x9` where the decrement register is itself built by
  `movk` (exercises the case where the post-iteration value has a zero low word
  and a nonzero high word — the shape a truncating Z flag would mispredict);
- 400-instruction loop body (400 independent `add`s) with 3, 10000 and 2²⁸
  iterations;
- `XLT_OPT=0/1/2/3` for each.

Result: **all four engines agree** on every case (TCG = xlt JIT = xlt P2), so
the deviation is not reproducible on the current tree with this shape. Two
things were ruled out by code inspection and experiment:

- **Z/N flag truncation** — `addSubFlags()` (`xlt/src/lift.cpp:361`) computes
  flags at 32/64 bits from the instruction's register width and compares the
  full-width result against zero; the "low 32 bits zero, high nonzero" case
  continues correctly.
- **movz/movk shift handling** — `kMovz/kMovk` lowering shifts the 16-bit
  immediate by `operands[1].shift_amount` and masks to the register width;
  `movz x2, #0x1000, lsl #16` prints 0x10000000 on all engines.

The earlier "JIT finished in 16 ms" observation was dead-code elimination in
the host JIT of the 400 unused `add x10` instructions (the guest counter
decrements 2²⁸ times but the body has no side effects), not an early exit; the
interpreter executes those adds, so P2 looks proportionally slower. No minimal
IR/disassembly difference could be produced: the translated loop is a plain
`subs`+`b.ne` with the body's dead ALU ops removed.

**Open for a follow-up:** the original t155 program was not preserved, so if
the deviation is real its trigger is still unknown. Reproducer material, the
four engines and the two ruled-out hypotheses above are recorded here; a
follow-up should re-run the exact t155 binary (not available in the tree) or
capture `XLT_DUMP_IR` for the failing loop before/after the first iteration.

## Gates

- `make -C xlt test`: **10/10 PASS** — decode_test 887 checks (new
  `test_fp_minmax_nm()`), exclusive 36, p2_idregs 66, p2_irq 79, lse, vec3,
  vec4, vec5, fpmin, vector smoke.
- P1 runner PASS (parity/determinism/failure paths); P2 runner PASS with
  oracles 259/19/419/316/26 B.
- mmu16k: TCG and `-M xlt` 470 B sha
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
- AAVMF distro banner: 78 B sha
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124
  from the 60 s timeout, unchanged).

## Binaries

- `xlt/build/xlt`: sha256
  `c8c47fe1b8e4cc6cb77d69d8dc93665fe0c90b9b18c2372633c3d16c1f0dc435`
  (11,479,768 B).
- QEMU (in-tree `xlt/qemu/build-xlt.sh`): sha256
  `51f34872e2adbcaecb5bc57b806e53488e1c6f20fd7bed174a105852ec9d75c5`.
- fpmin ELF: `8cdfc349…` (67,712 B).

## Known gaps

- FP16 `fminnm/fmaxnm v.4h/.8h` not implemented (explicit unsupported trap).
- FMIN/FMAX/FMINNM/FMAXNM have no immediate form in A64 (not a gap).
- The JIT `movz/movk`+`subs` deviation is unresolved and not reproducible on
  the current tree; see the section above for reproducer and exclusions.
