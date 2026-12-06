# xlt P2.4 — AdvSIMD DUP/INS element forms and byte-element moves (t186)

Worktree state: changes below are uncommitted (commit handled by a later task).
Baseline: commit `6ad8c72` (focused P2.4 ladder commit); kernel stop at
`dup v1.2s, v0.s[1]` (0x0e0c0401, kernel +0x32F86C).

## Scope

The Darwin kernel's next AdvSIMD class is the "copy" group (C7.2 AdvSIMD copy), not
only the element broadcast:

- `dup Vd.T, Vn.Ts[index]` for every destination arrangement the architecture allows
  (16B/8B, 8H/4H, 4S/2S, 2D) with the source lane taken from `imm5`; Q=0 clears the
  upper 64 bits of the destination;
- `ins Vd.Ts[index1], Vn.Ts[index2]` (element-to-element), `ins Vd.Ts[index], Wn/Xn`
  (general) and the byte/word `mov` aliases (`mov v0.b[3], w1`, `umov w1, v0.b[3]`,
  `smov w1, v0.b[3]`) used by strlen/memcpy loops;
- `dup Vd.T, Wn/Xn` (general form) was already supported and is covered by the same
  fixture so the two forms cannot regress each other.

Out of scope: SVE, FP `dup` beyond what the kernel uses, and unallocated encodings.

## Encoding findings (llvm-mc/llvm-objdump, capstone 4.0.2 operand dump)

Class layout (`AdvSIMD copy`): `0 Q 0 01110 000 immlo 0 0000 immhi Rn Rd` for the
element/general forms. The element size comes from the lowest set bit of `imm5`
(bits 20-16); the lane index is `imm5 >> (size+1)`. The destination arrangement (and
therefore Q) comes from the destination register's VAS; the source register is a full
128-bit Vn.

| encoding | instruction |
| --- | --- |
| 0x4e0c0401 | dup v1.4s, v0.s[1] |
| 0x0e0c0401 | dup v1.2s, v0.s[1] (kernel stop) |
| 0x0e070401 | dup v1.8b, v0.b[3] |
| 0x4e1f0401 | dup v1.16b, v0.b[15] |
| 0x4e180401 | dup v1.2d, v0.d[1] |
| 0x0e0a0401 | dup v1.4h, v0.h[2] |
| 0x4e040c20 / 0x4e080c00 / 0x4e010c40 | dup v0.4s,w1 / dup v0.2d,x0 / dup v0.16b,w2 |
| 0x6e0c4420 | ins v0.s[1], v1.s[2] |
| 0x6e070420 | ins v0.b[3], v1.b[0] |
| 0x4e061c40 | ins v0.h[1], w2 (mov alias) |
| 0x4e181c00 | ins v0.d[1], x0 |
| 0x4e1f1c60 | ins v0.b[15], w3 |
| 0x4e071c20 | mov v0.b[3], w1 (INS general alias) |
| 0x0e073c01 | umov w1, v0.b[3] |
| 0x6e146420 | mov v0.s[2], v1.s[3] |

Capstone 4.0.2 decodes the element DUP as `dup` with the destination VAS on operand 0
and the source element on operand 1 (`vec_index` set, `vas=0`), i.e. the decoder can
take the lane index from the operand instead of re-deriving it. The INS forms are
already reported as `ins` with both lane indices; only the element-DUP arm was missing
(the old decoder required operand 1 to be a GPR).

## Implementation

- `xlt/src/decode.cpp`: the `kDup` block now accepts `operands[1]` as a vector element.
  It derives `eb = 1 << ctz(imm5)` and `index = imm5 >> (ctz+1)`, cross-checks the
  capstone `vec_index` and the destination element size (`vec_elem_bytes(vas)`), sets
  `vec_op = 1`, `access_width = eb`, `access_count = vec_lanes(vas)`. The general form
  keeps `vec_op = 0` and the existing VAS switch. INS/UMOV/SMOV were already complete
  (destination index from imm5, source index from capstone, general/byte widths), so
  they only gained tests.
- `xlt/src/vec.cpp/.h`: `xlt_vec_dup_elem(eb, lanes, index, alo, ahi, *dlo, *dhi)`
  broadcasts `lane(a, index, eb)` into every destination lane and zero-fills the unused
  bytes.
- `xlt/src/lift.cpp`: `kDup` branch `vec_op == 1` calls the helper with
  `op(1).vec_index` and zeroes the high half for 64-bit destinations.
- `xlt/src/p2.cpp`: same branch directly on `regs->v`.
- `xlt/src/jit.cpp`: registers `xlt_vec_dup_elem`.

## Fixture and evidence

`xlt/tests/fixtures/p2/vecdup/{start.S,link.ld,build.sh,expected.txt}`, 25 output lines:

- 9 element DUPs: 4S, 2S, 16B, 8B, 8H, 4H, 2D, 16B lane 0, 4S lane 3;
- 5 INS element: 4S lanes 1<-2, 16B 3<-0, 8H 1<-5, 2D 1<-0, 16B 15<-15;
- 4 INS general: byte, halfword, word, doubleword (with 32/64-bit GPR sources);
- 5 UMOV/SMOV/byte-mov: `umov w6,v0.b[3]`, `umov w7,v0.b[15]`,
  `umov x8,v0.d[1]`, `smov w9,v0.b[3]` (sign-extended), `umov w10,v0.b[7]`;
- 2 `mov` element aliases (`mov v0.s[2], v3.s[3]`, `mov v0.h[0], v3.h[7]`).

Results (all four engines byte-identical, 25 lines / 825 B):

```
TCG      8f1c760144851c87b74414696580155034c5d367210d7ed16faf01e347103af8
JIT      8f1c760144851c87b74414696580155034c5d367210d7ed16faf01e347103af8
P2       8f1c760144851c87b74414696580155034c5d367210d7ed16faf01e347103af8
-M xlt   8f1c760144851c87b74414696580155034c5d367210d7ed16faf01e347103af8
```

`xlt/tests/vecdup_engine_test` compares the JIT and P2 output with `expected.txt`;
`test_vecdup()` in `xlt/tests/decode_test.cpp` adds 29 decode checks (1029 total).

Binaries: xlt `e8f43619d64342487ce69b4ccc60d6ed0037da91f0e0a18386a8184a36e5c8dc`
(11,672,616 B); QEMU rebuilt in-tree with `xlt/qemu/build-xlt.sh`
`3ed580faaff7fe47be743cdc51a26a35744c8d525b2f5abe3680722cb18d177d`; vecdup ELF
`7c831acbfa5e6f2ca8255704c544cc5617b1873e7b194a810917e3eaabdf85bf` (67,184 B).

## Regression gates

- `make -C xlt test`: 18/18 test binaries pass (decode 1029, exclusive 36, p2_idregs
  66, p2_irq 79, lse, lsealign, fpmin, twomisc, vec3, vec4, vec5, vecimm, vecmax,
  vecdup, aliases, atpar, align2, vector smoke).
- P1 runner PASS; P2 runner PASS 259/19/419/316/26 B.
- mmu16k TCG and `-M xlt`: 470 B,
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
- AAVMF distro 60 s: 78 B,
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124).

## Kernel reach (7G, 2700 s)

Run 21:24:52 (QEMU `3ed580fa…`, fresh t145 varstore copy sha `b5d61568…`, 2700 s):
booted without any flaky DXE assert; payload prefix 26,628 B, `jumping to f745d4a8`
at 21:39:30, Darwin Kernel Version 22.5.0 banner, `vm_page_bootstrap: 110394 free
pages, 159942 wired pages`, `VM bootstrap done: 90 maps, 163 entries and 500 holes
left`, timeslicing 10000/2500 us, then stopped at 21:50:09 (10 m 39 s after the jump):

```
xlt: unsupported P2 instruction d50328bf at fffffff0072d0208
0xd50328bf = hint #0x45    (kernel +0x2CC208)
```

This boot took a different path than the t182 run (500 vs 501 holes, and it stopped
0x2CC208 — before the t182 `dup` site at +0x32F86C), so it does not itself prove the
kernel executed `dup`; the four-engine vecdup fixture covers that. The new stop is an
unallocated `hint` encoding, which is architecturally a NOP for the OS — a separate
decoder gap, not a DUP/INS issue. Serial 29,761 B sha256
`cbbb969f17dba4ecc82b4db3b53436b90769f10d5f73bd45474a78863a24a0c1`; stderr 61 B
sha256 `6fe2bef9fe764073fb58c578df04f904502e3ca99e7b89951ea592b0ba290f8a`.

## Known gaps

- Only the forms the AArch64 base ISA defines are implemented; `dup .1d` and
  `ins` with mismatched element sizes are unallocated and remain traps.
- The `mov`-from-vector (UMOV) sign-extending forms are covered only for B; H/S forms
  use the same width-generic path and are exercised by the twomisc/aliases fixtures.
