# P2.4 Advanced SIMD integer/logic batch

SPDX-License-Identifier: MIT

## Result

Implemented the Advanced SIMD integer/logic batch needed after `INS/UMOV/SMOV`
and before Darwin pmap. The vec2 fixture is byte-identical between TCG, the
xlt JIT and the P2 interpreter:

```
sha256  b14835f31f2ff0cfad7a27a536fa1780dc735f24d2253d3e27e4c60cca87c5e4
```

Fixture: `xlt/tests/fixtures/p2/vec2/{start.S,link.ld,build.sh}`. It covers
logical register forms, ORR vector-immediate, MOVI/MVNI, integer
add/sub/neg/abs, all six compare forms, BSL/BIT/BIF, EXT 16B, and reuses
INS/UMOV/SMOV/DUP. The fixture enables CPACR_EL1.FPEN before touching SIMD.

## Implemented

- `xlt/src/vec.h`, `xlt/src/vec.cpp`: C helpers for 128-bit logical, lane
  arithmetic, unary, compare, bit-select, extract, MOVI/MVNI and ORR-immediate.
- `xlt/src/xlt_insn.h`: vector opcodes and `Insn::vec_op`.
- `xlt/src/decode.cpp`: Q/V, B/H/S/D operand mapping already present; this
  batch adds CMEQ/CMGE/CMGT/CMHI/CMHS/CMTST, BSL/BIT/BIF, EXT, MVNI and
  scalar-to-vector rewrites for AND/ORR/EOR/BIC/ORN/ADD/SUB/NEG/ABS/MOV,
  plus ORR vector-immediate. A two-operand ORR vector alias is MOV.
- `xlt/src/lift.cpp`: JIT helper calls for each form.
- `xlt/src/p2.cpp`: interpreter implementation of the same forms.
- `xlt/src/jit.cpp`: all `xlt_vec_*` symbols registered.
- `xlt/qemu/build-xlt.sh`: `vec.cpp` added to the PIC libxlt source list.

## Explicit gaps / traps

- Vector `EON` and vector-immediate AND/EOR/BIC/ORN are not A64 ASIMD forms
  (GAS/clang reject them; EON is a scalar GPR instruction). They keep the
  existing explicit unsupported trap rather than being silently ignored.
- Only ORR immediate is accepted for vector-immediate logical ops, per the
  architecture.
- EXT 8B (`Q=0`) semantics are implemented but not exercised by the current
  fixture; a separate small test is desirable.

## Verification

- `make -C xlt test`: 5/5 binaries; decode 769, exclusive 36, p2_idregs 66,
  p2_irq 79, vector smoke.
- Vec2 TCG / xlt JIT / xlt P2 (`XLT_P2_AFTER_PC=0x40080000`) all produce the
  same 8-line stdout and sha256 above.
- Final QEMU rebuilt from the current libxlt; `xlt/qemu/p2/run.sh --engine xlt
  --only p2` and `--only p1` both PASS (259/19/419/316/26 B).
- 2G DEBUG (240 s, no ESP): 1,574 B ending at `Loading PEIM ...
  DxeIpl.efi`; rc124 timeout, no crash/unsupported. This is too short to reach
  Bds. The 7G kernel run needs exp's long run to confirm the new post-INSERT
  stop; no 7G claim is made here.
- `make -C xlt test` 5/5 after the final decode/MOV/BSL fixes.
