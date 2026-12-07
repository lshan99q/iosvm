# xlt P2.4: independent verification of SADALP/UADALP (t209)

Status: **PASS** for the SADALP/UADALP implementation and for the kernel-tail
UADALP oracle. Two non-blocking engine gaps outside the SADALP/UADALP class
were found by the independent harness and are reported for follow-up (F1, F2).

Verified commit (t208 head): `a254a1e3642300009c4155389d3d93e256285b04`
`feat(xlt): add P2.5 device bring-up`, remote `feat/xlt-translator` matched.
The t208 series:

| sha | subject | files |
|---|---|---|
| `c0d7104` | fix(xlt): make JIT bitfield moves well-typed | 10 (+365/−3) |
| `79d7981` | feat(xlt): implement SADALP/UADALP pairwise accumulate | 13 (+404) |
| `d5bd8e8` | fix(xlt): invalidate lazy NZCV after MSR NZCV | 8 (+358) |
| `a254a1e` | feat(xlt): add P2.5 device bring-up | 3 (+89/−22) |

All four are authored/committed by `lshan99q <lshan99q@users.noreply.github.com>`.

## 1. Clean snapshot and build

- Snapshot: `git archive a254a1e | tar -x -C /data2/xlt-work/t209/verify`
  (793 files, no worktree content).
- `make -C xlt clean && make -C xlt -j16`: exit 0 in 17.13 s.
  `xlt/build/xlt` 11,718,208 B,
  sha256 `34cc2eb886f2e36c8a79cc31dc107331173e7c21fecfa62edc932ff206552d11`.
- Warnings: 159, all from `/usr/lib/llvm-18` headers; **0 from xlt sources**.
- `make -C xlt test`: **26/26 test binaries pass** (includes
  `sadalp_engine_test`, `bfm_engine_test`, `msrnzcv_engine_test`).
- `libxlt.a` rebuilt from the snapshot sources (decode/exclusive/fp/vec/jit/
  libxlt/libxlt_c/lift/p2/sampling):
  19,257,578 B, sha256 `7a8b1a18df2c26163a07bc037741f5dc403360d9cafd3dd2148d3c7302999f68`.
- QEMU `-M xlt` relinked against that archive (t205 patch tree used as the
  ninja template, library path replaced):
  113,347,808 B, sha256
  `c9d54682daac6347568037e323c8e868d4651f8bed81a171a4f64071d61a73e2`.
  The relink path is a build convenience; the engine bytes come from the
  snapshot archive. Fixture execution via `xlt run` and `XLT_P2_AFTER_PC` is
  independent of this QEMU.

Engines used below:

- TCG: pristine QEMU 8.2.2 `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`,
  `-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg -m 256M`.
- JIT: snapshot `xlt/build/xlt run <elf>`.
- P2: snapshot `xlt/build/xlt run <elf>` with `XLT_P2_AFTER_PC=0x40080000`.
- `-M xlt`: relinked QEMU, `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 256M`.

## 2. Committed SADALP/UADALP fixture — four engines identical

`xlt/tests/fixtures/p2/sadalp/` (built with `bash build.sh`):
ELF `f4e353b04202ce2fa33a1a549628980bce25496fb5669acd4c4880c7318c72bb`
(68,072 B). Output is 23 lines / 759 B.

| engine | output sha256 |
|---|---|
| TCG | `e733bc8b7c61363464ae09408e9b7aa97ff3549704aeb897a2515313067b7c50` |
| JIT (`xlt run`) | same |
| P2 (`XLT_P2_AFTER_PC`) | same |
| `-M xlt -accel xlt` | same |

Also byte-identical to the committed `expected.txt`
(`e733bc8b…`), so the four-engine hash claim is reproduced.
`-M xlt` needs a non-null serial backend (`-serial file:...` / `-serial stdio`);
with `-serial null` the semihosting writes are discarded (test-setup note, not
an engine failure).

Coverage in the fixture (14 cases, `start.S` comments 1–14): SADALP/UADALP
`.8h <- .16b`, `.4h <- .8b` (Q=0), `.4s <- .8h`, `.2d <- .4s`, Q=0 narrower
destinations, non-zero accumulator, signed saturation at INT16_MAX/MIN,
unsigned saturation at UINT16_MAX, negative accumulate, 64-bit saturation,
destination == source overlap, and large pairs near UINT8/UINT16 max.

## 3. Kernel-tail oracle (`/data2/xlt-work/t206/UADALP-ORACLE.md`, sha `81e6e42f…`)

The kernel `_copy_in_cksum` tail at VA `0xFFFFFFF0079A633C` (kernel +0x9A233C)
uses `uadalp v0.2d, v4.4s` per iteration. The oracle captured on TCG records the
input constants and the complete intermediate state. A replay fixture with the
same constants (`/data2/xlt-work/t209/sem/uadalp_tail2.elf`, sha256
`9298cc91f099e67ac0d984b635b93a4c9854ecb081de7c12a02b3f23dd6f22cb`) executes:

```
uadalp v0.2d,v4.4s ; uadalp v1.2d,v5.4s ; uadalp v2.2d,v6.4s ; uadalp v3.2d,v7.4s
add v0.2d,v0.2d,v1.2d ; add v2.2d,v2.2d,v3.2d
addp d0,v0.2d ; addp d2,v2.2d ; add v0.2d,v0.2d,v2.2d ; fmov x7,d0
```

Inputs (as captured): v4 `1f8b08084ce59a4f…`, v5 `c4300c45f79cc207…`,
v6 `a5dbba493469dc71…`, v7 `8293b408d8c5b1fd…`, v0–v3 = 0, x7 = 0.

| step | expected (TCG) |
|---|---|
| v0 | lo `0x57a3706b` hi `0x4ea0945d` |
| v1 | lo `0x4ccecdbb` hi `0x13856f5fa` |
| v2 | lo `0xbb9744d9` hi `0xd90019fd` |
| v3 | lo `0x10666595a` hi `0xec1d1341` |
| v0+v1 | lo `0xa4723e26` hi `0x186f78a57` |
| v2+v3 | lo `0x1c1fd9e33` hi `0x1c51d2d3e` |
| addp d0 | `0x22b69c87d` |
| addp d2 | `0x3871acb71` |
| final x7 (`fmov x7,d0`) | **`0x5b28493ee`** |

All four engines produce byte-identical output,
sha256 `59f3807f3d6347886ffffd3252b86008aca03cd8e5bb88b038565a3acd10abf0`
(TCG `sem/tail2-tcg.log`, JIT `sem/tail2-jit.log`, P2 `sem/tail2-p2.log`,
`-M xlt` `sem/tail2-xltq.log`). This is the requested per-instruction check;
an earlier replay variant used the wrong destination form (`add d0,d0,d2`)
and is the source of F2 below, not an ADALP discrepancy.

## 4. Non-saturating semantics and size combinations

- `sadalp_sat`: accumulator `0x7fffffffffffffff` + pair `0xfffffffe` →
  `0x80000000fffffffd` — **wraps**, does not saturate. Same on all engines.
- `uadalp_wrap`: `0xffff…ff` + `0x1fffffffe` → `0x1fffffffd`; `uadalp_x3` →
  `0x5fffffffa`; all engines identical (independent fixture
  `/data2/xlt-work/t210/sem/sadalp.elf`, ELF sha
  `d4d5c6c570e7a0b3ee61368721834cbc30257aa7cecc73ba60c6d1898e4c2689`).
- Both destination widths (`.8h <- .16b`, `.4s <- .8h`) and both signedness
  forms are covered by the committed fixture and are four-engine identical.

Independent-fixture note: 5 of its 7 lines are byte-identical to TCG on all
xlt engines; the two lines that print a high 64-bit lane through
`fmov xN, vN.d[1]` differ because of F1 (not an ADALP value error — the low
lane and all subsequent values match).

## 5. Findings for follow-up (outside the SADALP/UADALP verdict)

**F1 (medium, JIT silent lane-0 write):** `fmov v0.d[1], x0` (valid
INS-alias encoding `0x9eaf0000`) is not implemented. P2 reports
`xlt: unsupported P2 instruction 9eaf0000 at 40081404`; the JIT instead
executes it as a full `fmov d0, x0`, clobbering lane 0 and leaving lane 1
unchanged. Minimal repro `/data2/xlt-work/t209/sem/fmov_d1.elf`
(sha `6185aad380b82f16e27535420697717b164f842af5e2b477b9d92e33f3e3a5f3`):

```
TCG: lo=0x1234 hi=0x5678
JIT: lo=0x5678 hi=0x5678     (-M xlt identical to JIT)
P2 : unsupported (host trap)
```

The JIT must not silently execute an unsupported encoding; please route it to
the bad-PC/unsupported path or implement the indexed FMOV/INS form.

**F2 (low, JIT silent no-op on an unsupported vector form):** `add d0, d0, d2`
(valid encoding `0x5ee28400`, 64-bit vector ADD) is unsupported: P2 traps
`unsupported P2 instruction 5ee28400`, while the JIT leaves `d0` unchanged and
continues. The kernel tail uses the Q-size `add v0.2d`, which is implemented and
verified above, so this is not on the ADALP path; it is reported because a
silent no-op on any unsupported encoding is unsafe. Repro:
`/data2/xlt-work/t209/sem/uadalp_tail.elf` (first variant, x7=`0x22b69c87d`).

Neither finding changes the SADALP/UADALP PASS verdict; both are recommended for
a separate focused fix.

## 6. Regressions

| item | result |
|---|---|
| `make -C xlt test` | 26/26 binaries pass |
| `xlt/qemu/p1/run.sh` (relinked QEMU) | PASS, 7 `ok:` lines |
| `xlt/qemu/p2/run.sh` (TCG vs relinked `-M xlt`) | PASS, 259/19/419/316/26 B |
| mmu16k fixture | TCG / JIT / `-M xlt` all `3e5b9b54…` (470 B), ELF `67c4cbec…` |
| AAVMF distro, 60 s | 78 B, sha `b143e9d5…`, rc 124 (unchanged baseline) |

Gates: `tools/provenance-check.py --root .` → clean (795 tracked files);
`tools/check-links.py` → 57 problems over 426 references (pre-existing main
baseline, unchanged).

## 7. Artifacts

- Snapshot/build: `/data2/xlt-work/t209/verify`, `/data3/xlt-logs/t209/{build,test,p1,p2,provenance,check-links}.log`.
- Committed fixture: `/data2/xlt-work/t209/{sadalp.elf, tcg-sadalp.err, jit-sadalp.out, p2-sadalp.out, xltq-sadalp2.log}`.
- Tail oracle: `/data2/xlt-work/t209/sem/{uadalp_tail2.elf, tail2-tcg.log, tail2-jit.log, tail2-p2.log, tail2-xltq.log}`, sources `tail.c`, `start.S`, `link.ld`, `flags_common.h`, `build.sh`.
- Independent wrap fixture: `/data2/xlt-work/t210/sem/{sadalp.elf, tcg.log}`.
- F1/F2 repros: `/data2/xlt-work/t209/sem/{fmov_d1.elf, fmov-tcg.log, fmov-p2.err, uadalp_tail.elf}`.
- Engine: `xlt/build/xlt` sha `34cc2eb8…`; `libxlt.a` sha `7a8b1a18…`; relinked `-M xlt` QEMU sha `c9d54682…`.
