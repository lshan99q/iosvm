# xlt P2.4 scalar-FP tier 1 — independent verification

Date: 2026-12-05
Verifier: exp (iOSVM verification lane)
Verified object: **uncommitted worktree snapshot** of code's t144 scalar-FP implementation
(no t144 commit existed at verification time; task t144 is still `[claimed]`).
Base commit: `7b9e2d4` (HEAD), snapshot HEAD unchanged.

## Verdict

**FAIL** — the FP tier-1 core builds, but the TCG oracle does not match, and the
QEMU `-M xlt` path does not even build from the snapshot due to a missing source
list entry. Details and blockers below.

## Snapshot under test

Because t144 is uncommitted, a frozen copy of the shared worktree was used
(`rsync -a --exclude=.git --exclude=.agent-teams --exclude=xlt/build`), never the
live worktree:

- path: `/data2/xlt-work/t145/verify`
- snapshot_at: `2026-12-05T12:19:48Z`
- HEAD: `7b9e2d408249808254a6814f6908f189d59aa122`
- tracked diff sha256 (`git diff | sha256sum`): `f8675587ab599cfcc5a1e368e201d4e52a8ca4f31a96fc0e88cd219349f7001b`
- new files: `xlt/src/fp.cpp` sha256 `5645dd1b4b0e14c142521bfba005678332add7927a5300fb64ad4f4d209abde6`
  (4,760 B, mode 0600), `xlt/src/fp.h` sha256 `4d9645ecf8392a42efa1df44f85e59a0835b77a27a4e2f49365602cd66bf2244`
- changed: `xlt/src/{decode.cpp,jit.cpp,libxlt.cpp,libxlt.h,lift.cpp,p2.cpp,p2.h,xlt_insn.h}`,
  `xlt/tests/decode_test.cpp`
- snapshot manifest: `/data3/xlt-logs/t145/snapshot.txt`

## 1. Build and unit tests — PASS (engine CLI)

```
make -C xlt clean && make -C xlt -j16
```

- rc 0, 13.2 s
- binary `xlt/build/xlt` 10,794,144 B, sha256
  `50f8e14e87823b86a3276c92ca90132abf869cb695add31e658a0703d594ff2d`
- 159 warnings, **all from `/usr/lib/llvm-18` headers**, 0 from xlt sources
- `make -C xlt test` rc 0, 5/5 binaries:
  decode **695** checks (was 654; +41 FP), exclusive 36, p2_idregs 66,
  p2_irq 79, vector_engine_test smoke
- log: `/data3/xlt-logs/t145/xlt-build.log`, `xlt-test.log`

## 2. TCG oracle comparison — FAIL

Fixture: `/data2/xlt-work/t143/fp/fp_oracle.elf`, 79,064 B, sha256
`2ff7e0ef0c601f6cf9a63edc84d9e526f39577e22b0a4a47f602335405bd1258`.
TCG reference: 176 lines / 5,387 B on stderr, sha256
`3cac1e8607d4b49d6fc99a28aac5722d1ace45bd039fed75a5ce36ca7c73f476`
(2/2 identical).

`xlt run /data2/xlt-work/t143/fp/fp_oracle.elf`:

- rc 71, stops at `0x0000000040081c0c` = `fmin d0,d0,d1` (`xlt: unsupported instruction`)
- 92 lines / 2,661 B before the stop
- all output goes to stdout; every line before the stop is identical to TCG
  **except the 7 mismatches below**

| test | TCG | xlt | cause |
|---|---|---|---|
| `fcvtzs.w.s_qnan` | `0x00000000` | `0x80000000` | NaN→int uses INT_MIN |
| `fcvtzs.x.d_qnan` | `0x0000000000000000` | `0x8000000000000000` | NaN→int uses INT_MIN |
| `fadd.inf_minf` | `0x7ff8000000000000` | `0xfff8000000000000` | host default NaN sign leaks |
| `fsub.inf_inf` | `0x7ff8000000000000` | `0xfff8000000000000` | same |
| `fmul.inf_0` | `0x7ff8000000000000` | `0xfff8000000000000` | same |
| `fdiv.0_0` | `0x7ff8000000000000` | `0xfff8000000000000` | same |
| `fsqrt.m1` | `0x7ff8000000000000` | `0xfff8000000000000` | same |

The full-fixture hash `3cac1e86…` is therefore **not** produced (task criterion 1
FAIL). Within the implemented subset the 7 rows above are still wrong.

### 2b. Declared-subset check (fcvtzs ±0 etc.)

Reordered subset oracle (env groups first, `fmin/frint` last):
`/data2/xlt-work/t145/subset/oracle_subset.elf` sha256
`fec7ab9546ad48120ca89df206bca84b0706f3246252bbf83c3d9ad2e557f1a0`; TCG 2/2
identical, 176 lines/5,387 B sha256
`e1c926588841a91ecac3c15ee5c63aaa85d20b19810f6bc5a7080e6071a4eb68`.
xlt output 118 lines/3,511 B, stops at `0x40081f54` (`frintx`); rows match except
the same NaN-sign/NaN→int rows plus the env rows in §3.

## 3. FPCR/FPSR semantics — FAIL

Subset oracle with `t_fpsr` before the env groups
(`/data2/xlt-work/t145/subset/oracle_subset2.elf` sha256
`58818255649b5557f067d56e21c23b700ba8e8cd557cb82ad74b4e64943ae526`; TCG 180 lines /
5,518 B sha256 `5a1d8c01217bbb303c256b6dd74986d05369c7783693e6476c956bce1b788b55`):

| test | TCG | xlt |
|---|---|---|
| `fpsr.after_fcvtzs_nan` | `0x0000000000000001` (IOC) | `0x0000000000000000` |
| `fpsr.after_fcvt_denorm` | `0x0000000000000018` (IXC|UFC) | `0x0000000000000000` |
| `fz1.fadd.den_d_0` | `0` | `0x1` (not flushed) |
| `fz1.fmul.norm_d_half` | `0` | `0x0008000000000000` |
| `dn1.fadd.snan_1` | `0x7ff8000000000000` | `0x7ff8000000000001` |
| `dn1.fadd.s_snan_1` | `0x7fc00000` | `0x7fc00001` |
| `dn1.fdiv.0_0` | `0x7ff8000000000000` | `0xfff8000000000000` |
| `rmode.fpcr=0x400000` (`fcvt.s.d.half_pos`) | `0x3f800001` | `0x3f800000` |
| `rmode.fcvt.s.d.half_neg` | `0xbf800001` | `0xbf800000` |

FPCR read/write itself works (`fz1.fpcr=0x1080000`, `dn1.fpcr=0x2000000`
identical), so this is helper semantics, not the sysreg path.

## 4. Unimplemented tier-2/3 ops (oracle coverage)

`fmin`, `fmax`, `fminnm`, `fmaxnm`, `frinta/n/p/m/z/x` are not implemented
(unsupported-instruction stops). TCG values for reference:

- `fmin.qnan_1=0x7ff8000000000000` (NaN propagates), `fmin.snan_1=0x7ff8000000000001`
- `fmin.p0_m0=0x8000000000000000` (-0), `fmax.p0_m0=0x0000000000000000` (+0)
- `fminnm.qnan_1=0x3ff0000000000000` (1.0; NaN ignored), `fmaxnm.p0_m0=0x0000000000000000`
- `frinta.2p5=0x4008000000000000`; `frintn.2p5=0x4000000000000000`;
  `frintp.2p5=0x4008000000000000`; `frintm/z/x.2p5=0x4000000000000000`
- FMIN vs FMINNM difference is exactly the NaN path above; xlt has neither.

## 5. Regression checks — PASS (except QEMU build, §6)

- P2 parity PASS: 259 / 19 / 419 / 316 / 26 B identical.
- P1 parity PASS: 3 fixtures twice + 4 failure paths.
- mmu16k: ELF sha256
  `67c4cbec6e0bd8e0ff794503dcb805de5bea7d79f7e6bde17e0d39dd9fe2d453`,
  TCG and `xlt run` both 470 B sha256
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`,
  byte-identical (`cmp` clean).
- distro 60 s: rc 124, serial **78 B** sha256
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`
  — identical to t129/t132, pre-existing, not a regression.

## 6. BLOCKER B1 — `-M xlt` build fails (missing fp.cpp in build-xlt.sh)

With the in-tree `xlt/qemu/build-xlt.sh`:

```
/usr/bin/ld: .../xlt/src/jit.cpp:123: undefined reference to `xlt_fp_fmov_imm'
collect2: error: ld returned 1 exit status
```

Root cause: `xlt/qemu/build-xlt.sh:53` hard-codes the libxlt source list:

```
for srcfile in decode.cpp exclusive.cpp jit.cpp libxlt.cpp libxlt_c.cpp lift.cpp p2.cpp; do
```

`fp.cpp` is missing, while `jit.cpp`/`lift.cpp`/`p2.cpp` reference the new
`xlt_fp_*` helpers. The in-tree Makefile works because it uses
`$(wildcard src/*.cpp)`.

Verification-only workaround (not committed): add `fp.cpp` to that list and rebuild
→ QEMU 112,410,272 B builds clean; with that binary P1/P2/mm16k/distro all pass
(§5). A committed t144 must include this build-script change.

## 7. Blockers / findings

| id | severity | finding | fix |
|---|---|---|---|
| B1 | blocker | `xlt/qemu/build-xlt.sh:53` omits `fp.cpp` → `-M xlt` link failure (`xlt_fp_fmov_imm`) | add `fp.cpp` to the source list; rebuild QEMU in CI |
| B2 | high | `xlt/src/fp.cpp:120-137` NaN→int returns INT_MIN; TCG/ARM return 0 | NaN path returns 0 (`fcvtzs`/`fcvtzu`) |
| B3 | high | generated default NaNs keep x86 sign (`0xfff8…`) for invalid add/sub/mul/div/sqrt; TCG `0x7ff8…` | canonicalize generated NaNs before write-back in `xlt_fp_binary`/`xlt_fp_unary` (`fp.cpp:54-71`, `73-86`) |
| B4 | high | FPCR.FZ ignored (denormal inputs/results not flushed; `fz1.*` equals `fz0.*`) | apply FZ flush in unary/binary/convert helpers |
| B5 | high | FPCR.DN ignored (sNaN inputs yield payload NaNs instead of default NaN) | emit default quiet NaN when DN=1 |
| B6 | high | FPCR.RMode ignored for FCVT (RP/RM cases produce RN) | use current RMode in `xlt_fp_*` conversions (or helper round mode) |
| B7 | high | FPSR not updated (IOC/IXC/UFC), always 0 | set FPSR in helpers |
| B8 | medium | fmin/fmax/fminnm/fmaxnm/frint* unimplemented (oracle stops at `fmin` / `frintx`) | tier 2/3 scope; list them as not covered |
| B9 | low | task path `reports/xlt-p24-fp-verify.md` collides with the tracked t89 report; this report is written to `reports/xlt-p24-fp-tier1-verify.md` | confirm final report name |

## 8. 7G DEBUG+ESP+payload

Command: `/data3/xlt-logs/t145/command-7g-xlt.txt` (rebuilt QEMU 112,410,272 B,
`-M xlt -accel xlt`, 7G, DEBUG 64M pflash, fresh vars, vvfat ESP, payload at
0xF0000000, 1800 s timeout; host load at start `1.20 1.83 2.30`).

Result (finished): rc 70, wall **803 s**, host load at start `1.20 1.83 2.30`,
at end `2.95 2.51 2.43` (effectively solo).

- serial **26,628 B**, sha256
  `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`
  — identical to the t132/t142 7G reference (**no 7G regression**).
- `== XNULOADER v3 ==` at line 217, `jumping to f745d4a8` at line 246,
  82 `Loading driver` lines; no Darwin output.
- Post-jump: engine **passed** `fmov d0,xzr` at VA `0xFFFFFFF00744F884`
  (kernel offset +0x4F884) and now stops at:

  ```
  xlt: unsupported P2 instruction 6e180440 at fffffff00744f8c0
  ```

  i.e. VA `0xFFFFFFF00744F8C0` (PA `0xF744F8C0`, kernel offset **+0x4F8C0**,
  0x3C bytes after the fmov). `6e180440` = `mov v0.d[1], v2.d[0]`
  (SIMD element insert, `llvm-objdump`: `mov v0.d[1], v2.d[0]`) — a SIMD
  element op, not scalar FP. So FP tier 1 did move the kernel past the old
  `fmov` stop; the next engine gap is SIMD element moves/INS, not FP tier 1.
- raw: `/data3/xlt-logs/t145/serial-7g-xlt.log`, `7g-xlt.stderr`,
  `7g-xlt.rc`, `command-7g-xlt.txt`.

## Artifacts

- `/data3/xlt-logs/t145/`: `snapshot.txt`, `xlt-build.log`, `xlt-test.log`,
  `fp-xlt.out`, `fp-xlt.err`, `subset-tcg*.err`, `subset-xlt.out`,
  `sub2-tcg*.err`, `sub2-xlt.out`, `p2-parity.log`, `p1-parity.log`,
  `mmu-build.log`, `mmu-tcg.out`, `mmu-xlt.out`, `serial-distro.log`,
  `serial-7g-xlt.log`, `command-7g-xlt.txt`
- `/data2/xlt-work/t145/`: `verify/` snapshot, `subset/` oracle variants,
  `probe/` (abandoned probe), `vars-t145-7g.fd`, `vars-distro.fd`

## Limits / honesty

- t144 is uncommitted; this verifies the snapshot, not a commit. A later t144
  commit may differ.
- The reordered subset oracles are exp-built copies of the tier-1 fixture
  (`oracle_subset*.c`), not part of the t144 change; they only reorder/append
  test groups to reach instructions that the original fixture hits after the
  unimplemented `fmin`/`frintx`.
- The custom ELF probe (`probe/fp_env_probe.c`) was abandoned: at `-O2` clang
  truncated `main` (fell into `fault_handler_c`), at `-O0/-O1` it hung; the
  subset oracle gives the same evidence without that failure mode.
- Full-oracle comparison is against TCG 8.2.2 `-cpu cortex-a76`; "TCG 实测为准"
  for all architecture-deviation rows (NaN/sNaN handling, FZ, DN, RMode).
