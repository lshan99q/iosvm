# P2.4 — SIMD MLA/MLS (t211)

Status: implemented, four engines agree; 7G boot reaches a new class of stop.

## What was missing

`Opcode::kVecMul` and `xlt_vec_mul()` already existed (helper `op` 0=MUL,
1=MLA, 2=MLS, modular per-lane arithmetic), and both the JIT and P2 consumed
`insn.vec_op`. Decode, however, mapped only `ARM64_INS_MUL` to
`Opcode::kMul`, so `mla`/`mls` never reached the vector path. A second bug
made every Q=0 vector multiply write 16 lanes instead of 8/4/2: lift and P2
computed `lanes = 16 / eb` instead of using the instruction's lane count,
which also left stale bits in the upper 64 bits of the destination.

## Changes

- `xlt/src/decode.cpp`: `map_opcode` maps `ARM64_INS_MLA`/`ARM64_INS_MLS`
  to `Opcode::kMul`; the vector conversion sets `vec_op` 1 (MLA) or 2 (MLS)
  before returning `Opcode::kVecMul`.
- `xlt/src/lift.cpp`, `xlt/src/p2.cpp`: `Opcode::kVecMul` uses
  `lanes = insn.access_count` (Q=0 forms now zero the upper half, matching
  TCG/ARM).
- `xlt/tests/decode_test.cpp`: `test_vector_mla()` covers `.8b/.16b/.4h/.8h`
  MLA and `.4s/.2s` MLS (`vec_op`, element size, lane count), plus plain
  `mul` staying `vec_op == 0`. decode_test: 1,482 checks.
- `xlt/tests/fixtures/p2/mlacls/`: 18 oracle lines — MLA/MLS on
  `.8b/.16b/.4h/.8h/.2s/.4s`, wraparound cases (`.8b` 0xff+0x80*2,
  0x10−0x20; `.16b` 0xffff*0xffff), destinations equal to vN and vM
  (in-place), Q=0 forms.
- `xlt/tests/mlacls_engine_test`: builds the fixture and compares the byte
  output of JIT and P2 against `expected.txt`.

## Verification

| Engine | Command | sha256 of output |
|---|---|---|
| TCG oracle | `-M virt -accel tcg -cpu cortex-a76 -semihosting` | `4330e9483fa5aa648213f978667a295d94689b3e60e27f813d586d317421b4e1` |
| xlt JIT | `xlt/build/xlt run` | `4330e9483f…` |
| xlt P2 | `XLT_P2_AFTER_PC=0x40080000 xlt/build/xlt run` | `4330e9483f…` |
| QEMU `-M xlt -accel xlt` | serial file | `4330e9483f…` |

- Fixture ELF `f9775f0fe595b9b25b58cd35d9a7b27df8c3175f67547cd51f676d98a98b46e7`
  (79,592 B); `expected.txt` 882 B.
- `make -C xlt test`: 27/27 binaries pass; decode_test 1,482 checks.
- P1 runner PASS; P2 runner PASS (259/19/419/316/26 B).
- mmu16k: TCG and `-M xlt` both 470 B,
  sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
- AAVMF distro 60 s: 78 B banner, sha256
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`
  (rc 124 from timeout, unchanged).

Binaries: xlt `83a1fe8f8da2d47c467df9f903c22431e16b430c46ebe50bae25960960445b0f`
(11,704,512 B); QEMU `1c901939718a86f54296717f6b8d78ff76e328f0f9cc4e1732bf6f3959dae0dd`.

## 7G kernel run

Run of 2026-12-07 (12:53–13:35, 2700 s cap, fresh copy of the known-good
t145 varstore `b5d61568…`, QEMU `-M xlt -accel xlt -smp 1 -m 7G`), serial
`/data3/xlt-logs/t211/serial-7g.log`: 53,625 B, 306 s of kernel time after
`jumping to f745d4a8`. The run passed the t203 stop (`_skmem_sysctl_init`),
reached the Darwin banner, `mbinit`, dlil/ifnet, `BSD root: md0`, and then
panicked:

```
panic(cpu 0 caller 0xfffffff007aed1c0): IOKitBSDInit.cpp:1042 Assertion failed: pe
```

During the run one data abort was reported at the same instruction as t203,
but with a different (unmapped) pointer:

```
P2FAULT ec=25 pc=fffffff0076f76c8 far=fffffff7e32d0000 fsc=7 el=1
        sctlr=3454593d ttbr0=18fa18000 ttbr1=18fa19000 tcr=22a51a251a
P2WALK lvl1 desc=380000018fa40003 type=3 af=0 ap_ro=0
P2WALK lvl2 desc=0000000190320003 type=3 af=0
P2WALK lvl3 desc=0000000000000000 type=0   ← unmapped
```

The kernel continued past this abort and only panicked much later in IOKit,
so this is not a permission/MMU modelling bug: the fault is a level-3
translation fault on a pointer that looks like kernel-image address space,
i.e. the skmem sysctl object pointer itself differs from the mapped one.
This matches t210's "pointer value differs → trace the earlier divergence"
branch; the new stop for M1 is the IOKitBSDInit assertion, which is where
the next triage should start.
