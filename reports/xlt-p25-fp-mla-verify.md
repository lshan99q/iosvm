# t224 verification: SIMD scalar add/sub, lane FMOV, MLA/MLS and SADALP/UADALP

Status: **PASS**. Independent clean-snapshot verification of commit
`571c6a2ddac9c147f70c9a24ddc724a47929a056`; all four engines agree on the new
fixtures and on an independently modelled oracle, and every regression gate is
green.

## Commit under test

- `571c6a2ddac9c147f70c9a24ddc724a47929a056` — `fix(xlt): handle SIMD scalar
  add/sub and lane FMOV`. Author/committer `lshan99q`; 9 files, +327/-5:
  `xlt/src/decode.cpp`, `xlt/src/lift.cpp`, `xlt/src/p2.cpp`,
  `xlt/tests/decode_test.cpp`, `xlt/tests/fpscalar2_engine_test`, and the new
  `xlt/tests/fixtures/p2/fpscalar2/{build.sh,expected.txt,link.ld,start.S}`.
- `git ls-remote` matched the local commit; nothing from the uncommitted t223
  worktree was used (clean `git archive` snapshot, 809 files).

## Build identity

| item | value |
|---|---|
| snapshot | `/data2/xlt-work/t224/verify` from `git archive 571c6a2` (809 files) |
| xlt build | `make -C xlt -j16`: 16.23 s, 159 warnings all from LLVM headers, 0 from xlt sources |
| `xlt/build/xlt` | 11,721,760 B sha256 `66b760ae54ed84e9a5fdd18bd5505d185579f052a4e1709357f6d2c3429ccaca` |
| `xlt/build/obj/libxlt.o` | sha256 `73f4a90bdfc9ddc3e83e8e043f86e7edd2d9abe6b0d66bf32e6d2d1e48d42198` |
| `xlt/build/obj/libxlt_c.o` | sha256 `018055daaf0143782ffd166447bd8492ccb6431a90541e249df6b986a86427c2` |
| `make -C xlt test` | 28/28 test binaries pass |
| QEMU | from-scratch build from pristine 8.2.2 tarball (sha256 `847346c1…`) + repo patches; dtc/keycodemapdb vendored into `subprojects/`; `/data2/xlt-work/t224/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64` 113,359,688 B sha256 `30c6d199bec1d0c8321bc673ab888b71c92f4e2ca7091db0e5426e87bf315715`; 1971/1971 targets |

Engine selection used throughout: TCG = `-M virt -accel tcg`; JIT = `xlt run`;
P2 = `XLT_P2_AFTER_PC=0x40080000 xlt run`; `-M xlt` = QEMU + `xlt` accelerator
with `-serial stdio` (semihosting output is not visible on the `-M xlt` console
without it).

## Independent oracle (new fixture, not code2's expected file)

`/data2/xlt-work/t224/indep/{start.S,link.ld,build.sh,model.py,expected.txt,indep.elf}`
(ELF 67,496 B sha256 `aa41895bd4f38201b81391e89b982885a5e533e30d5570d8bc83432e54c6035a`;
model sha256 `72496c5e3807d6b2b644e58ac0a9655f15f4b070a1253b79ab8a8c0287ee8aab`;
expected sha256 `9d3d44623e0253e58fbe198b7da22f3abac6a571ceaf8d57b9f8c522dceb077d`).
`model.py` derives every line from the Arm semantics (64-bit mod arithmetic,
sign/zero extension, lane positions); no in-tree `expected.txt` was consulted.

Encodings exercised (verified with `llvm-objdump-18 -d`):

| # | check | encoding |
|---|---|---|
| 1 | `fmov v0.d[1], x0` keeps d0, writes only the upper lane | `9eaf0000` |
| 2 | `add d0, d0, d2` integer add mod 2^64, upper 64 bits zeroed | `5ee28400` |
| 3 | `sub d0, d0, d2` integer subtract, upper 64 bits zeroed | `7ee28400` |
| 4 | `mla v0.4s, v1.4s, v2.4s` wraps per 32-bit lane | `4ea29420` |
| 5 | `mls v0.4s, v1.4s, v2.4s` wraps per 32-bit lane | `6ea29420` |
| 6 | `mla v0.8b, v1.8b, v2.8b`, Q=0: low 8 bytes wrap, upper 64 bits cleared | `0e229420` |
| 7 | `sadalp v0.2d, v1.4s` sign-extends each pair into the 64-bit accumulators | `4ea06820` |
| 8 | `uadalp v0.2d, v1.4s` zero-extends each pair | `6ea06820` |
| 9 | SADALP accumulator wraps 2^64-1 + 2 → 1 | `4ea06820` |
| 10 | UADALP accumulator wraps 2^64-1 + 4 → 3 | `6ea06820` |

Expected vs measured, one 32-hex-digit q0 dump per check:

| # | expected (model) | TCG / JIT / P2 / `-M xlt` |
|---|---|---|
| 1 | `444433332222111100ffeeddccbbaa99` | identical |
| 2 | `45443333222211110000000000000000` | identical |
| 3 | `43443333222211110000000000000000` | identical |
| 4 | `0100100002004000fefffdffffffffff` | identical |
| 5 | `0100f0ff0200c0fffeff0100ffffffff` | identical |
| 6 | `ffffffffffffffff0000000000000000` | identical |
| 7 | `feffffff0000000000000000ffffffff` | identical |
| 8 | `feffffff010000000300000000000000` | identical |
| 9 | `01000000000000000000000000000000` | identical |
| 10 | `03000000000000000000000000000000` | identical |

Raw output: 320 B sha256 `ed0535f62d4319a0…` on all four engines; 10/10 match the
model. Two model corrections came out of the first comparison and were then
confirmed against TCG: (a) Q=0 clears the upper 64 bits of the destination
(MLA .8b therefore zeroes the upper half rather than preserving the
accumulator), and (b) the UADALP wrap case adds 2+2, i.e. 4.

Note: `add s0, s0, s2` does not exist as a SIMD scalar integer add encoding
(clang rejects it); the S-form checks in `fpscalar2` are the scalar FP
`fadd s0,s1,s2` family. The D-form integer add/sub are the ones fixed by
t217/t224.

## Repository fixtures (`fpscalar2`, `mlacls`, `sadalp`)

Built from the snapshot with the in-tree `build.sh`:

| fixture | ELF | output bytes | TCG sha256 (prefix) | JIT / P2 / `-M xlt` | vs `expected.txt` |
|---|---|---|---|---|---|
| fpscalar2 | 67,280 B `d95d7446…` | 396 | `8c791ffe08047d87…` | identical | byte-for-byte match (12 lines) |
| mlacls | 68,608 B `f9775f0f…` | 882 | `4330e9483fa5aa64…` | identical | byte-for-byte match (18 prints) |
| sadalp | 68,072 B `f4e353b0…` | 759 | `e733bc8b7c613634…` | identical | byte-for-byte match |

`mlacls` is the fixture the task text calls `p2/mla`; its `expected.txt` carries
the `0123456789abcdef` prefix artifact on lines 2-18 because the fixture's
`SYS_WRITE0` call runs past the NUL into `hexdigits`. TCG reproduces the file
exactly, so the artifact is fixture behaviour, not a fixture bug needing a
change for this verification.

## Four-engine regression matrix

All engines were run on the same ELF; hashes are sha256 prefixes of the full
combined output. JIT and P2 match TCG in every row; `-M xlt` matches as well.

| fixture | hash | fixture | hash |
|---|---|---|---|
| vec2 | `b14835f3…` | vecdup | `8f1c7601…` |
| vec3 | `a35465be…` | vecimm | `9d091c3c…` |
| vec4 | `af9a3cd7…` | vecmax | `03d7047e…` |
| vec5 | `286f409a…` | lse | `64dae1a8…` |
| atpar | `5fe2f402…` | twomisc | `2493e30d…` |
| aliases | `f73a0823…` | hints | `1a918de4…` |
| bfm | `68304c03…` | fpmin | `a4b0b094…` |
| flags | `f6b28451…` | mmu16k | `3e5b9b54…` |
| align2 (TCG/P2 only, JIT trap by design) | `c297701b…` | | |

Expected values from earlier tasks: vec2-5, vecdup, vecimm, vecmax, lse, atpar,
twomisc, aliases, hints, fpmin, flags, mmu16k all reproduce their committed
oracle hashes; `fpscalar2`/`mlacls`/`sadalp` are the newly verified ones.

## Regressions and gates

| gate | result |
|---|---|
| `make -C xlt test` | PASS, 28/28 (`xlt tests: pass (28 test binary(ies))`) |
| P1 parity (`xlt/qemu/p1/run.sh`) | PASS (parity, determinism, failure behaviour) |
| P2 parity (`xlt/qemu/p2/run.sh`) | PASS: mmu 259 B, semihost 19 B, exc 419 B, irq 316 B, exc-off 26 B all TCG/xlt identical |
| distro AAVMF 60 s | rc 124, 78 B sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (pre-existing short banner path) |
| provenance | clean (811 tracked files) |
| check-links | 57 pre-existing problems over 432 references (main baseline; no new failure) |
| binaries/private tokens in change | none in the commit; build products live only under scratch dirs |

## Deviations and limits

- The QEMU build is not reproducible from the bare 8.2.2 tarball in this tree
  without vendoring `dtc` and `keycodemapdb` into `subprojects/`; both were
  copied from the t124/t218 build trees (build infrastructure, not a commit
  change).
- TCG semihosting `SYS_WRITE0` output appears on stderr unless `-serial stdio`
  is used; the matrix uses `-serial stdio` so the four engines are captured
  identically. A first `-M xlt` run without `-serial stdio` produced 0 bytes
  (recorded, not a failure).
- Host load during the run was ~7-8 (other teammate jobs); this task runs short
  fixtures only, no 7G timing conclusions are drawn here.
- The commit is 9 files and includes the fixture, its `expected.txt`, the engine
  test and three engine files; it contains no diagnostics or reports.

## Verdict

**PASS** for t224. The scalar SIMD add/sub and lane-FMOV fixes, MLA/MLS and
SADALP/UADALP behaviour are identical across TCG, JIT, P2 and `-M xlt` on both
the committed fixtures and an independently modelled oracle, and all regression
gates are green. No blocker findings.
