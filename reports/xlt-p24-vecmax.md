# xlt P2.4 — AdvSIMD integer min/max (three-same and pairwise) (t182)

Worktree state: all changes below are uncommitted (commit handled by a later task).
Baseline: t179 (`reports/xlt-p24-vecimm.md`), kernel stop at `umax v2.2s` (0x2ea26402,
kernel +0x32F83C).

## Scope

The kernel's next AdvSIMD class is the **integer minimum/maximum** group:

- three-same: `smax`, `umax`, `smin`, `umin` for `.8b/.16b/.4h/.8h/.2s/.4s`;
- pairwise: `smaxp`, `umaxp`, `sminp`, `uminp` for the same six arrangements.

The task card also listed `.2d`, but **the architecture does not define 2D forms** for
this group: `llvm-mc` rejects `smax/umax/smin/umin v0.2d, ...`. There is no 2D encoding
to implement, and the report records this so the gap list stays honest.

Q=0 results must clear the upper 64 bits; the helpers zero-fill the 16-byte vector and
the lift path additionally forces the hi half to zero for 64-bit arrangements.

## Encoding findings (verified with llvm-mc/llvm-objdump)

Class layout (AdvSIMD three-same, bit21=1, bit10=1):
`0 Q U 01110 size 1 Rm opcode Rn Rd`; `U` selects unsigned, `size` bits 23-22,
opcode bits 15-11: 0x18/0x1c for max (SMAX 0x18, UMAX 0x1c) and 0x1a/0x1e for min
(SMIN 0x1a, UMIN 0x1e); pairwise uses the `...101xx` opcodes (SMAXP 0x14, UMAXP 0x16,
SMINP 0x15, UMINP 0x17 in the low form).

| instruction | word | instruction | word |
| --- | --- | --- | --- |
| smax v0.8b | 0e226420 | umax v0.8b | 2e226420 |
| smax v0.16b | 4e226420 | umax v0.16b | 6e226420 |
| smax v0.4h | 0e626420 | umax v0.4h | 2e626420 |
| smax v0.8h | 4e626420 | umax v0.8h | 6e626420 |
| smax v0.2s | 0ea26420 | umax v0.2s | 2ea26420 |
| smax v0.4s | 4ea26420 | umax v0.4s | 6ea26420 |
| smin v0.16b | 4e226c20 | umin v0.16b | 6e226c20 |
| smaxp v0.16b | 4e22a420 | umaxp v0.16b | 6e22a420 |
| sminp v0.16b | 4e22ac20 | uminp v0.16b | 6e22ac20 |

The kernel stop word `0x2ea26402` is `umax v2.2s, v0.2s, v2.2s` (base 0x2ea26400,
Rd=2, Rn=0, Rm=2).

Capstone 4.0.2 decodes every form as three vector REG operands with the correct
arrangement (`vas` 1/2/3/4/5/6, `vector_index` -1), so no raw-word fallback was
needed; ids: SMAX 257, UMAX 372, SMIN 261, UMIN 375, SMAXP 255, UMAXP 370,
SMINP 259, UMINP 373.

## Implementation

- `xlt/src/xlt_insn.h`: `kVecMinMax` (vec_op 0 smax, 1 umax, 2 smin, 3 umin) and
  `kVecMinMaxP` (same vec_op mapping).
- `xlt/src/decode.cpp`: map the eight ids; conversion branch validates three vector
  operands and the legal size/lane pairs (eb1 8/16, eb2 4/8, eb4 2/4), then sets
  `vec_op`, `access_width = eb`, `access_count = lanes`; `opcode_name` returns
  `vecminmax`/`vecminmaxp`.
- `xlt/src/vec.cpp`: `mm_take()` compares sign-extended lanes for the signed ops and
  raw masked lanes for the unsigned ones; `xlt_vec_minmax` picks per lane;
  `xlt_vec_minmaxp` writes A-pair results into lanes `[0, lanes/2)` and B-pair results
  into `[lanes/2, lanes)`. Both zero-fill the vector before writing, so Q=0 forms
  naturally clear the upper half.
- `xlt/src/lift.cpp`, `xlt/src/p2.cpp`: one case each for the two opcodes
  (declFn `{i32,i32,i32,i64,i64,i64,i64,ptr,ptr}`); lift forces hi=0 for 64-bit forms.
- `xlt/src/jit.cpp`: registers `xlt_vec_minmax` and `xlt_vec_minmaxp`.

## Fixture

`xlt/tests/fixtures/p2/vecmax/{start.S,link.ld,build.sh,expected.txt}` — 42 output
lines:

- smax/umax/smin/umin for `.16b`, `.8b` (Q=0), `.8h`, `.4h` (Q=0), `.4s`, `.2s` (Q=0);
- pairwise smaxp/umaxp/sminp/uminp for `.16b`, `.8b` (Q=0), `.8h`, `.4h`, `.4s`, `.2s`;
- explicit `movi v1.8b,#0x80` / `movi v2.16b,#0x7f` boundary lines to exercise the
  sign/zero-extension difference.

Data vectors mix positive/negative and low/high values (0x80 = signed -128 but unsigned
128), so a sign/zero mix-up cannot pass. The fixture enables CPACR_EL1 FP/SIMD before
the first `ldr q` (TCG otherwise hangs silently on the unhandled trap).

## Verification

Four engines, byte-identical output (42 lines / 1,386 B):

| engine | command | sha256 |
| --- | --- | --- |
| TCG | `-M virt,gic-version=3 -cpu cortex-a76 -semihosting` | `03d7047ec194a4a4c8216e177b15af3dfd42158caca8d272c942da5e7b7338cc` |
| xlt JIT | `xlt run vecmax.elf` | same |
| xlt P2 | `XLT_P2_AFTER_PC=0x40080000 xlt run vecmax.elf` | same |
| `-M xlt` | `-M xlt -accel xlt -m 256M -serial file:` | same |

Fixture digests:

- `vecmax.elf` sha256 `6a67eac7ea36f7e5e8f1cc4c93e685c1825fb15b4cdd769f7d733da9e358c0b7`
  (67,240 B);
- `expected.txt` sha256 `03d7047e…` (42 lines, 1,386 B);
- `xlt/tests/vecmax_engine_test` builds the fixture and checks JIT + P2 against
  `expected.txt`.

Tests and gates:

- `make -C xlt test` — 17/17 binaries pass; `decode_test` 1,000 checks (new
  `test_vecmax()` covers all sizes/ops, Q=0/Q=1, and that no 2D form decodes);
- P1 runner PASS; P2 runner PASS (oracles 259/19/419/316/26 B);
- `mmu16k` TCG and `-M xlt`: 470 B, sha256
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`;
- AAVMF distro, 60 s: 78 B banner, sha256
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124 from
  timeout, unchanged).

Binaries: xlt `ab9189049cc63d7564755640d12de4d8ae203a93375671d79c146597207aedba`
(11,656,288 B); QEMU rebuilt in-tree via `xlt/qemu/build-xlt.sh`
`09efc49f493fc639590a2134315e333a78f102e4d4e003f2c85624674ddad537` (113,288,024 B).

## 7G kernel run

Command: standard 7G `-M xlt -accel xlt -m 7G -smp 1 -net none` boot with
`QEMU_EFI_64M.fd`, ESP `fat:rw:/data2/xlt-work/t133/esp`, payload at 0xF0000000,
2700 s timeout, serial `/data3/xlt-logs/t182/serial-7g.log`. Varstore is a fresh copy
of the known-good `/data2/xlt-work/t145/vars-t145-7g.fd`
(sha256 `b5d61568e03128e06e2abaccec16f99be01caf835f1f78c6dc5f6a1d0ef468db`, copied
while no QEMU was writing it).

Flakiness and result (two attempts):

| attempt | varstore | result |
| --- | --- | --- |
| 1 | `vars-7g.fd` (fresh t145 copy) | `ASSERT [DxeCore] …/Mem/Pool.c(484): Offset == MaxOffset` at serial 23,141 B (known DXE flake) |
| 2 | `vars-7g-b.fd` (fresh t145 copy) | booted; `jumping to f745d4a8` at 20:49:28; Darwin 22.5.0; `VM bootstrap done: 90 maps, 163 entries and 501 holes left`; timeslicing 10000/2500 us; stop 21:02:44 |

The successful run executed `umax` (+0x32F83C) and stopped 0x30 bytes later:

```
xlt: unsupported P2 instruction 0e0c0401 at fffffff00733386c
0x0e0c0401 = dup v1.2s, v0.s[1]   (kernel +0x32F86C)
```

So this batch's min/max group is cleared; the next class is the AdvSIMD `DUP` (element)
form `dup Vd.T, Vn.Ts[index]` (a separate decoder path, not part of the min/max group).
Serial 29,020 B sha256 `9a9d2ed5cb78896efd0ed04afad326846a5c7fb5139b31527f73bff76a5aa3d2`;
stderr 61 B sha256 `fa45fffaf693b4bb66b22234f8c3d139f7a48704cd9338928adf1d461c6b0756`.

## Known gaps

- `.2d` min/max does not exist (not a gap).
- Vector `fmaxp/fminp/faddp` (FP pairwise) remain unsupported (separate opcode group);
  the integer pairwise forms here are complete.
- `smaxv/umaxv/sminv/uminv` reductions were already implemented in t159.
- 7G boots on this host are probabilistic (DXE `Pool.c` asserts); this batch needed two
  attempts (1 failure, 1 success) with identical binaries and fresh t145 varstore copies.
- Next kernel class: `dup v1.2s, v0.s[1]` (element DUP) at kernel +0x32F86C; not part
  of this batch.
