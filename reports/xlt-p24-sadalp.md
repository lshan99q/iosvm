# xlt P2.4 — SADALP/UADALP pairwise add-and-accumulate long (t203)

## Conclusion

SADALP/UADALP (AdvSIMD two-register miscellaneous, accumulate form) are implemented
on both the JIT and the P2 interpreter. All twelve size/op combinations use the
architectural wrap semantics, and the fixture output is byte-identical across TCG,
xlt JIT, xlt P2 and `-M xlt`.

Two findings worth recording:

1. **ADALP does not saturate.** The task card asked for "saturating" SADALP/UADALP,
   but A64 has no SQADALP/UQADALP: the pair sum is sign/zero extended, added to the
   destination element, and the result is truncated. QEMU implements exactly this
   (`translate-a64.c:11790` uses `neon_addlp_*` then `gen_helper_neon_addl_u16/u32`,
   which wrap). The engine follows the architecture/TCG.
2. A latent JIT bug surfaced while debugging a verifier failure: the `BFM`
   (bitfield move) lowering built `or i32 %kept, i64 (zext %t)` for W forms — invalid
   IR, so any `bfm w…` instruction made `xlt run` fail verification. It now uses
   `or kept, t` with matching operand widths. The trigger was the region builder
   walking past the fixture's `hlt` into `.rodata` (the `hexdigits` string happens to
   decode as `bfm`-like words); the same bug would hit real `BFM`/`BFI`-with-destination
   code.

## Scope

| Form | Destination | Source | Encoding family |
|---|---|---|---|
| sadalp vD.8h, vN.16b | 8×h | 16×b | 0x4e206820 pattern |
| sadalp vD.4h, vN.8b | 4×h | 8×b | 0x0e206820 |
| sadalp vD.4s, vN.8h | 4×s | 8×h | 0x4e606820 |
| sadalp vD.2s, vN.4h | 2×s | 4×h | 0x0e606820 |
| sadalp vD.2d, vN.4s | 2×d | 4×s | 0x4ea06820 |
| sadalp vD.1d, vN.2s | 1×d | 2×s | 0x0ea06820 |
| uadalp … | same six | same | 0x6e206820 / 0x2e206820 / 0x6e606820 / 0x2e606820 / 0x6ea06820 / 0x2ea06820 |

Encoding: `0 Q U 0 1 1 1 0 size 1 ... opcode 00110 10 Rn Rd`; the source uses the
full-width arrangement (`.16b`, `.8h`, `.4s`) and the destination element is twice
as wide. Q=0 clears the upper 64 bits of the destination.

## Implementation

- `xlt/src/xlt_insn.h`: `Opcode::kVecAdalp`, `vec_op` 0 = SADALP, 1 = UADALP.
- `xlt/src/decode.cpp`: maps `ARM64_INS_SADALP`/`ARM64_INS_UADALP`; conversion branch
  derives `seb` from the source VAS, validates destination element = 2×source,
  sets `access_width = seb`, `access_count` = source lane count (8/16, 4/8, 2/4),
  and returns before the generic vector paths.
- `xlt/src/vec.cpp` / `vec.h`: `xlt_vec_adalp(op, seb, lanes, vn_lo, vn_hi,
  vd_lo, vd_hi, *dlo, *dhi)`: per destination lane, sums the pair (signed sext or
  unsigned), adds it into the old destination and truncates via `put_lane`; clears
  the upper half for 64-bit destinations.
- `xlt/src/lift.cpp`: `kVecAdalp` case (declFn `{i32,i32,i32,i64,i64,i64,i64,ptr,ptr}`),
  reads Vn and the old Vd, calls the helper, writes both halves.
- `xlt/src/p2.cpp`: mirror case on `regs->v`.
- `xlt/src/jit.cpp`: registers `xlt_vec_adalp`.
- Incidental fix: `xlt/src/lift.cpp` BFM branch now emits
  `res = CreateOr(kept, t)` (both operands carry the instruction width) instead of
  `CreateOr(kept, CreateZExt(t, i64))`; the W form previously produced verifier-fatal
  mixed-width IR.

## Fixture

`xlt/tests/fixtures/p2/sadalp/{start.S,link.ld,build.sh,expected.txt}` — 23 lines,
all twelve combinations, accumulate-into-nonzero, signed/unsigned wrap boundaries
(0x7fff+254, 0x8000−256, 0xffff+510, 64-bit max/min), destination/source overlap,
large byte/half pairs. TCG produced `expected.txt`.

- ELF: `xlt/build/fixtures/p2/sadalp.elf`, sha256
  `f4e353b04202ce2fa33a1a549628980bce25496fb5669acd4c4880c7318c72bb`
- expected output: 759 B, sha256
  `e733bc8b7c61363464ae09408e9b7aa97ff3549704aeb897a2515313067b7c50`

Regression coverage: `xlt/tests/sadalp_engine_test` (JIT + P2 digests) and
`test_adalp()` in `xlt/tests/decode_test.cpp` (five decode shapes).

## Verification

| Engine | Output sha256 |
|---|---|
| TCG (`-M virt,gic-version=3 -cpu cortex-a76 -semihosting`) | e733bc8b… |
| xlt JIT (`xlt run`) | e733bc8b… |
| xlt P2 (`XLT_P2_AFTER_PC=0x40080000 xlt run`) | e733bc8b… |
| QEMU `-M xlt -accel xlt -serial file:` | e733bc8b… |

- `make -C xlt test`: 24/24 binaries pass; decode_test 1,469 checks.
- Binaries: xlt `f0523de1a7eac142ade531e56b3030cbc339da71d2af40f214ac6a257afee752`
  (11,704,512 B); QEMU (in-tree `xlt/qemu/build-xlt.sh`)
  `487351130beed38e083fbeee2462e6e33edf81bb4bd6e95a4b45e8134766c2c4`.
- P1 runner: PASS. P2 runner: PASS (259/19/419/316/26 B).
- mmu16k: TCG and `-M xlt` both 470 B,
  sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
- AAVMF distro smoke (60 s): 78 B,
  sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`
  (rc 124 from timeout, unchanged).

## 7G run

Run of 2026-12-07 with the final binaries (xlt `f0523de1…`, QEMU `48735113…`),
2700 s timeout, fresh copy of the known-good t145 varstore
(`b5d61568…`, copied while no QEMU was writing), serial
`/data3/xlt-logs/t203/serial-7g.log`:

- payload prefix: 26,628 B, sha256 `cf8a777b…` (unchanged);
- `jumping to f745d4a8` at 05:52, Darwin 22.5.0 banner;
- **passed kernel +0x9A233C** (`uadalp v0.2d, v4.4s`): `mbinit` completed, the
  26 built-in hakios drivers loaded, dlil threads scheduled;
- stopped at `panic(cpu 0 caller 0xfffffff007af7224): Kernel data abort` at
  pc `0xfffffff0076f76c8` = `thread_func+0x18`, lr `thread_func+0x10`;
  ESR `0x96000047` (EC 0x25, WnR=1, DFSC 0x07 translation fault level 3),
  FAR `0xfffffff298764000`; serial 54,233 B sha256
  `a59ec5aac1bdb88190c3b0a2dfa7b811d7450f6a036e06774c43e4cf4a57acb3`,
  stderr empty.
- Note: after `Debugger message: panic` the panic/stackshot text contains binary
  garbage in the captured serial (the panic itself is decoded normally); this is
  under investigation separately and does not affect the SADALP stop determination.

Outcome: the UADALP blocker at kernel +0x9A233C is cleared; the next stop is a
kernel data abort in `thread_func` (dlil thread path) with a non-kernel-looking
FAR, to be triaged as the next ladder item.

## Known gaps

- No dedicated regression fixture for the incidental BFM fix; the `flags`/`sadalp`
  suites exercise the JIT verifier but not `bfm w…` semantics directly. Suggested
  for a later batch.
- FP16 ADALP does not exist; no `sqadalp` forms exist.
- The `-M xlt` engine uses the same libxlt JIT, so it inherits the JIT limitations
  documented elsewhere (no guest exception model).
