# xlt P2.4 — Advanced SIMD integer batch 1 (vec3)

Status: implemented and locally verified in the worktree; **not committed** (exp/t159 own the next commit decision).
Baseline: `8aaefe8` plus the uncommitted t154/t158 work. Author for any later commit: `lshan99q`.

## Scope

This batch covers the integer multiply, widening/narrowing, shift and adjacent
saturating forms that t157 found in the XNU kernel `.text` (2,207,886/2,212,228
instructions supported before this batch; 99.804%).

Implemented in `xlt/src/vec.{h,cpp}` and wired through decode, JIT lift, and the
P2 interpreter:

| Family | Forms |
|---|---|
| same-width multiply | `mul` 8/16/32-bit lanes |
| widening multiply | `smull/umull/smlal/umlal/smlsl/umlsl`, all `*2` upper-half forms |
| widening add/sub | `saddl/uaddl/ssubl/usubl`, `saddw/uaddw/ssubw/usubw`, all `*2` |
| widening shift | `sshll/ushll`, `*2` |
| narrow | `xtn/sqxtn/sqxtun`, `shrn/rshrn`, `*2` for each |
| add-high-narrow | `addhn/raddhn`, `*2` |
| immediate shifts | `shl/ushr/sshr`, `shrn/rshrn`, `srshr/urshr`, `srsra/ssra/usra`, `sli/sri` |
| register shifts | `ushl/sshl` |
| saturating | `sqadd/uqadd/sqsub/uqsub` |
| scalar long multiply | `umull/smull/smlal/umlal/smlsl/umlsl`, `umaddl/smaddl/umsubsl/smsubsl` |

Q/size select the lane width and 64/128-bit writeback. Narrowing and `*2`
forms preserve the untouched half of the destination; 64-bit destinations
zero the high half. Saturation and rounding use A64 semantics in the helpers.
Unsupported forms still set `unsupported`/trap; no silent NOP was added.

### Scalar UMULL/SMULL regression fix

Capstone uses the same `ARM64_INS_UMULL/SMULL/...` ids for scalar and vector
forms. The first WIP mapped all of them to `kVecMulWide`, so scalar
`0x9bbb7e78` (`umull x24,w19,w27`) was rejected as a non-vector shape and EDK2
stopped at 634 B. Decode now inspects the operand kinds:

- vector forms -> `kVecMulWide` with the existing selector;
- scalar forms -> `kMul/kMadd/kMsub`, with `Insn::mul_signed` set for
  `SMULL/SMLAL/SMLSL/SMADDL/SMSUBL`;
- JIT/P2 sign-extend the 32-bit W sources when `mul_signed` is set.

## Fixture

`xlt/tests/fixtures/p2/vec3/{start.S,link.ld,build.sh}` contains 11 groups plus
two scalar regression cases (27 output lines): same-width mul, widening
mul/accumulate/subtract, widening add/sub, widening shifts, narrowing,
add-high-narrow, immediate shifts, saturating add/sub, and scalar UMULL/SMULL.
The fixture enables `CPACR_EL1.FPEN` and prints each result through semihosting.

Runner: `xlt/tests/vec3_engine_test` builds the fixture and checks the exact
output hash; `make -C xlt test` now discovers 6 test binaries.

## Verification

- `make -C xlt -j8`: clean build.
- `make -C xlt test`: 6/6 PASS — decode 769, exclusive 36, p2_idregs 66,
  p2_irq 79, vec3 vector batch, vector smoke.
- Fixture (`xlt/build/fixtures/p2/vec3.elf`, sha256
  `e2f654ae941bd2e1ef592fba514f75e1c19ba60d381defac6870692a3d9569f8`):
  - TCG (`-M virt,gic-version=3 -cpu cortex-a76 -semihosting`)
  - xlt JIT (`xlt run`)
  - xlt P2 (`XLT_P2_AFTER_PC=0x40080000`)
  - QEMU `-M xlt -accel xlt`
  all produce 891 bytes with sha256
  `a35465be11028e75bb37913cd3fe657007ffdaf328c8517799c63d7e0ef079cc` (27 lines).
- P1/P2 runner (`xlt/qemu/p2/run.sh --engine xlt --only p1|p2`): PASS, exact
  oracles `259/19/419/316/26` bytes.
- `mmu16k` fixture: TCG and xlt both sha256
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`
  (470 bytes), no regression.
- Distro AAVMF build (`-M xlt -accel xlt`, 90 s): unchanged 78-byte banner,
  sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`.
- M0 2G DEBUG short run (300 s timeout, no ESP): 1,574 bytes, last line
  `Loading PEIM at ... DxeIpl.efi`, no `unsupported P2 instruction`, no crash.
  This is the expected DxeIpl stopping point for 2G and confirms the scalar
  UMULL fix; the 7G long run is exp's t156/t159 work.
- QEMU binary rebuilt with the current libxlt:
  `79512cba74a2a8ed4692107ca9ec4849548102c1a477459d0978883c5e5f1791`.
- xlt binary: `d1ca3eb1f7378f3b6026d91cb7a27050ccb4877c29ce3c6874ac4c411df5b652`.

## Known gaps / next batches

- `sli/sri`, `srsra/ssra/usra`, register `sshl` and the saturating helpers
  are implemented but not all have dedicated fixture cases; they should be
  added to vec4.
- Vector `EON` and vector-immediate `AND/EOR/BIC/ORN` are not A64 ASIMD
  encodings and remain explicit traps.
- t157's next groups (`tbl/tbx`, `zip/uzp/trn`, `rev16/32/64`, SIMD
  `ld1/st1/...`, reductions) are not in this batch.
- No commit was made; `git status` still shows t154/t158 WIP plus pre-existing
  untracked reports.
