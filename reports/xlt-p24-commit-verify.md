# t155: independent verification of the t153 commits (FP, non-temporal pairs/bad PC, PC sampling)

Status: **PASS** for both commits (A `4bbae92`, B `172d195`), with two non-blocking notes
(sampling semantics at JIT translation time; FMINNM/FMAXNM still absent) and one environmental
workaround (B QEMU configure needs the dtc subproject fetch). No commit contains diagnostics,
unverified helpers, binaries or tokens.

All verification used `git archive` snapshots, never the shared worktree. Repository
`/home/lshan/iosvm&o`, branch `feat/xlt-translator`.

## Commits

| id | subject | author/committer | files |
|---|---|---|---|
| A `4bbae920da03cb69ec06f68c6bf8373ce593b182` | `feat(xlt): add scalar FP, SIMD moves, non-temporal pairs and bad-PC checks` | `lshan99q <lshan99q@users.noreply.github.com>` 2026-12-06 02:32:13 +0800 | 12, +1221/−4 |
| B `172d195a84ab8813d84955f57ef7763b159b4f02` | `feat(xlt): add guest PC sampling` | `lshan99q <lshan99q@users.noreply.github.com>` 2026-12-06 02:33:44 +0800 | 6, +330/−1 |

`git ls-remote origin refs/heads/feat/xlt-translator` = `172d195a84ab8813d84955f57ef7763b159b4f02`
(local HEAD). Push range `7b9e2d4..172d195`.

A changes `xlt/qemu/build-xlt.sh` (adds `fp.cpp` to the libxlt source list), `xlt/src/{decode,fp,libxlt,lift,p2}.cpp`,
`xlt/src/{fp.h,libxlt.h,p2.h,xlt_insn.h}`, `xlt/tests/decode_test.cpp`; it does **not** contain
`sampling.cpp`/`sampling.h` or any sampling hook. B is limited to `sampling.{h,cpp}`, the
`sampling_init`/`sampling_p2`/`sampling_jit` hooks in `libxlt.cpp`/`p2.cpp`, `build-xlt.sh` and
`reports/xlt-p24-kernel-sampling.md`; it does **not** modify the FP implementation bodies.
`git ls-tree -r <commit>` for both commits contains no `.o/.so/.a/.elf/.bin/.fd/.img/.qcow2`
files; the commit diffs contain no `ghp_/sk-/AKIA/PRIVATE KEY` patterns.

Snapshots (from `git archive`, no `.git`, no build dirs): A `/data2/xlt-work/t155/A` (637 files),
B `/data2/xlt-work/t155/B` (640 files).

## Build and tests (each snapshot, from scratch)

| | A | B |
|---|---|---|
| `make -C xlt clean && make -C xlt -j16` | rc 0, 13.03 s | rc 0 |
| `xlt/build/xlt` | 10,876,472 B sha256 `b9c817f9f3aece7c0cfadff723766d96aa8b7409104b709e25a1248b8afae288` | 10,876,472 B sha256 `76b3ad39228044d89d50e62a13b4b489a95762c61ac18419f34f8ee27a332960` |
| warnings | 159, all `/usr/lib/llvm-18` headers, **0 from xlt sources** | same |
| `make -C xlt test` | rc 0, 5/5: decode 727, exclusive 36, p2_idregs 66, p2_irq 79, vec_engine | rc 0, 5/5 same counts |

A's 41 extra decode checks vs `7b9e2d4` cover the new FMOV/conversions/arithmetic decode cases;
B differs from A only by the sampling hooks (decode count unchanged).

### QEMU accel builds

- A: `QEMU_WORK_DIR=/data2/xlt-work/t155/qemu-A bash xlt/qemu/build-xlt.sh` rc 0, 1971/1971,
  binary 112,476,896 B sha256 `98ff8e1867a03e9f5e95671413aa7081f7ea7e063e56213356042534b1790944`,
  `-M xlt` / `-accel xlt` present (`P2.4`), log `/data3/xlt-logs/t155/A-qemu-build.log`.
- B: from-scratch configure failed in meson: `ERROR: Git command failed:
  ['/usr/local/bin/git', 'fetch', '--depth', '1', 'origin', 'b6910bec…']` (dtc subproject fetch;
  network blocked in this environment), log `/data3/xlt-logs/t155/B-qemu-build.log`.
  Environmental workaround, not a commit defect: reuse A's configured patched tree and build dir
  (`qemu-B/`), rebuild `libxlt.a` from B's sources (decode, exclusive, fp, jit, libxlt, libxlt_c,
  lift, p2, sampling; 17,502,266 B), rewrite the 310 lib-path occurrences `…/t155/A/xlt/build/qemu`
  → `…/t155/B/xlt/build/qemu` in `build.ninja`, and relink:
  binary 112,518,488 B sha256 `ee1627c570a9869f8f81b759b34dc183b3aaaa081f490c44b58360f9b4170860`,
  `-M xlt`/`-accel xlt` present. B's engine is thus built entirely from B sources; only the QEMU
  host objects were shared with A (identical QEMU patch set).

## Functional checks

### A (FP / SIMD moves / non-temporal pairs / bad PC)

- FP oracle `xlt run /data2/xlt-work/t143/fp/fp_oracle.elf`: rc 0, stdout **176 lines / 5,387 B
  sha256 `3cac1e8607d4b49d6fc99a28aac5722d1ace45bd039fed75a5ce36ca7c73f476`**, byte-identical to
  the TCG reference `/data3/xlt-logs/t143/fp-run1.err`. Because the whole 176-line dump is
  identical, the per-instruction spot checks are automatically satisfied; samples:
  - FCVTZ saturation/NaN: `fcvtzs.w.s_1e10=0x7fffffff`, `fcvtzs.w.s_m1e10=0x80000000`,
    `fcvtzs.w.s_qnan=0x00000000`, `fcvtzu.w.s_m1p5=0`, `fcvtzs.x.d_qnan=0`.
  - FMIN/FMAX (vs TCG NaN propagation): `fmin.qnan_1=0x7ff8000000000000`,
    `fmin.snan_1=0x7ff8000000000001`, `fmin.p0_m0=0x8000000000000000`,
    `fmax.p0_m0=0x0000000000000000`.
  - FZ: `fz1.fpcr=0x0000000001080000`; denormals flush to 0 (`fz1.fadd.den_d_0=0`,
    `fz1.fmul.norm_d_half=0`).
  - DN: `dn1.fadd.snan_1=0x7ff8000000000000`, `dn1.fadd.s_snan_1=0x7fc00000`,
    `dn1.fdiv.0_0=0x7ff8000000000000`.
  - RMode: `rmode.fcvt.s.d.half_pos` 0x3f800000 (RN) vs 0x3f800001 (RP):
    `rmode.fpcr=0x0000000000400000`, `rmode.fcvt.s.d.half_pos=0x3f800001`.
  - FPSR sticky: `fpsr.after_fcvtzs_nan=0x1`, `fpsr.after_fcvt_denorm=0x18`,
    `fpsr.final=0x0` after clear.
  - Known gap (not claimed by A): `FMINNM/FMAXNM` are still not decoded (grep of A sources finds no
    `fminnm/fmaxnm`); `FRINTN/P/M/Z/A/X` are implemented and match TCG.
- Non-temporal pair + bad-PC fixture `/data2/xlt-work/t155/fix/stnp.elf` (ELF sha256
  `ec63c2dd69b6b060df53139ed27d63bf533f9b8c32d6518d530f04a9b30780b4`): A prints
  `stnp-ldnp-pair-ok` then `xlt: bad PC 0x0000000080000000` (rc 1, `/data2/xlt-work/t155/fix/xlt-stnp.err`);
  pristine TCG prints `stnp-ldnp-pair-ok` then the guest `fault` (rc 1) — both stop at the
  intentional branch to an unmapped PC, with A converting it to a clean bad-PC diagnostic.
- `mmu16k` fixture: `xlt run` stdout sha256 `3e5b9b54…` (stats on stderr), cmp identical to TCG.
- P2 parity PASS (259/19/419/316/26 B), P1 parity PASS (`/data3/xlt-logs/t155/A-p2.log`, `A-p1.log`).
- Distro (AAVMF pflash + ESP, `-M xlt -accel xlt`, 60 s): 78 B sha256
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`, rc 124 — pre-existing.

### B (sampling, default off)

- Default-off behaviour equals A: FP oracle sha `3cac1e86…` (176 lines, 5,387 B); mmu16k stdout
  sha `3e5b9b54…`; P2 parity PASS 259/19/419/316/26; P1 PASS; distro 78 B sha
  `b143e9d5…` (rc 124). No `XLTHB`/`XLTPC…` line appears on stderr without the env vars
  (checked on the FP oracle and bench runs); only the usual `xlt: wall=…` stats line.
- `XLT_HB=5` (EDK2 M0 2G boot, `-M xlt -accel xlt`, `timeout 22`): 3 heartbeats + exit dump:
  ```
  XLTHB t=5.000 pc=000000000000f510 insns=4303771 kind=p2
  XLTHB t=10.000 pc=0000000047ff0450 insns=8647432 kind=p2
  XLTHB t=15.000 pc=0000000047ff0b94 insns=12921339 kind=p2
  XLTPCDUMP t=21.840 total=18792157 samples=0 …
  ```
  (`/data3/xlt-logs/t155/B-hb-boot.err`; the dump also appears at SIGTERM because the atexit
  handler runs).
- `XLT_PC_SAMPLE=100000` (same boot, 25 s): `XLTPCDUMP t=24.924 total=16086230 samples=160` with
  20 `XLTPCHOT` lines (top `pc=000000000000f490 count=5`; `/data3/xlt-logs/t155/B-sample-boot.err`).
  Samples and hotspot histogram are produced as specified.
- Bench ELF `XLT_PC_SAMPLE=100`: `XLTPCDUMP t=1.090 total=509 samples=5`, 5 `XLTPCHOT` entries;
  guest data lines unchanged in value (only the per-run `cycles=` counters differ by design).
- `XLT_PC_SAMPLE` semantics note (non-blocking): the JIT path calls `sampling_jit(pc, insns)` when a
  block is **translated**, so its `total` is translated instructions (509 for the bench image), not
  executed instructions; the P2 path calls `sampling_p2` per executed instruction, so kernel
  sampling fills the ring/histogram. This matches B's report text ("JIT calls sampling_jit per block
  with the block's translated instruction count") and does not affect enabled/disabled correctness.
- Parity unaffected: with sampling env unset, B's P1/P2 runs pass at the same byte sizes; sampling
  is guarded by one `sampling_enabled` bool when off.

## Gates

- `python3 tools/provenance-check.py --root .` → `provenance-check: clean (646 tracked files)`.
- `python3 tools/check-links.py` → 57 problems over 415 refs (main baseline; unchanged).
- No binaries, no private tokens in either commit or snapshot source.

## Non-blocking notes / out-of-scope observation

1. B QEMU configure requires the `dtc` subproject `git fetch`; blocked here (network). Worked around
   by relinking the identical QEMU patch set with B's `libxlt.a`. A clean `build-xlt.sh` on a
   network-enabled host should reproduce B's QEMU; the engine-level B checks above are unaffected.
2. FMINNM/FMAXNM remain unimplemented after A (the commit subject/report do not claim them).
3. Out-of-scope observation (pre-existing in `7b9e2d4` too, not introduced by A/B): a JIT-path
   program that builds a >32-bit counter with `movz/movk` and loops with `subs`/`b.ne` exits after
   one iteration under `XLT_OPT>=1` while the interpreter (`XLT_OPT=0`) loops correctly. The A/B
   STNP fixture and the bench loops are unaffected; not counted as a commit blocker.

## Artifacts

- `/data3/xlt-logs/t155/`: `A-fp.out`, `A-mmu16k-{tcg,xlt}.log`, `A-p1.log`, `A-p2.log`,
  `A-qemu-build.log`, `A-distro.log`, `A-test.log`, `B-fp.out`, `B-mmu16k.out`, `B-p1.log`,
  `B-p2.log`, `B-hb-boot.{log,err}`, `B-sample-boot.{log,err}`, `B-bench{,-s}.{out,err}`,
  `B-distro.log`, `B-qemu-{build,relink,relink2}.log`, `B-test.log`.
- `/data2/xlt-work/t155/fix/`: STNP/bad-PC fixture + TCG/xlt output.
- Scratch snapshots `/data2/xlt-work/t155/{A,B}`, QEMU trees `…/qemu-A`, `…/qemu-B`.
