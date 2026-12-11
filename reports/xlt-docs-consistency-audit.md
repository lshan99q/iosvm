# xlt docs consistency audit (t166)

Date: 2026-12-06. Basis: branch `feat/xlt-translator`, HEAD `8aaefe8`
(`docs(xlt): record MMU fix, FP/SIMD batches and kernel-entry milestone`), parent
`172d195`.

Working tree at audit time: `vec3` is being finished by code2 but is not committed — modified
`xlt/qemu/build-xlt.sh`, `xlt/src/{decode,jit,lift,p2}.cpp`, `xlt/src/xlt_insn.h`,
`xlt/tests/decode_test.cpp`, `xlt/tests/fixtures/p2/el2trap/*`, untracked
`xlt/src/vec.{h,cpp}` and `xlt/tests/fixtures/p2/vec{2,3}/`. `make -C xlt test` on this tree:
**6/6 (decode 769, exclusive 36, p2_idregs 66, p2_irq 79, vec3, vector smoke)**, `xlt tests:
pass (6 test binary(ies))`.

Scope: the six documents named by the task, read line by line; reports under `reports/` used as
ground truth; no source edits, no commit. Findings are graded **H** (wrong/misleading fact),
**M** (stale framing that will mislead the next reader), **L** (wording/duplication).

## 1. Verdict in one paragraph

The docs are internally consistent on the *committed* engine (`172d195`): the Shell> figure
(24,974 B), the 7G payload chain (26,628 B), the kernel-entry timing (839.88 s), the SIMD stop
(`orr v0.16b`, `0x4ea11c00`, kernel `+0x4615E4`), the ISA coverage (2,212,228 insns / 99.804%) and
the 89–138× comparison are all traceable to committed reports. They are **not yet consistent with
the worktree**: every passage that says "the next stop is `orr v0.16b`" describes the `vec2`-era
worktree, while the current worktree already contains `vec3` (wide/narrow integer batch plus the
scalar `umull`/`smull` decode fix) and therefore has a *different, not-yet-measured* next stop.
Two documents also still describe P2.4's exit gate as the old, narrower one
(`ACCEPTANCE.md:8`), and the boot harness still advertises the FP `stp d8,d9` "diagnostic
window" that `1b4d96a` removed. Six reports cited by the kernel-entry batch are already committed
in `8aaefe8`, but `P2.4-STATUS.md:196-205` still says they "must ride the next commit".

## 2. Current truth snapshot (use this as the source of truth when editing)

| Item | Value | Evidence |
|---|---|---|
| committed engine | `172d195` (sampling); `4bbae92` scalar FP; `7b9e2d4` TTBR1 walk | `git log` |
| worktree | `vec2` + `vec3` + `el2trap` fixtures, uncommitted | `git status`, 6/6 tests |
| M0 2G DEBUG firmware | `Shell> ` at **24,974 B**, sha256 `bf13dfcf…`, 77 driver loads, 2/2 identical | t129 (tracked report) |
| 7G payload chain | **26,628 B**, sha256 `cf8a777b…`, 82 driver loads, XNULOADER @25,318 B, `jumping to f745d4a8` | t132 |
| t152 long run | kernel at **839.88 s**; `jumping` 541.1 s; flush 40,797,695 iters ≈265–275 s; stop `orr v0.16b` 0x4ea11c00 @ kernel+0x4615E4; rc 70; 0.76 M insn/s | t152 report |
| TCG reference | kernel entry 6.07 s, `pmap_startup` 7.04 s, panic 8.23 s (legacy cmdline) | t133 report |
| speed ratio | 89× (jumping 541.1/6.07) … 138× (kernel 839.88/6.07) | derived; P3 concern |
| ISA audit | 2,212,228 insns, **99.804%** supported at audit time (pre-vec2/vec3) | t146 |
| vec2 | uncommitted; fixture sha256 `b14835f3…` identical TCG/JIT/P2 | t144/t148 |
| vec3 | uncommitted; fixture ELF `e2f654ae…`, output 891 B sha256 `a35465be…`; tests 6/6 | t159 worktree |
| vec4 | **no report, no fixture evidence** — planned only | `reports/` inventory |
| t163 (exp verify) | **pending**; no report exists | team.json |
| 7G rerun with vec3 | pending (t156/t159); post-entry stop unknown | team.json |

## 3. Findings

Line numbers are for the files at HEAD `8aaefe8` plus the uncommitted worktree, as read on
2026-12-06.

### H — facts that are wrong or will mislead

| ID | file:line | What it says now | Why it is wrong | Fix |
|---|---|---|---|---|
| F1 | `xlt/qemu/p2/P2.4-STATUS.md:14` | "Current state — kernel entry (`172d195` + uncommitted vec2, 1,500 s 7G run, t152)" | The t152 report records HEAD **`7b9e2d4`** + worktree build; `172d195` is the later sampling commit and does change nothing in the run. Attribute as "`7b9e2d4` + uncommitted vec2/vec3 build" | Replace attribution |
| F2 | `docs/xlt-translator.md:511`, `P2.4-STATUS.md:224` | ladder row "worktree (uncommitted `vec2` batch) … the kernel then stops at its first `orr v0.16b`" | Worktree now has **vec2+vec3**; `orr v0.16b` is covered by vec2, so it is no longer the expected stop, and the actual post-entry stop has not been measured with vec3 (7G rerun pending) | Relabel row "worktree (vec2+vec3, uncommitted)" and replace the stop with "post-entry stop pending re-measurement; the t152 run (vec2-era build) stopped at `orr`" |
| F3 | `docs/xlt-translator.md:22-23` | "a 1,500 s run reaches the kernel at 839.88 s and stops at an unimplemented `orr v0.16b`" | Same attribution problem: that run predates `172d195` and the vec3 worktree; as written a reader infers the current engine still stops there | Add "(the t152 build, `7b9e2d4` + vec2-era worktree)" and keep the stop as historical |
| F4 | `docs/xlt-translator.md:529-530` | ISA paragraph lists gaps `smull` (580), `ushll`, `uaddw`, `uzp1`/`cnt` families | `smull`, `ushll`, `uaddw`, `uzp1` are implemented by uncommitted vec3; the 99.804% figure is the pre-vec2/vec3 baseline and the gap list is stale | Mark the audit "as of `172d195`, before vec2/vec3", and move the implemented families to a "since covered" sentence |
| F5 | `docs/xlt-translator.md:692`, `P2.4-STATUS.md:103` | "P2.4 … enters the kernel but stops at the first unmodelled SIMD instruction" | True for the committed `172d195` engine; for the worktree the statement is unverified (vec2 covers `orr`, vec3 covers more). Keep the committed-engine claim, qualify the worktree | Reword: "the committed engine (`172d195`) stops at `orr`; vec2+vec3 in the worktree cover it and the post-entry stop is being re-measured" |
| F6 | `xlt/qemu/p2/ACCEPTANCE.md:8-10` | "Scope: P2.5 only. P2.4's exit gate is narrower (the boot reaches `== XNULOADER v3 ==` or stops with a precise documented blocker)" | Contradicts the gate used everywhere else after t152: `docs/xlt-translator.md:23` and `P2.4-STATUS.md:6-7` define it as "past the SIMD batch to `pmap_startup` + first Darwin output". Two different gates in one batch | Update ACCEPTANCE to the current gate and keep "reaches XNULOADER" as the *historical* first half |
| F7 | `xlt/qemu/p2/ACCEPTANCE.md:105` | row "steady-state fps (reported, not gated) … requirement: ≥ 13.9 fps at comparable load, zero panics (frame pacing is P3)" | Same row both "not gated" and a `≥` requirement; §0 item 5 gates zero panics but not fps | Split the requirement cell: "report fps; gate is zero panics" |
| F8 | `xlt/qemu/p2/BOOT-HARNESS.md:18` and `:65` | "7G so the run reaches the FP `stp d8,d9` diagnostics window"; "`--mem 7G` plus the DEBUG firmware assets reproduces the 3.5 KB serial / `stp d8,d9` stop" | `stp d8,d9` has been supported since `1b4d96a` (2026-12-05); the run now reaches 24,866 B (`172d195`) / 24,974 B (`3298307`) and, with the payload recipe, the kernel. The 3.5 KB figure is from `06d75a1` | Replace both with the current diagnostics: "7G reaches the real payload chain (26,628 B) and kernel entry (839.88 s in t152); the 3.5 KB `stp d8,d9` stop is historical" |
| F9 | `xlt/qemu/p2/P2.4-STATUS.md:196-205` | "the kernel/FP batch adds eight reports … untracked at the time of writing and must ride the next commit" | `8aaefe8` already committed them (8 files: docs, STATUS, commit-verify, fp-fix, kernel-isa-coverage, long-kernel-entry, mmu16k-verify, vec2). A clean-clone reader is told committed reports are missing | Rewrite as "committed in `8aaefe8`; vec3 and the vector reports remain untracked" |

### M — stale framing / missing label

| ID | file:line | Issue | Fix |
|---|---|---|---|
| F10 | `docs/xlt-translator.md:750` vs `:509` | `:509` says "FMIN/FMAX … verified"; `:750` says "`FMINNM`/`FMAXNM` are still not decoded" | Both true, but the contrast is only in Limitations; add "(FMIN/FMAX only; the minNum/maxNum forms are not decoded)" at `:509` |
| F11 | `docs/xlt-translator.md:860` | "a `movz`/`movk` + `subs` deviation in the JIT is under investigation — it does not reproduce in the committed FP/sampling slices" | The independent verification (`reports/xlt-p24-commit-verify.md:134`) reproduces it: a >32-bit counter built with `movz`/`movk` and looped with `subs`/`b.ne` exits after one iteration at `XLT_OPT>=1`, loops correctly at `XLT_OPT=0`; present since `7b9e2d4`, not a commit blocker | State the reproduction and the `XLT_OPT` dependence; keep "not a blocker for the current fixtures" |
| F12 | `docs/xlt-translator.md:539-541` | Note explains `-m` comparability (24,866 vs 24,947) but not the third figure (24,974 at `3298307`) | Add one sentence mapping: `1b4d96a` 24,866 B @2G / 24,947 B @7G; `3298307` 24,974 B @2G |
| F13 | `docs/xlt-translator.md:257-262` | M1 scope says "No NEON/SIMD, no floating point, no atomics/LSE" with no "M1 only" marker; P2.2+ now has q accesses and FP tier-1 | Prefix "(M1 engine only; the P2 accelerator adds the subsets described below)" |
| F14 | `P2.4-STATUS.md:3-4` | header says "the SIMD integer/logic batch is in the worktree" | Now vec2+vec3 + el2trap fixtures; list them |
| F15 | `P2.4-STATUS.md:172-174` | "What remains is kernel progress … stops at the first unmodelled SIMD instruction" | Same qualification as F5 |
| F16 | `docs/xlt-translator.md:513` | "One 1,500 s run of the 7G DEBUG+ESP recipe" — no build/commit | Add "(t152 build: `7b9e2d4` + vec2-era worktree)" |
| F17 | `docs/xlt-translator.md:915` (where-things-live table) | Lists BOOT-BASELINE but not BOOT-HARNESS / P2.4-STATUS rows added by later work | Add rows for `xlt/qemu/p2/BOOT-HARNESS.md` and `xlt/qemu/p2/P2.4-STATUS.md` |
| F18 | `xlt/qemu/p2/SMP-PLAN.md:315-317` | P2.5 gate text is fine, but nothing says P2.4 must reach the kernel and pass `pmap_startup` before SMP parity is meaningful | Add one sentence in §0 referencing the current P2.4 gate (pmap + Darwin) as the prerequisite |

### L — duplicates worth de-duplicating (not wrong)

- 486.96 s appears in `ACCEPTANCE.md:75/82/100`, `xlt/qemu/p2/BOOT-BASELINE.md`, `SMP-PLAN.md:315/317`.
  That is intentional (baseline vs gate vs design), but `SMP-PLAN.md:315` should cite
  `xlt/qemu/p2/BOOT-BASELINE.md` explicitly instead of restating the marker ladder.
- "24,974 B / 77 driver loads / sha `bf13dfcf…`" appears three times in `docs` (`:17`, `:507`,
  `:682`) and three times in STATUS (`:34`, `:219`, `:354`). Keep the ladder row and one state
  bullet; drop the third copy or make it a one-liner.
- "P2.4 not passed" appears at `docs:692` and `STATUS:103`; both should say *what remains* in the
  same sentence so the two cannot drift (F5/F6).
- `docs:22` and `docs:511` restate the same `orr` stop; after F2/F3 only the historical t152
  paragraph should keep it.

## 4. Contradiction matrix (the same claim in two places)

| Claim | Where A | Where B | Status |
|---|---|---|---|
| P2.4 exit gate | `docs/xlt-translator.md:23` — "past the SIMD batch to `pmap_startup` + first Darwin" | `ACCEPTANCE.md:8` — "reaches XNULOADER or precise blocker" | **conflict** (F6) |
| current stop | `docs:22/511/856`, `STATUS:17/172/183/224` — `orr v0.16b` | worktree vec2+vec3 (6/6 tests) | **stale** (F2/F5) |
| P2.4 status word | `docs:692` "not passed"; `STATUS:103` "not passed" | `ACCEPTANCE.md:8` "narrower" | mostly consistent; fix A/B gate wording |
| 24,974 B | `docs:17/507/682/855`, `STATUS:34/219/354` | — | consistent |
| 24,866 B | `docs:505`, `STATUS:99` | — | consistent but needs the mapping sentence (F12) |
| test counts | `docs:744` (5/5 decode 654 @274136f) | `docs:750` (5/5 decode 727 @4bbae92), worktree 6/6 decode 769 | all true for different trees; add "at that commit" labels |
| 839.88 s | `docs:22/516`, `STATUS:6/16/106/183`, `:354` | t152 report | consistent except attribution (F1/F3) |
| 89–138× | `docs:520/863`, `STATUS:20` | derived from t152/t133 | same number, no derivation in docs; add the mapping in the t152 paragraph |
| 99.804% | `docs:529` only | t146 report | single place; stale gap list (F4) |

## 5. Next batch: additions to write

The next docs batch lands **after** t164 (code commit) and aims to make the docs describe the
committed state only, with worktree items explicitly labelled. Six blocks:

1. **SIMD batch section** (new, `docs/xlt-translator.md` after the current ladder table, before
   "Kernel entry and speed reality"):
   - vec2: AND/ORR/EOR/MOVI/ADD/SUB/CMEQ/BSL/EXT, fixture sha `b14835f3…`, `2G` debug still stops
     at 1,574 B DxeIpl (expected for pflash-only).
   - vec3: wide/narrow integer families (same-width mul, smull/umull/smlal/umlal/smlsl/umlsl +
     *2, saddl/uaddl/ssubl/usubl, saddw/uaddw/ssubw/usubw + *2, sshll/ushll + *2, xtn/sqxtn/
     sqxtun, shrn/rshrn + *2, addhn/raddhn + *2, shl/ushr/sshr/srshr/urshr/srsra/ssra/usra/sli/sri,
     ushl/sshl, sqadd/uqadd/sqsub/uqsub, scalar mul/madd/msub long forms); scalar `umull`/`smull`
     Capstone-id collision fix; fixture ELF `e2f654ae…`, output 891 B `a35465be…`; worktree tests
     6/6 decode 769; 7G rerun pending.
   - vec4: **planned, no evidence yet** — the vec3 report lists the remaining cases (sli/sri,
     srsra/ssra/usra, register sshl, saturating helpers), plus t157's next groups (tbl/tbx,
     zip/uzp/trn, rev16/32/64, SIMD ld1/st1, reductions); do not claim it is implemented.
   - t163: exp verification **pending**; no report exists, so no "verified" wording.
2. **Post-entry stop**: replace the flat "stops at `orr`" with "the t152 build (vec2-era,
   `7b9e2d4`) stopped at `orr v0.16b`; vec2/vec3 cover it in the worktree and the post-entry stop
   is pending the 7G rerun (t156/t159)".
3. **FMINNM/FMAXNM**: one line in the FP paragraph and Limitations — FMIN/FMAX/FRINT verified;
   the IEEE minNum/maxNum forms are not decoded (traps), open item.
4. **JIT `movz`/`movk`+`subs`**: reproduce condition (`XLT_OPT>=1`, one iteration; `XLT_OPT=0`
   correct), pre-existing since `7b9e2d4`, not a fixture blocker; link
   `reports/xlt-p24-commit-verify.md`.
5. **Performance framing**: keep "functional milestone; speed is P3" verbatim in both docs, add
   the derivation 541.1/6.07 ≈ 89× and 839.88/6.07 ≈ 138×, and state the run is a single
   measurement at host load 1.2–2.7 (`docs` already has the load; STATUS should repeat it).
6. **Report/batch reconciliation**: STATUS evidence-batch says the kernel/FP reports are
   committed in `8aaefe8`; vector reports (vec2 is tracked, vec3/vec2-longrun/tcg-kernel-entry/
   kernel-entry-reference/kernel-next untracked) ride the next commit.

## 6. Proposed edits (JSON)

`quote` is the smallest unique current substring; `line` is for the reader, not a patch offset.
Replacements assume the next code commit lands first; if not, keep "worktree, uncommitted".

```json
[
  {"id":"F1","file":"xlt/qemu/p2/P2.4-STATUS.md","line":14,"action":"replace",
   "quote":"(`172d195` + uncommitted vec2, 1,500 s 7G run, t152)",
   "replace":"(`7b9e2d4` + vec2-era worktree build, 1,500 s 7G run, t152)"},
  {"id":"F2a","file":"xlt/qemu/p2/P2.4-STATUS.md","line":224,"action":"replace",
   "quote":"| worktree (uncommitted `vec2`) | SIMD integer/logic batch (AND/ORR/EOR/MOVI/ADD/SUB/CMEQ/BSL/EXT) | fixture identical on TCG/JIT/P2 (sha256 `b14835f3…`); the kernel's first `orr v0.16b` at `+0x4615E4` is the next stop |",
   "replace":"| worktree (uncommitted `vec2`+`vec3`) | SIMD integer/logic batch (vec2) and wide/narrow integer batch (vec3) | vec2 fixture identical on TCG/JIT/P2 (`b14835f3…`); vec3 fixture identical (`e2f654ae…`, 891 B `a35465be…`); both cover the t152 `orr` stop; post-entry stop pending the 7G rerun |"},
  {"id":"F2b","file":"docs/xlt-translator.md","line":511,"action":"replace",
   "quote":"| worktree (uncommitted `vec2` batch) | 26,628 B | SIMD integer/logic batch (`AND/ORR/EOR/MOVI/ADD/SUB/CMEQ/BSL/EXT`); the fixture is identical on TCG, JIT and P2 (sha256 `b14835f3…`); the kernel then stops at its first `orr v0.16b` (`0x4ea11c00`, kernel `+0x4615E4`, `ingcache_zone+0x24`) |",
   "replace":"| worktree (uncommitted `vec2`+`vec3` batches) | 26,628 B | vec2: AND/ORR/EOR/MOVI/ADD/SUB/CMEQ/BSL/EXT (`b14835f3…`); vec3: wide/narrow integer + scalar long-mul decode fix (`e2f654ae…`, 891 B `a35465be…`); both fixtures identical on TCG/JIT/P2; these cover the t152 `orr v0.16b` stop, and the post-entry stop is pending the 7G rerun |"},
  {"id":"F3","file":"docs/xlt-translator.md","line":22,"action":"replace",
   "quote":"a 1,500 s run reaches the kernel at 839.88 s and stops at an",
   "replace":"a 1,500 s run of the t152 build (`7b9e2d4` + vec2-era worktree) reaches the kernel at 839.88 s and stops at an"},
  {"id":"F4","file":"docs/xlt-translator.md","line":529,"action":"replace",
   "quote":"**2,207,886 instructions / 99.804%** (4,342 trap, 0.196%). The largest gaps are `smull` (580),",
   "replace":"**2,207,886 instructions / 99.804%** (4,342 trap, 0.196%) as of `172d195`, before the vec2/vec3 batches. The largest gaps at that snapshot were `smull` (580),"},
  {"id":"F4b","file":"docs/xlt-translator.md","line":531,"action":"insert_after",
   "quote":"`ld1.b` (215), `tbl.16b` (178) and the `ushll`/`uaddw`/`uzp1`/`cnt` families;",
   "insert":"`smull`, `ushll`, `uaddw` and `uzp1` are covered by uncommitted vec3; `ld1.b`, `tbl.16b` and the remaining families are still gaps."},
  {"id":"F5","file":"docs/xlt-translator.md","line":692,"action":"replace",
   "quote":"**P2.4 gate: not passed — the payload chain enters the kernel but stops at the first unmodelled\nSIMD instruction before `pmap_startup`/Darwin.**",
   "replace":"**P2.4 gate: not passed — the payload chain enters the kernel; the committed engine stops at the\nfirst unmodelled SIMD instruction before `pmap_startup`/Darwin.**"},
  {"id":"F6","file":"xlt/qemu/p2/ACCEPTANCE.md","line":8,"action":"replace",
   "quote":"Scope: P2.5 only. P2.4's exit gate is narrower (the boot reaches `== XNULOADER v3 ==` or stops\nwith a precise documented blocker), and P2.3's interrupt/timer oracles are regression inputs here,\nnot part of this acceptance.",
   "replace":"Scope: P2.5 only. P2.4's exit gate (redefined after the 1,500 s run) is the payload chain reaching\n`pmap_startup` and the first Darwin output; the older milestone (`== XNULOADER v3 ==` or a precise\ndocumented blocker) is its first half. P2.3's interrupt/timer oracles are regression inputs here,\nnot part of this acceptance."},
  {"id":"F7","file":"xlt/qemu/p2/ACCEPTANCE.md","line":105,"action":"replace",
   "quote":"| steady-state fps (reported, not gated) | 13.9 fps / 75 ms at load 5.5–8; 11.7 fps / 87 ms at load 10–15.5 | ≥ 13.9 fps at comparable load, zero panics (frame pacing is P3) |",
   "replace":"| steady-state fps (reported, not gated) | 13.9 fps / 75 ms at load 5.5–8; 11.7 fps / 87 ms at load 10–15.5 | report fps; the gate is zero panics (frame pacing is P3) |"},
  {"id":"F8a","file":"xlt/qemu/p2/BOOT-HARNESS.md","line":18,"action":"replace",
   "quote":"# same, with 7G so the run reaches the FP stp d8,d9 diagnostics window",
   "replace":"# same, with 7G so the run reaches the payload chain (26,628 B) and kernel entry (t152)"},
  {"id":"F8b","file":"xlt/qemu/p2/BOOT-HARNESS.md","line":65,"action":"replace",
   "quote":"`--mem 7G` plus the DEBUG firmware assets reproduces the 3.5 KB serial / `stp d8,d9` stop. `-M xlt` has no ramfb, so the harness is serial-only for that machine (no",
   "replace":"`--mem 7G` plus the DEBUG firmware assets reaches the real payload chain (26,628 B, `== XNULOADER v3 ==`, kernel entry at 839.88 s in t152); the 3.5 KB serial / `stp d8,d9` stop is historical (it was fixed in `1b4d96a`). `-M xlt` has no ramfb, so the harness is serial-only for that machine (no"},
  {"id":"F9","file":"xlt/qemu/p2/P2.4-STATUS.md","line":198,"action":"replace",
   "quote":"The kernel/FP batch adds eight reports: `reports/xlt-p24-kernel-entry.md` and\n`reports/xlt-p24-kernel-sampling.md` are already tracked (`7b9e2d4`, `172d195`), while\n`reports/xlt-p24-fp-fix.md`, `reports/xlt-p24-vec2.md`, `reports/xlt-p24-kernel-isa-coverage.md`,\n`reports/xlt-p24-commit-verify.md`, `reports/xlt-p24-mmu16k-verify.md` and\n`reports/xlt-p24-long-kernel-entry.md` are **untracked at the time of writing** and must ride the\nnext commit.",
   "replace":"The kernel/FP batch was committed in `8aaefe8` (`docs/xlt-translator.md`,\n`xlt/qemu/p2/P2.4-STATUS.md`, `xlt-p24-commit-verify.md`, `xlt-p24-fp-fix.md`,\n`xlt-p24-kernel-isa-coverage.md`, `xlt-p24-long-kernel-entry.md`, `xlt-p24-mmu16k-verify.md`,\n`xlt-p24-vec2.md`). The vector batch (`xlt-p24-vec3.md`, `xlt-p24-vec2-longrun.md`,\n`xlt-p24-tcg-kernel-entry.md`, `xlt-p24-kernel-entry-reference.md`, `xlt-p24-kernel-next.md`) is\nstill untracked and rides the next commit."},
  {"id":"F10","file":"docs/xlt-translator.md","line":509,"action":"replace",
   "quote":"(FMIN/FMAX, FCVT, FPSR sticky flags, FPCR.FZ/DN/RMode verified)",
   "replace":"(FMIN/FMAX, FCVT, FPSR sticky flags, FPCR.FZ/DN/RMode verified; the minNum/maxNum `FMINNM`/`FMAXNM` forms are not decoded)"},
  {"id":"F11","file":"docs/xlt-translator.md","line":860,"action":"replace",
   "quote":"a `movz`/`movk` + `subs` deviation in the JIT is under\n  investigation — it does not reproduce in the committed FP/sampling slices.",
   "replace":"a `movz`/`movk` + `subs` deviation in the JIT (a >32-bit counter exits after one\n  iteration at `XLT_OPT>=1`, loops correctly at `XLT_OPT=0`; reproduced since `7b9e2d4`) is open and\n  is not a blocker for the current fixtures."},
  {"id":"F12","file":"docs/xlt-translator.md","line":539,"action":"insert_after",
   "quote":"within the same time window — record the memory size next to any count.",
   "insert":"The three Shell> figures are `1b4d96a` 24,866 B at 2G (24,947 B at 7G) and `3298307` 24,974 B at 2G."},
  {"id":"F13","file":"docs/xlt-translator.md","line":257,"action":"replace",
   "quote":"- **No NEON/SIMD, no floating point, no atomics/LSE.** AArch64 integer code only.",
   "replace":"- **No NEON/SIMD, no floating point, no atomics/LSE** in the M1 engine; the P2 accelerator adds the q-access and FP/SIMD subsets described below."},
  {"id":"F14","file":"xlt/qemu/p2/P2.4-STATUS.md","line":3,"action":"replace",
   "quote":"(guest PC sampling; the SIMD integer/logic batch\nis in the worktree, uncommitted)",
   "replace":"(guest PC sampling; `vec2`+`vec3` SIMD batches and the `el2trap` fixtures are in the worktree, uncommitted)"},
  {"id":"F15","file":"xlt/qemu/p2/P2.4-STATUS.md","line":172,"action":"replace",
   "quote":"What remains is kernel progress: the payload chain enters the kernel on `-M xlt` and stops at the\nfirst unmodelled SIMD instruction (`orr v0.16b`, kernel `+0x4615E4`), not the old corruption or\ncanary questions — both are removed by `3298307`.",
   "replace":"What remains is kernel progress: the payload chain enters the kernel on `-M xlt`; the committed\nengine (`172d195`) stops at the first unmodelled SIMD instruction (`orr v0.16b`, kernel\n`+0x4615E4`), while the worktree vec2/vec3 batches cover it and the post-entry stop is being\nre-measured (t156/t159). The old corruption/canary questions are removed by `3298307`."},
  {"id":"F16","file":"docs/xlt-translator.md","line":513,"action":"replace",
   "quote":"**Kernel entry and speed reality (t152).** One 1,500 s run of the 7G DEBUG+ESP recipe (host load\n1.2–2.7) reached the kernel:",
   "replace":"**Kernel entry and speed reality (t152).** One 1,500 s run of the 7G DEBUG+ESP recipe (`7b9e2d4`\n+ vec2-era worktree, host load 1.2–2.7) reached the kernel:"},
  {"id":"F17","file":"docs/xlt-translator.md","line":915,"action":"insert_after",
   "quote":"| [`xlt/qemu/p2/BOOT-BASELINE.md`](../xlt/qemu/p2/BOOT-BASELINE.md) | the TCG reference capture: recipe, markers, 486.96 s home screen, screenshot hash |",
   "insert":"| [`xlt/qemu/p2/BOOT-HARNESS.md`](../xlt/qemu/p2/BOOT-HARNESS.md) | the boot harness: markers, screendump/lit rule, single-vCPU diagnostics |\n| [`xlt/qemu/p2/P2.4-STATUS.md`](../xlt/qemu/p2/P2.4-STATUS.md) | where the firmware/payload bring-up stands and why |"},
  {"id":"F18","file":"xlt/qemu/p2/SMP-PLAN.md","line":3,"action":"replace",
   "quote":"Status: P2.5 design contract. Analysis only — no engine or machine code is changed by this",
   "replace":"Status: P2.5 design contract. Prerequisite: P2.4 must first pass its current gate (payload reaches `pmap_startup` and the first Darwin output on `-M xlt`); nothing here changes that gate. Analysis only — no engine or machine code is changed by this"}
]
```

> One edit per finding is deliberately small; the batch should be applied in the order above so
> that the text never claims the worktree is committed before t164.

## 7. New paragraphs and their placement

1. `docs/xlt-translator.md` — insert **after** the "Kernel ISA coverage" paragraph (after line 537,
   before "Byte counts are only comparable"): a **"SIMD batches (worktree)"** paragraph with vec2,
   vec3, vec4-planned and t163-pending, using the numbers in §5.1–§5.4. Anchor text: the ISA
   paragraph's final sentence; no heading, keep it a bold lead-in to match the section style.
2. `xlt/qemu/p2/P2.4-STATUS.md` — insert **after** the "Current state — kernel entry" bullet
   (line 22): a bullet "**SIMD batches (worktree)**" with the same four facts plus the test line
   `make -C xlt test` 6/6 decode 769; then update the milestones table row (F2a).
3. `xlt/qemu/p2/BOOT-HARNESS.md` — replace the two stale comments/quotes (F8a/F8b); no new
   section needed.
4. `xlt/qemu/p2/ACCEPTANCE.md` — replace the scope paragraph (F6) and the fps row (F7); no new
   section.
5. `xlt/qemu/p2/SMP-PLAN.md` — one prerequisite sentence (F18).
6. `xlt/qemu/p2/MACHINE-SPEC.md` — no change: §0 (1–30) and the device tables describe the
   machine, which has not changed since `8aaefe8`; nothing there is stale.
7. `xlt/qemu/p2/BOOT-BASELINE.md`, `xlt/qemu/p2/FDT-NOTES.md` and `xlt/qemu/p2/PLAN.md` — out of scope for this batch; no
   contradictions found against the current text.

## 8. Gates and recommended batch

At HEAD `8aaefe8` + worktree: `tools/check-links.py` 57 problems / 415 refs (0 naming the six
docs), `tools/provenance-check.py --root .` clean (652 tracked), all relative links inside the six
docs resolve, no unfinished-work markers. The audit report itself adds no markdown claims (all
targets resolve from `reports/`).

Recommended docs batch, after t164 and the 7G rerun (t156/t159) settle, in this order:

1. `docs/xlt-translator.md` — F3, F4/F4b, F2b, F5, F10, F11, F12, F13, F16, F17 + the new SIMD
   paragraph.
2. `xlt/qemu/p2/P2.4-STATUS.md` — F1, F14, F15, F2a, F9 + the worktree test line.
3. `xlt/qemu/p2/ACCEPTANCE.md` — F6, F7.
4. `xlt/qemu/p2/BOOT-HARNESS.md` — F8a, F8b.
5. `xlt/qemu/p2/SMP-PLAN.md` — F18.
6. Reports to bring along (untracked): `reports/xlt-p24-vec3.md`,
   `reports/xlt-p24-vec2-longrun.md`, `reports/xlt-p24-tcg-kernel-entry.md`,
   `reports/xlt-p24-kernel-entry-reference.md`, `reports/xlt-p24-kernel-next.md`, and the t163
   verification report when exp writes it. Do **not** include `xlt/src`, `xlt/tests` or `vec4`
   claims (no evidence yet).

## 9. Open questions for the captain

1. Confirm the current P2.4 gate wording: "payload reaches `pmap_startup` + first Darwin output"
   (docs) vs the older "reaches XNULOADER or precise blocker" (ACCEPTANCE). This audit assumes the
   former and edits ACCEPTANCE accordingly.
2. Should vec4 be described as "planned" (this audit) or held back until a fixture/report exists?
3. The JIT `movz`/`movk`+`subs` deviation: does it need a code task now, or stay a docs-only open
   item until the next FP batch?
4. `P2.4-STATUS.md` still carries the 24,866/24,947/24,974 mapping in prose; is the new one-line
   mapping (F12) enough, or should the ladder table gain a `-m` column?
