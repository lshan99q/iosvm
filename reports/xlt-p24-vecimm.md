# xlt P2.4 — AdvSIMD modified immediates (t179)

Worktree state: all changes below are uncommitted (commit handled by a later task).
Baseline: t177 (`reports/xlt-p24-aliases.md`), kernel stop at `movi d8, #0x000000ffffffff`
(0x2f00e5e8, kernel +0x2F8A60).

## Scope

The kernel's next AdvSIMD class is the **modified immediate** group, not just MOVI: the
decoder previously understood only the 8-bit-shifted MOVI/MVNI form (t154). This batch
covers the whole C7.2 "AdvSIMD modified immediate" encoding class:

- MOVI (vector): 8-bit lanes (byte replicated), 16-bit lanes LSL #0/#8, 32-bit lanes
  LSL #0/#8/#16/#24, MSL #8/#16, 64-bit expanded immediate (single D and 2D forms);
- MVNI (vector): 32-bit lanes with LSL/MSL (the architecture does not define MVNI for
  8/16-bit lanes);
- ORR/BIC (vector, immediate): 16-bit and 32-bit lanes, LSL #0/#8(/16/24), the
  destination is also the source operand;
- FMOV (vector, immediate): half, single and double precision (the `.2d` form needs Q=1;
  the scalar `fmov d0,#imm` encoding stays on the existing FP path);
- EOR/AND (vector, immediate) do not exist in A64; the existing explicit trap for those
  encodings is retained.

## Encoding findings (verified with llvm-mc/llvm-objdump and QEMU's disassembler logic)

Class layout: `0 Q op 0 1 1 1 1 0 0 0 0 0 abc cmode o2 1 defgh Rd`; the immediate is
`imm8 = defgh | abc<<5`. Bit 29 is the `op`/negate bit, bit 30 `Q`, bit 11 `o2`.
Masks used by the decoder: bit31=0, bits 28-19 == 0x1E0, bit10==1.

| encoding | instruction | expansion |
| --- | --- | --- |
| cmode 0000/0010/0100/0110, op=0/1 | MOVI/MVNI .4S/.2S | `imm8 << {0,8,16,24}` (op=1 inverts) |
| cmode 1000/1010, op=0 | MOVI .8H/.4H | `imm8` / `imm8 << 8` (16-bit pattern) |
| cmode 1100/1101, op=0/1 | MOVI/MVNI MSL #8/#16 | `(imm8 << shift) | ((1<<shift)-1)`; op=1 inverts |
| cmode 1110, op=0 | MOVI .16B/.8B | `imm8` repeated in every byte |
| cmode 1110, op=1 | MOVI .2D/D expanded | each set bit of imm8 becomes an 0xFF byte |
| cmode 1111, op=0, o2=0 | FMOV .4S/.2S | VFPExpandImm(32) |
| cmode 1111, op=1, o2=0 | FMOV .2D | VFPExpandImm(64), Q must be 1 |
| cmode 1111, op=0, o2=1 | FMOV .8H/.4H | VFPExpandImm(16), requires FP16 |
| cmode 1/3/5/7, op=0/1 | ORR/BIC .4S/.2S | `imm8 << {0,8,16,24}` (op=1 = BIC) |
| cmode 9/11, op=0/1 | ORR/BIC .8H/.4H | `imm8` / `imm8 << 8` |

Sample words: MOVI .16B #0x12 = 0x4f00e640; MOVI .4S #0x12, lsl #24 = 0x4f006640;
MOVI .4S #0x12, msl #8 = 0x4f00c640; MOVI .2D #0xff = 0x6f00e420;
MOVI d0,#0x000000ffffffff = 0x2f00e5e0 (the kernel's class); MOVI .2D
#0x00ffffffffffff = 0x6f01e7e0; MVNI .4S #0x12, msl #8 = 0x6f00c640;
ORR .4S #0xff = 0x4f0717e0; BIC .8H #0xff, lsl #8 = 0x6f07b7e0;
FMOV .4S #1.0 = 0x4f03f600; FMOV .2D #1.0 = 0x6f03f600; FMOV .8H #1.0 = 0x4f03fe00.

Note that ORR/BIC (vector, immediate) are **two-operand** instructions (`ORR Vd.T, #imm`,
destination is read); the decoder sets a `kVecOrrImm`/`kVecBicImm` with two operands and the
engines read the old destination. This differs from the AArch32 VORR/VBIC forms.

## Implementation

- `xlt/src/decode.cpp`: new `decode_vec_imm(uint32_t word, Insn *out)` that decodes the
  whole class from the raw word (capstone 4.0.2 mislabels the odd-cmode encodings as FMOV,
  so relying on it was not an option). It produces `kVecMovi`/`kVecMvni` (expanded 64-bit
  pattern in operand 1), `kVecOrrImm`/`kVecBicImm` (imm8 + LSL shift), or `kVecFmovImm`
  (expanded pattern), with access_width/access_count set from the arrangement. Unallocated
  combinations (MVNI 8/16-bit lanes, `fmov .1d`, o2 with non-FMOV cmodes) are marked
  unsupported (explicit trap).
- `xlt/src/xlt_insn.h`: `kVecBicImm`, `kVecFmovImm`.
- `xlt/src/vec.cpp`/`vec.h`: `xlt_vec_movi_imm` (replicate pattern), `xlt_vec_fmov_imm`,
  `xlt_vec_bic_imm` (dest & ~pattern). `xlt_vec_orr_imm` now clears the upper 64 bits of a
  Q=0 destination, matching the architectural "write to a 64-bit vector register zeroes the
  upper half" rule (found by the fixture against TCG).
- `xlt/src/lift.cpp`, `xlt/src/p2.cpp`: JIT and P2 cases for the three new opcodes; MOVI
  now passes the expanded pattern (no imm8/shift reconstruction). `xlt/src/jit.cpp`
  registers the new symbols.

## Fixture and evidence

`xlt/tests/fixtures/p2/vecimm/`: 50 lines covering every cmode, MSL #8/#16, 64-bit
expanded, D/Q forms, repeated immediates, all ORR/BIC shifts, and FMOV H/S/D values
(including negatives and non-representable-in-1-bit patterns). `expected.txt` is the TCG
capture; `build.sh` builds with `-march=armv8.2-a+fp16` for the half-precision forms.
`xlt/tests/vecimm_engine_test` compares the JIT and P2 digests.

- vecimm ELF sha256: `41ccce6ea6ef4e54daa7f30609ab0b0459ddbe5d34b3f52ad47373566f1f1ddd`
  (67,080 B).
- Output: 50 lines / 1,650 B, sha256
  `9d091c3c0d86383157ee7591b84e8149921c4632d9f03c3e4bdc2babdbb9b371` on TCG, xlt JIT,
  xlt P2 and `-M xlt` (four engines identical; `-M xlt` needs `-serial file:`).
- decode tests: `test_vecimm()` adds 33 checks (980 total).

## Regression gates

- `make -C xlt test`: 16 test binaries pass.
- P1 runner: PASS. P2 runner: PASS (259/19/419/316/26 bytes).
- mmu16k: TCG and `-M xlt` both 470 B sha
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
- AAVMF distro 60 s: 78 B sha
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124).
- Existing fixtures (vec3/vec4/vec5/lse/fpmin/twomisc/atpar/aliases/align2) unchanged.

Binaries: `xlt/build/xlt` sha256
`c03e4afd3ae62e0f1564bae389c6a62f9282239affe6d15348418e5e7b3b4499` (11,638,616 B);
QEMU (rebuilt in-tree with `xlt/qemu/build-xlt.sh`) sha256
`d243bff2e277059f026be2dc8df91d4c9a204723870bfed93ca88f201a2527a8` (113,265,800 B).

## 7G run

Command: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none`, pflash
`QEMU_EFI_64M.fd` + a copy of the known-good t145 varstore
(`/data2/xlt-work/t145/vars-t145-7g.fd`, sha256
`b5d61568e03128e06e2abaccec16f99be01caf835f1f78c6dc5f6a1d0ef468db`, copied while no QEMU
was writing it), ESP `fat:rw:/data2/xlt-work/t133/esp`, payload loader at `0xF0000000`,
`-serial file:` (the engine's serial output goes to the PL011), 1500–2700 s timeout.

| attempt | result |
| --- | --- |
| a1 (1500 s) | `ASSERT [DxeCore] …/Mem/Pool.c(484): Offset == MaxOffset` at 23,853 B, killed (flaky DXE boot) |
| a2 (1500 s) | booted: Darwin banner at 19:36, kernel ran past timeslicing; timeout at 19:43 before a stop; serial 29,761 B sha `4be5bc28…` |
| b (2700 s) | booted and **stopped after the ladder** (see below); serial 29,761 B sha `6c5f12ce…` |

Attempt b timeline: launched 19:44:02, payload prefix 26,628 B
(`cf8a777b…`) reached ~19:54, kernel `jumping to f745d4a8`, Darwin
`22.5.0` banner, `VM bootstrap done: 90 maps, 163 entries and 500 holes left`,
Firehose/OSLog/timeslicing all executed, then stopped 20:08:14 (24m12s wall,
≈11 min of kernel time) with:

    xlt: unsupported P2 instruction 2ea26402 at fffffff00733383c

Kernel VA `+0x32F83C`; word `0x2ea26402` = `umax v2.2s, v0.2s, v2.2s`
(AdvSIMD three-same unsigned maximum, Q=0 form; `02 64 a2 2e`). The previous
stops `movi d8, #0x000000ffffffff` (+0x2F8A60) and `cnt v0.8b` (+0x302384) no
longer trap — this batch is what carries the kernel past `movi`. The next
ladder is the three-same integer min/max group (SMAX/UMAX/SMIN/UMIN and the
pairwise variants as encountered), followed by remaining three-same ops.

## Known gaps

- FMOV (scalar, half-precision) immediate (`fmov h0,#imm`) remains an explicit trap.
- EOR/AND (vector, immediate) are not A64 instructions; the trap is intentional.
- 16-bit/8-bit MVNI encodings are unallocated in A64 and trap.
