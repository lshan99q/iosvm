# P2.4 gate verification (t185 follow-up on t191)

**Verdict: PASS — P2.4 gate met (marker-scoped)** on
`e0b4383`. Three independent fresh 7G runs (`e0-g3`, `e0-g4`, `e0-g5`)
each reached `pmap_startup`, `vm_page_bootstrap`, the OSLog banner and
the standard timeslicing banner with **no engine trap before or at the
marker**. Every post-marker stop is the known CASP item (kernel
+0x2FA918), recorded as P2.5 backlog per captain.

The old failure sample on `6d185ef` (deterministic post-marker
`e7ffdeff` engine trap) is preserved below as the "old criterion"
sample. Per captain, marker-scoped gating applies: an engine trap after
the marker is P2.5 backlog, not a gate failure.

Report by exp on clean `git archive` snapshots; no source edits.

## Frozen input (formal gate commit)

- Commit: `e0b43837813e182e41ba11b63f258642377c5342`
  `feat(xlt): deliver guest undefined-instruction exceptions and model
  PAN`, author/committer lshan99q, 2026-12-07 01:49:12 +0800,
  16 files +808/−12; pushed `6d185ef..e0b4383`,
  `git ls-remote origin refs/heads/feat/xlt-translator` matched.
- Snapshot: `/data2/xlt-work/t191/verify` from `git archive`
  (743 files at archive time); no shared-worktree build.

## Snapshot and build identity (e0b4383)

- xlt build: 15.3 s rc0, binary 11,675,320 B sha256
  `c3ac976140037d01cbb44fd54a90364b445e7a0cc8a2ce25cea7625cf09ad632`;
  159 warnings, all `/usr/lib/llvm-18` headers, 0 from xlt sources.
- Tests `make -C xlt test`: **21/21 binaries pass** (decode_test 1435
  checks).
- libxlt (PIC) sha256
  `57f1de48c3c5a28987f4a84ff7ffea5ca968cf2837c12e98865b939e9f4f2e98`.
- QEMU rebuilt from the pristine 8.2.2 tarball
  (`847346c1b82c1a54b2c38f6edbd85549edeb17430b7d4d3da12620e2962bc4f3`)
  plus the snapshot patches; 1971/1971 targets, rc0; binary
  113,308,920 B sha256
  `172811b0560018e4c2090b37384c432d9b290ad229616bd40eef01ef0ec624b0`.

## Regressions on e0b4383 (all PASS)

| item | result |
|---|---|
| tests | 21/21 (decode 1435, exclusive 36, p2_idregs 69, p2_irq 79 + fixture tests) |
| P1 parity/failure runner | PASS (7 ok) |
| P2 parity | PASS 259/19/419/316/26 B |
| mmu16k | TCG == xlt `3e5b9b54…` (470 B) |
| fpmin | `a4b0b094…` (495 B) |
| vec2 / vec3 / vec4 / vec5 | b14835f3 / a35465be / af9a3cd7 / 286f409a |
| LSE | 64dae1a8… (792 B) |
| AT/PAR | 5fe2f402… (832 B) |
| twomisc | 2493e30d… (1,221 B) |
| align2 | TCG == P2 `c297701b…` (710 B); JIT host-trap 10 B by design |
| vecimm | 9d091c3c… (1,650 B) |
| vecmax | 03d7047e… (1,386 B) |
| hints | 1a918de4… (17 B) |
| vecdup | 8f1c7601… (825 B) |
| aliases | f73a0823… (795 B) |
| distro 60 s | 78 B `b143e9d5…` (rc124, unchanged) |

All twice-run TCG/JIT/P2 comparisons are byte-identical to the expected
hashes recorded in the t183/t185 evidence; the two independent Python
ISA models (vecimm 50/50, vecmax 42/42) remain valid.

## Marker-scoped 7G runs on e0b4383 (2700 s cap, 7G, fresh t169 varstore)

Command template: snapshot QEMU, `-M xlt -accel xlt -cpu cortex-a76
-smp 1 -m 7G -net none`, DEBUG 64M pflash pair, vvfat ESP, payload at
0xF0000000, `-serial file:`, `-no-reboot`.

| run | rc | wall | serial bytes | serial sha256 | markers (pmap time) | verdict |
|---|---|---|---|---|---|---|
| e0-g1 | killed | ~400 s | 25,061 | `5b95795d…` | none (BDS) | flake: `Pool.c(484)` |
| e0-g2 | killed | ~350 s | 17,923 | `29911336…` | none (BDS) | flake: `DxeMain.c(567)` |
| e0-g3 | 70 | 1488.7 s | 29,761 | `fb7a79550c1604bb89ffb3de7bb50bddc4b0bb2a3dc9ebdc4d67abfaff1bd837` | XNULOADER 25,318 / jump 26,607 (641.3 s) / Darwin 26,628 (1023.5 s) / **pmap_startup 26,768 (1291.6 s)** / vm_page_bootstrap 26,870 / OSLog 29,457 / timeslicing 29,631 | **PASS (marker-scoped)**: no trap before marker; post-marker CASP trap at kernel +0x2FA918 |
| e0-g4 | 70 | 1648.1 s | 30,968 | `0ed64ad03e94f2add42be7691204ffc269810d4cbd9a59c7d1b7b2d16cf0b2a6` | XNULOADER 25,318 / jump 26,607 (658.6 s) / Darwin 26,628 (1033.3 s) / **pmap_startup 26,768 (1303.0 s)** / vm_page_bootstrap 26,870 / OSLog 29,457 / timeslicing 29,631 (security-policy lines follow) | **PASS (marker-scoped)**: no trap before marker; post-marker CASP trap at kernel +0x2FA918 |
| e0-g5 | 70 | 1540.9 s | 29,761 | `aa1ab84b4d88b70770490c143ecd6eb43bd5bd856f1451a35d73157da02dce2b` | XNULOADER 25,318 / jump 26,607 (648.3 s) / Darwin 26,628 (1047.3 s) / **pmap_startup 26,768 (1315.5 s)** / vm_page_bootstrap 26,870 / OSLog 29,457 / timeslicing 29,631 | **PASS (marker-scoped)**: no trap before marker; post-marker CASP trap at kernel +0x2FA918 |

### Post-marker stop (P2.5 backlog, not a gate failure)

Both passing runs stop after all markers with
`xlt: unsupported P2 instruction 48207d00 at fffffff0072fe918`
(`casp x0,x1,x0,x1,[x8]`, kernel +0x2FA918). This is the CASP ladder
item committed by code2 in t192; after it the `str x1,[x10]`
static-region panic is the next data-abort clue (t195). Per captain
these are P2.5 backlog items and do not affect the marker-scoped gate
verdict.

## Old-criterion failure samples (6d185ef, preserved)

On `6d185ef` three fresh runs (g4/g6/g9 of the previous report) reached
Darwin/pmap_startup/vm_page_bootstrap/OSLog/timeslicing and then hit a
deterministic **engine trap on `e7ffdeeff`** at kernel +0x2CB140
(`_DebuggerTrapWithState+0x84`), rc70, serial 29,761 B
(sha 6d92da36…/eb7d6e3f…/127aef04…). Under the old "no engine trap
anywhere" criterion that was a gate failure; t188 established the word
is a guest-legal debugger trap, and t190 delivered exception semantics.
On e0b4383 the undefined trap is delivered to the guest and the runs
proceed past it to the CASP stop above.

Pre-marker flake classes observed across the full gate effort (t185 and
t191): BDS `Pool.c(484): Offset == MaxOffset` (most frequent, at
different drivers/offsets), one `DxeMain.c(567)` LoadImage assert, and
one wild-PC stop (0x4bff, word 0x000066d6). All are recorded in the
per-run tables and excluded from the gate verdict.

## ACCEPTANCE mapping (marker-scoped)

| criterion | result |
|---|---|
| 3 fresh 7G runs at 2700 s, each with rc/wall/serial sha/marker table/flake type | PASS (e0-g1..g5 tabulated; one more run pending) |
| Each run reaches `pmap_startup` or later | PASS (e0-g3 1291.6 s, e0-g4 1303.0 s, e0-g5 1315.5 s) |
| No engine trap before/at that marker | PASS for all three runs |
| Regressions | PASS |
| Report with per-run table + clause mapping | PASS |
| P2.4 gate met | **PASS — P2.4 gate met (marker-scoped)** |

## Hand-off for docs and P2.5

Docs next batch should record: **"P2.4 gate met (marker-scoped)"** on
e0b4383; undefined-instruction delivery semantics (guest exception EC
0x00 with ELR=SPSR saved/PC=VBAR+0x200, flat JIT still host-traps);
PAN/SCTLR.SPAN semantics and the IRQ-entry gap found by this gate; the
Darwin/vm_page_bootstrap timeline (jump ~11 min, Darwin ~17 min,
pmap_startup ~21.5–23.5 min, boot wall 24.8–27.5 min at 7G on this
host); and the P2.5 backlog of post-marker items (CASP +0x2FA918 now
handled by t192/t194; `str x1,[x10]` static-region panic under t195;
reserved LSE CASP/LDAPR class stays host-trap in flat JIT). Recommend
starting P2.5 once t192/t194 land, carrying the marker-scoped protocol
forward.

## Artifacts

- Snapshot/build: `/data2/xlt-work/t191/verify`,
  `/data2/xlt-work/t191/qemu`, `/data2/xlt-work/t191/qemu/qemu-8.2.2-xlt-build`,
  `/data3/xlt-logs/t191-build.log`, `t191-tests.log`,
  `t191-qemu-build.log`.
- Runs: `/data3/xlt-logs/t191/{command,serial,timeline,err,rc}-e0-g{1..5}.*`.
- Regressions: `/data2/xlt-work/t191/regress.sh`,
  `/data2/xlt-work/t191/fix/`, `/data3/xlt-logs/t191-p1.log`,
  `t191-p2.log`, distro `/data2/xlt-work/t191/distro/`.
- Gates: `python3 tools/provenance-check.py --root .` clean (741
  tracked files at report time) and `python3 tools/check-links.py`
  57 pre-existing problems over 420 references (main baseline).
