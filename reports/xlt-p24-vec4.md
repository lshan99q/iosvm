# xlt P2.4 — Advanced SIMD integer batch 3 (vec4)

Status: implemented and locally verified in the worktree; **not committed** (a later
commit task owns the commit/push). Baseline: `8aaefe8` plus the uncommitted
t154/t155/t158 work. Author for any later commit: `lshan99q`.

Task: t159. Scope: the cross-lane/permute/structured-memory/reduction groups that
t157 found between the batch-2 code and the kernel's SIMD-heavy leaf functions
(`tbl.16b` 178, `ld1.b` 215, `addv.4s` 47, `zip1.4s` 21, `uminv`/`smaxv` ~150
occurrences, plus 378 structured loads/stores in the 7G payload).

## Scope

Implemented in `xlt/src/{xlt_insn.h,decode.cpp,vec.h,vec.cpp,lift.cpp,p2.cpp,jit.cpp}`
and covered by `xlt/tests/decode_test.cpp`, `xlt/tests/fixtures/p2/vec4/` and
`xlt/tests/vec4_engine_test`:

| Family | Forms |
|---|---|
| table lookup | `tbl/tbx` 8B/16B, 1–4 table registers, out-of-range: `tbl` → 0, `tbx` → old destination |
| permute | `zip1/zip2`, `uzp1/uzp2`, `trn1/trn2` for 8/16/32/64-bit elements, Q selects 8B/16B |
| byte reverse | `rev16`, `rev32`, `rev64` for all valid arrangements (8B/16B/4H/8H/2S/4S) |
| structured memory | `ld1/st1` (1–4 registers) and `ld2/st2`, `ld3/st3`, `ld4/st4` for 8/16/32/64-bit elements, non-lane and lane forms, `[Xn]` and post-index `[Xn], #imm` |
| replicate loads | `ld1r/ld2r/ld3r/ld4r` 8B/16B |
| reductions | `addv`, `smaxv`, `umaxv`, `sminv`, `uminv`, `saddlv`, `uaddlv` for B/H/S (and D where valid) |
| batch-2 backfill | `sli/sri` now fixture-covered and corrected; `srshr/urshr/srsra/ssra/usra/shrn/rshrn`, `sqadd/uqadd/sqsub/uqsub`, `ushl/sshl` covered and corrected (see below) |

New opcodes: `kVecTbl`, `kVecZip`, `kVecRev`, `kVecReduce`, `kVecLdStruct`,
`kVecStStruct`; `Insn` gained `vec_replicate`. Structured loads/stores carry the
structure count in `vec_op` (1–4), element width in `access_width`, lanes per
register in `access_count`; the lane index lives on the last vector operand.

### Semantics notes

- **TBL/TBX table size.** The A64 table is "a series of 128-bit registers
  concatenated": the index space is `16 * nregs` bytes even for the 8-byte (Q=0)
  result forms. QEMU's `disas_simd_tb` computes `len = (bits13-12 + 1) * 16` and
  `simd_tblx` indexes `aa64_vfp_qreg(env, (rn + (index >> 4)) % 32)`, which matched
  the TCG oracle; the implementation keeps the 16-byte stride and `limit = 16 *
  count`. Out-of-range bytes leave the old destination byte (TBX) or become zero
  (TBL), and bytes past the result width are zeroed.
- **Lane forms.** capstone 4.0.2 reports `vas=0` and no vector index for lane
  forms; the element size/lane index are decoded from the instruction word instead
  (see §Encoding findings), and the lane index is taken from the last operand's
  `vector_index`.
- **Post-index.** The immediate after the memory operand is the writeback amount;
  both engines advance the base by `writeback_disp` and the JIT/P2 paths keep the
  pre-increment address for the access itself. Structured lane stores and
  multi-register forms use the same bad-memory path (`read_data`/`write_data`,
  `emitLoad`/`emitStore`) as scalar/vector loads, so MMU and fault behaviour is
  unchanged.
- **Reductions** write the result in the destination element size (2× the source
  element width for `saddlv/uaddlv`), zero the rest of the 128-bit register, and
  use signed/unsigned element semantics respectively.
- **JIT/P2 parity.** Both engines share the same byte-level helpers
  (`xlt_vec_tbl/zip/rev/reduce/ld_struct/st_struct`), so their results are
  identical by construction; the memory staging buffer is assembled with 8/4/2/1
  byte accesses through the existing load/store helpers.

## Encoding findings

The structured-memory encoding was derived empirically (all structures × element
sizes × lane indices assembled into `/data2/xlt-work/t159/{matrix.S,matrix2.S}`
and compared against the words capstone reports):

- Multiple structures (`word >> 24 == 0b001100`): Q, element size bits 11-10,
  structure encoded in bits 15-13 (`000`/`010`/`100` = LD4/ST4, LD3/ST3,
  LD2/ST2; `011` = 1-register LD1, `101`/`111`/`001` = 2/3/4-register LD1),
  register count from the capstone id.
- Single structure (`word >> 24 == 0b001101`): `structure = 1 + 2*(bits13) +
  bit21` for LD1-LD4, element class `(bits15-13) >> 1` (8-bit lane, 16-bit lane,
  32/64-bit lane, replicate), lane index
  `8-bit: (Q<<3)|bits12-10`, `16-bit: (Q<<2)|bits12-11`, `32-bit: (Q<<1)|bit12`,
  `64-bit: Q`; replicate loads use bits 11-10 for the element size.
- capstone reports the list registers with their arrangement (`vas`) for the
  non-lane forms and `vas=0` for every lane form, setting `vector_index` only on
  the last vector operand, so both facts are used.

## Correctness fixes found while building vec4

These were real divergences from QEMU TCG, not just missing instructions:

- `xlt_vec_zip` JIT call ABI: the lift declared 9 arguments of the wrong types
  (`{i32,ptr,ptr,...}`) while the helper takes `(op, eb, lanes, alo, ahi, blo,
  bhi, dlo, dhi)` — JIT segfaulted on the first ZIP; fixed in `lift.cpp`.
- `sli/sri`: SLI keeps the destination's low `shift` bits; SRI keeps the
  destination's **top** `shift` bits and inserts `Vn >> shift` (QEMU `DO_SRI`
  deposit). The previous SRI kept the whole destination.
- `ushl/sshl`: the shift amount is the signed low **byte** of each element, and
  shifts with `|amount| >= esize` zero or sign-fill; the previous code used the
  full element as the shift amount.
- `rev16/32/64`: reverse element groups (2/4/8 bytes) rather than bytes within
  groups; the helper now takes the element size and width.
- `decode_struct_shape` initially used the wrong opcode bits for the lane class
  and structure count, which made `ld1 {v0.s}[1]` write a single byte per element;
  rewritten as described above.
- `PRINT_X` in the fixture printed `0xdeadbeef` because `print_v0` clobbered x0
  with the semihosting SYS_WRITE0 selector; `print_v0` now preserves x0/x1, so the
  test sees the real GPR values.

## Fixture

`xlt/tests/fixtures/p2/vec4/{start.S,link.ld,build.sh}` prints 111 result lines
(3,663 B): tbl/tbx identity and out-of-range for 1/2/3/4 tables (16B) and
8B (1/2/4 tables, limits 8/16/32), zip/uzp/trn for 16B/8B/8H/4H/4S/2D and Q=0,
rev16/32/64, `ld1` 1/2/4 registers with and without post-index, `ld2/ld3/ld4`
interleaved structures, `st2/st3/st4` round-trips through memory, lane `ld1`
(.b/.s), `ld2` .h, `ld3` .s, `ld4` .b and lane stores `st1` .b, `st2` .h,
`st3` .s, `ld1r/ld2r/ld3r/ld4r`, reductions (`addv` B/H/S, 8B form, `um inv`,
`umaxv/sminv/smaxv`, `saddlv/uaddlv` H/S/D, `smaxv .4h`), and the batch-2
backfill cases (`sli/sri/srshr/urshr/srsra/ssra/usra/shrn/rshrn/sqsub/uqadd/
ushl/sshl`).

Runner: `xlt/tests/vec4_engine_test` builds the fixture, runs both the JIT and the
P2 interpreter, and requires the exact 111-line hash; `make -C xlt test` now
discovers 7 test binaries.

## Verification

- `make -C xlt -j8`: clean build, no new warnings.
- `make -C xlt test`: **7/7 PASS** — decode 816 (added `test_vector_batch3`),
  exclusive 36, p2_idregs 66, p2_irq 79, vec3, vec4 (JIT and P2), vector smoke.
- Fixture `xlt/build/fixtures/p2/vec4.elf` sha256
  `aca9041a8dd93eb2b2af5a63889650165fe1acebee3d127486281744dfe9c712` (69,336 B):
  - TCG (`-M virt,gic-version=3 -cpu cortex-a76 -semihosting`)
  - xlt JIT (`xlt run`)
  - xlt P2 (`XLT_P2_AFTER_PC=0x40080000`)
  - QEMU `-M xlt -accel xlt` (semihosting SYS_WRITE0 goes to the PL011 chardev,
    so capture with `-serial file:…`; without it the run produces no output)
  all produce **111 lines / 3,663 B with sha256
  `af9a3cd79608665611812a4ad618a920ffff63c8edbbc763f1c4800a46b6ccb9`** —
  four-engine parity.
- P1 runner (`xlt/qemu/p1/run.sh`): PASS (parity, determinism, failure paths).
- P2 runner (`xlt/qemu/p2/run.sh`): PASS, exact oracles `259/19/419/316/26` bytes.
- `mmu16k` fixture: TCG, JIT and P2 all sha256
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`
  (470 bytes), no regression.
- Distro AAVMF build (`-M xlt -accel xlt`, 60 s): unchanged 78-byte banner,
  sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`
  (rc 124), same as the pre-batch baseline.
- QEMU rebuilt with the current libxlt (in-tree `xlt/qemu/build-xlt.sh`):
  `8836eecea139cd7daaa59c60ba0ef6217b7f6f3aca5262501505b4530c7d7b00`
  (113,013,280 B, deterministic across two rebuilds).
- xlt binary: `609bea039d8b41f043971f1063f47a42bc7058d6e69862a88de2dae223aa94b6`
  (11,407,168 B).

## Kernel reach (P2.4 7G, `-M xlt -accel xlt`)

The batch-3 build was not yet used for a 7G boot when this report was written; the
run that preceded it (11:15 libxlt, with the `uminv` fix) passed the `uminv b1,
v0.16b` stop and stopped 0x154 bytes later in the same `_strlen` region:

```
xlt: unsupported P2 instruction 9cfff7c1 at fffffff007465748
```

`0x9cfff7c1` is `ldr q1, <literal>` — a SIMD&FP PC-relative literal load, a
separate encoding class from this batch (runtime: 26,628 B serial, rc 70). This is
the next decode gap to pick up after vec4; the four-engine fixture parity above is
the batch-3 acceptance for t159.

## Known gaps / next

- SIMD&FP literal loads (`ldr qN, label`, `0x9c…/0x9d…/0x5c…` forms) are not
  decoded yet; they are the current 7G stop and are outside this batch.
- Vector `EON` and vector-immediate logical forms remain explicit traps (not A64
  ASIMD encodings); no silent NOPs.
- Vector lane stores other than `st1` lane, `st2/st3/st4` lane-register forms, and
  the multiple-structures store forms are implemented but not all have dedicated
  fixture cases yet; the fixture covers the kernel-relevant subset.
- The fixture uses semihosting, so `-M xlt` needs `-serial file:` to capture
  SYS_WRITE0 output; the engine's own stats line goes to stderr.
- No commit was made; `git status` still shows the t154/t155/t158 WIP plus the new
  vec4 files and pre-existing untracked reports.
