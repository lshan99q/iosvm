# xlt P2.4 — Advanced SIMD two-register miscellaneous (t171)

Task t171 (attempt 93a2d6e3-5980-4173-937b-8e4b07f2f73c). Adds the NEON two-register
miscellaneous group that the DEBUG EDK2 kernel reaches after the LSE batch, plus the F1
follow-up from t170 (unaligned LSE atomics on the JIT path). No commit was made; the work is in
the worktree on top of the t165 tree.

## Scope

The 7G ladder stop was `cnt v0.8b, v0.8b` (word `0x0e205800`) at kernel VA
`0xfffffff007306384` (kernel +0x302384). Rather than only `cnt`, the whole two-register
miscellaneous family used by the EDK2/XNULOADER path is implemented:

| group | instructions |
| --- | --- |
| bit counting / reversal | `cnt` (8b/16b), `rbit` (8b/16b), `rev16`/`rev32`/`rev64` (already present, confirmed) |
| compare with zero | `cmeq`, `cmge`, `cmgt`, `cmle`, `cmlt` with `#0`; `cmtst` |
| saturating unary | `sqabs`, `sqneg` (B/H/S/D, Q=0/1) |
| absolute differences | `sabd`, `uabd`, `saba`, `uaba` (B/H/S/D, Q=0/1) |
| pairwise add | `addp` vector (B/H/S/D) and scalar `addp d0, v1.2d` |
| widen/narrow shifts | `shll`, `shll2`, `sqshrn`, `uqshrn`, `sqrshrn`, `uqrshrn` (incl. `*2` forms) |

Not implemented (recorded as gaps): `faddp`/`fmaxp`/`fminp` (FP pairwise), `addp` scalar S form
(does not exist in A64), `rev32` `2s` (does not exist), `pmull`/`pmull2` and crypto (out of scope).

## Encoding notes (Capstone 4.0.2 decodes all of these)

| mnemonic | word |
| --- | --- |
| `cnt v0.8b` / `cnt v0.16b` | `0x0e205820` / `0x4e205820` |
| `rbit v0.16b` / `rbit v0.8b` | `0x6e605820` / `0x2e605820` |
| `cmeq v0.4s, v1.4s, #0` | `0x4ea09820` |
| `cmgt v0.8h, v1.8h, #0` | `0x4e608820` |
| `cmge v0.2d, v1.2d, #0` | `0x6ee08820` |
| `cmle v0.4s, v1.4s, #0` | `0x6ea09820` |
| `cmlt v0.4s, v1.4s, #0` | `0x4ea0a820` |
| `cmtst v0.4s` | `0x4ea28c20` |
| `abs v0.4s` / `neg v0.4s` | `0x4ea0b820` / `0x6e60b820` |
| `sqabs v0.4s` / `sqneg v0.16b` | `0x4ea07820` / `0x6e207820` |
| `sabd v0.4s` / `uabd v0.8h` | `0x4ea27420` / `0x6e627420` |
| `saba v0.4s` / `uaba v0.16b` | `0x4ea27c20` / `0x6e227c20` |
| `addp v0.4s` / `addp v0.2d` | `0x4ea2bc20` / `0x4ee2bc20` |
| `addp d0, v1.2d` | `0x5ef1b820` |
| `shll v0.8h, v1.8b, #8` / `shll2` | `0x2e213820` / `0x6e213820` |
| `sqshrn v0.8b, v1.8h, #4` | `0x0f089420` |
| `uqshrn v0.8b, v1.8h, #4` | `0x2f189420` |

`addp` vector lane order is the one subtle point: for `lanes` elements the output is
`[a0+a1, a2+a3, …, b0+b1, b2+b3, …]` — the first half from Vn, the second from Vm (an early
implementation interleaved a/B pairs and was caught by the fixture).

## Implementation

- `xlt/src/xlt_insn.h`: new opcodes `kVecCnt`, `kVecRbit`, `kVecSqUnary` (vec_op 0/1),
  `kVecAbdAba` (0 sabd, 1 uabd, 2 saba, 3 uaba), `kVecAddp` (0 vector, 1 scalar).
- `xlt/src/vec.{h,cpp}`: `xlt_vec_cnt`, `xlt_vec_rbit`, `xlt_vec_sq_unary`, `xlt_vec_abd`
  (saba/uaba accumulate into the old destination), `xlt_vec_addp`, `xlt_vec_addp_scalar`;
  `xlt_vec_cmp` gained signed `<=0` (6) and `<0` (7); `xlt_vec_shift_imm` gained saturating
  narrowing ops 12..15 (`sqshrn`, `uqshrn`, `sqrshrn`, `uqrshrn`).
- `xlt/src/decode.cpp`: opcode mappings for CNT, CMLE, CMLT, SQABS, SQNEG, SABD, UABD, SABA,
  UABA, ADDP, SHLL/SHLL2, SQSHRN/UQSHRN/SQRSHRN/UQRSHRN (+2 variants); vec_op assignment; the
  vector conversion block handles the three-register `addp` and the scalar two-element form
  (operand 0 with `vas == 0`). SHLL/SHLL2 map to `kVecWidenShift` (signed shift), the `*2`
  narrowing forms set `vec_upper`.
- `xlt/src/lift.cpp` and `xlt/src/p2.cpp`: JIT and interpreter cases for all five new opcodes;
  `xlt/src/jit.cpp` registers the new helpers.
- Regression found and fixed during integration: `shl`/`ushr`/`sshr` had been grouped with
  `shll` in `map_opcode`, so they were decoded as `kVecWidenShift` and produced 16 lanes instead
  of 8 for Q=0 forms (vec3 output changed to an all-`0x02` line). They are back in the
  `kVecShiftImm` group; `vec3_engine_test` (sha `a35465be…`) passes again.

## F1 — unaligned LSE atomics on the JIT path

t170 reported that `ldadd`/`cas` with a misaligned address fault on TCG/P2 but silently execute on
the JIT (`xlt run` printed `unaligned-nofault`). The flat JIT has no guest exception model, so the
fix is a host-side trap that carries the architectural information: `emitAlignFaultCheck()` in
`xlt/src/lift.cpp` tests `addr & (natural_alignment - 1)` before every `kLseAt`, `kLseCas`,
`kLdxr/kLdaxr`, `kLdxp`, `kStxr/kStlxr`, `kStxp` and calls the noreturn
`xlt_lse_align_fault(pc, addr, size)` (`xlt/src/libxlt.cpp`), which reports
`xlt: alignment fault (LSE atomic, ESR 0x96000021) at <pc> addr=<addr> size=<n>` and exits 70.
P2 keeps delivering the real data abort (EC 0x25, DFSC 0x21) to the guest vector, byte-identical
to TCG. Addresses are naturally aligned in all existing fixtures and EDK2, so no behaviour
changes for valid guests.

The regression test `xlt/tests/lsealign_engine_test` builds
`xlt/tests/fixtures/p2/lsealign/` (the t170 probe: `ldadd w8, w8, [x1]` with `x1` at `+1`,
guest vector at `vbar_el1+0x200`) and asserts P2 output equals the TCG capture while the JIT
exits non-zero with the alignment-fault diagnostic and never prints `unaligned-nofault`.
ELF sha256 `1b57fbc175b6bf571911f282d55f41c59a6e31aae86eb8dd500fbeec34859116` (same as t170's).

## Fixture and evidence

`xlt/tests/fixtures/p2/twomisc/{start.S,link.ld,build.sh,expected.txt}` — 37 lines × 32 hex
digits, built with `-march=armv8.1-a` (required for LSE-free but SHLL/UABA are base v8; kept for
consistency). ELF sha256 `a09f18abdfec6e4fdaf10ed8b04a0383f84d6cfe68c2ed29c30157e36daa7e09`
(68,000 B). `xlt/tests/twomisc_engine_test` builds the fixture and compares the JIT and P2
outputs with `expected.txt`.

Output: 37 lines / 1,221 B, sha256
`2493e30df7f3b5fc3ed104d17821547ab35571d6ba18f2733c08d9cfc1042ab5`, identical on all four
engines: TCG (`-M virt,gic-version=3 -cpu cortex-a76 -semihosting`), `xlt run` (JIT),
`XLT_P2_AFTER_PC=0x40080000 xlt run` (P2), and `-M xlt -accel xlt` (QEMU accelerator).
(`-M xlt` needs `-serial file:<path>` because semihosting SYS_WRITE0 goes to the PL011 chardev.)

## Regression gates

| check | result |
| --- | --- |
| `make -C xlt test` | PASS, 12 test binaries; `decode_test` 913 checks (new `test_twomisc()` 23 checks) |
| P1 runner | PASS (parity, determinism, failure paths) |
| P2 runner | PASS: 259/19/419/316/26 B byte-identical |
| mmu16k | TCG and `-M xlt` 470 B sha `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` |
| AAVMF distro (60 s) | 78 B sha `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124) |
| vec3 | `a35465be…` (regression fixed) |
| vec4 / vec5 / LSE / fpmin | unchanged (`af9a3cd7…`, `286f409a…`, `64dae1a8…`, `a4b0b094…`) |

Binaries: `xlt/build/xlt` sha256
`72d25ac94625249bf5dd245bfdb2d811612938004489d346707ce7789a2ecc5a` (11,589,208 B);
QEMU `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64` sha256
`f6005f9603375f99fb6c64f079efe8a3c188ba13d3e3165f0a5a7d984e124892` (rebuilt in-tree with
`xlt/qemu/build-xlt.sh` after the JIT change).

## 7G run

Launched 15:15:07 with `/data2/xlt-work/t171/vars-7g.fd` (copy of the known-good
`t145/vars-t145-7g.fd`, sha256 `b5d61568e03128e06e2abaccec16f99be01caf835f1f78c6dc5f6a1d0ef468db`),
1,500 s timeout, the usual `-M xlt -accel xlt -m 7G -smp 1` recipe with the ESP and the payload
loader at `0xF0000000`; serial `/data3/xlt-logs/t171/serial-7g.log`, stderr
`/data3/xlt-logs/t171/err-7g.log`. The varstore copy is written by the guest during the run.

- Payload log completes byte-identically to the previous runs: serial 26,628 B sha256
  `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`.
- `jumping to f745d4a8` at 15:26:38 (11 m 31 s after launch; host was loaded, the t169 run took
  10 m 30 s).
- The kernel passed both previous stops: `cnt v0.8b` (kernel +0x302384) and the LSE site
  (kernel +0x2DFE34) are behind it.
- New stop at 15:32:41, 6 m 03 s after the jump: `xlt: unsupported P2 instruction d5087800 at
  fffffff007464cb8` — kernel +0x460CB8, word `0xd5087800` = `at s1e1r, x0` (Address Translate
  stage 1 EL1 read). This is a new decode class: `decode.cpp` only accepts TLBI/DC/IC SYS
  encodings, so `AT` (CRn=7, CRm=8, op1=0, op2=0) is marked unsupported. It needs a stage-1
  walker result exposed in `PAR_EL1` (the P2 engine already has the walker) before it can be
  no-oped or emulated; recorded as the next hard stop for a follow-up batch.

## Known gaps / next

- `faddp`/`fmaxp`/`fminp` (FP pairwise) remain undecoded.
- `at s1e1r`/`at s1e1w` (and the other AT variants) remain unsupported; the 7G kernel stops on
  `at s1e1r, x0` at +0x460CB8.
- The JIT alignment check is a host trap, not a guest abort; only the P2 interpreter and TCG
  deliver the architectural exception (documented in F1 above).
- Next kernel stop after the 7G run (see the report section above).
- Remaining ISA-audit gaps listed by t157/t163 (`pmull`, crypto, FP16 pairwise) are out of scope
  for this batch.
