# P2.5 / t205 — V/N flag fix verification, random differential and bench.sh re-run

**Verdict: FAIL (F1).** The t202 V/N flag fix itself passes the fixed fixture and all
200 ADDS/SUBS cases. The mandated 200 + 120 random differential is not byte-identical
across engines: the flattened JIT uses stale NZCV after `MSR NZCV`, so every ADCS/SBCS
case whose carry comes from `MSR NZCV` returns +1 wrong in JIT. P2, TCG and `-M xlt`
agree. This is a real JIT-only correctness gap, not a V-flag regression.

Secondary findings: **F2** `xlt/qemu/p2/bench.sh` is untracked in the repository (the
P2.5 harness is not in the tree); **F3** the xlt starting point on this commit stops on
`UADALP` at kernel +0x9A233C (`_copy_in_cksum+0x11c`) after reaching MAC Framework /
`mbinit` — the next P2.5 instruction to lift (MLA remains unimplemented but was not hit
on this path); **F4** bench.sh hardcodes the summary label `t198` instead of a run tag
(cosmetic, complicates multi-run tables).

## 1. Frozen input

| item | value |
|---|---|
| commit | `d3c8b05e61c57c583c5f9fca0589efc405628a2c` |
| subject | `fix(xlt): compute V and N flags from sign-extended operands` |
| author/committer | lshan99q <lshan99q@users.noreply.github.com> |
| parent | `b1298a5967f84832adfa8908c4b0fcb5343f7877` |
| files | 8 files, +376/−7 (p2.cpp, `flags/` fixture 6 files, `tests/flags_engine_test`) |
| remote | `git ls-remote origin refs/heads/feat/xlt-translator` = local HEAD |
| snapshot | `/data2/xlt-work/t205/verify` from `git archive d3c8b05` (770 files) |

## 2. Build

- `make -C xlt clean && make -C xlt -j16`: rc 0, 17.46 s, `xlt/build/xlt`
  11,700,232 B, sha256 `f1738c7ee2908386fea58a1310222f59bc31b631628485d43c9e05c3d5fa9834`.
- Warnings: 159, all from `/usr/lib/llvm-18` headers, 0 from xlt sources.
- `make -C xlt test`: 23/23 test binaries pass (includes `flags`, `lsealign`, `vecimm`, `vecmax`).
- QEMU: pristine 8.2.2 tarball (sha `847346c1…`) + repo patches, subprojects
  `dtc`/`keycodemapdb` vendored (network fetch blocked): 1971/1971 targets, rc 0,
  `qemu-system-aarch64` sha256 `bcf4415a8d27661ae2dfe5f80acf69f1d03e30eb9e4ca96023445386cb66a018`;
  `-M xlt` boots.

## 3. Flags fixture (`xlt/tests/fixtures/p2/flags`)

ELF 79,152 B sha `78cc2746d9a6b20119d3e167bc597b558aff7e965d7ad71cef0d76d249086fd7`;
17 lines / 562 B, sha256 `f6b2845124e09f1f79b50451746d6e996b17aedf7264cd184bfd5f1db19b8a01`.

Four engines byte-identical: TCG (`-serial file:`; output is PL011), `xlt run`, P2
(`XLT_P2_AFTER_PC=0x40080000`) and `-M xlt -accel xlt`. `diff expected.txt` empty.

Hand checks: cmp INT_MIN vs 100 → lt=1/ge=gt=0; INT_MIN vs -1 → lt=1; INT_MAX vs -1
no overflow → 0; INT_MIN−100 overflow → V=1, MI=0; blt32 INT_MIN vs 100 → 1 and
100 vs INT_MIN → 0; INT64_MIN < 1/0 → 1; 32-bit adds 0x7fffffff+1 overflow-indicator
V=0 on the 64-bit ADD result; 64-bit ADD 0x7fff…f+1 → V=1; INT_MIN−1 → V=1 (32/64).

## 4. Random differential (FAIL — F1)

Generator: `/data2/xlt-work/t205/rand/randflag.c`, seed **20261207**: 98 32-bit
ADDS/SUBS + 102 64-bit ADDS/SUBS (= 200), plus 120 ADCS/SBCS (64/32-bit; carry set
with `msr nzcv,xN` 0x20000000 for c=1, 0 for c=0). ELF 83,424 B
sha `a969d0f8e06004cc016332e70526d83a9bacb944c5bf0669623590cdac6d86d4`.

| engine | output | sha256 |
|---|---|---|
| TCG | 321 lines / 42,892 B | `fafac5c5a7a4ead66c71d879a7fd20c53ea1fe5c396a32879bf301ee72babfa6` |
| P2 (`XLT_P2_AFTER_PC`) | identical | `fafac5c5…` |
| JIT (`xlt run`) | 166 lines differ | `465867d6599f0bfc39853204c85e4692968720a016d875de65d31f325f0b2b44` |

All 200 ADDS/SUBS lines match. Every mismatch is in the ADCS/SBCS block and is
exactly +1 in JIT (e.g. `adcs64 c=0 …873` TCG vs `…874` JIT) with identical NZCV.

### Root cause

`MSR NZCV, Xt` decodes to `Opcode::kMsr` with a sysreg operand. The JIT path
(`xlt/src/lift.cpp:886-903`) calls `xlt_sysreg_write` and continues the block with the
SSA-cached NZCV still in registers. The helper's write to `CpuRegs.nzcv` is only
observed when the block reloads flags, so ADC/SBC/conditionals after `MSR NZCV` use
the stale flags. P2 is correct: `sysreg_write` case `0xda10` updates `regs->nzcv`
(`xlt/src/p2.cpp:1626-1628`) and each flag read reads memory.

Minimal probes: `adc 0x100+0x200` after `msr nzcv,#1`: TCG 0x301, JIT 0x300, P2 0x301;
`cset eq` after `msr nzcv,#0x20000000`: TCG/P2 0, JIT 1. After real `adds`/`cmn`
(setting C), all three engines agree, so the generic ADC/SBC flag path is fine.

**Required fix:** after `kMsr` of NZCV (and SPSR_EL1 writes that alter NZCV), either
end the flat block (`emitExit`) so the next block reloads `CpuRegs.nzcv`, or
re-materialise the flag SSA from the loaded word. Consider the same for any PSTATE
write that can change NZCV.

## 5. bench.sh re-run and repository gap

`xlt/qemu/p2/bench.sh` is **untracked** in the shared worktree (`git status`:
`?? xlt/qemu/p2/bench.sh`), so `git archive d3c8b05` does not contain it and the P2.5
baseline script is not in the tree. Item 4 used the worktree copy
sha256 `4ff31056a04a7964309a704dde7d434e9bc6ac3ee7f9d718dec804548c825177`; it must be
committed before the gate/docs are called complete.

Bench command (same recipe as t198, QEMU bcf4415a, fresh pristine vars seed
`1b48a285…`, 7G, 1 vCPU, output `/data3/xlt-logs/t205/xlt-run2`):

    bash xlt/qemu/p2/bench.sh --out /data3/xlt-logs/t205/xlt-run2 \
      --serial …/serial.log --qmp …/qmp.sock --cmd-file …/cmd.txt \
      --timeout 2100 --home-bytes 30000 --home-lit 0.005

| metric | t198 (reference, ac3f3a2) | t205 (this run, d3c8b05) |
|---|---|---|
| rc / wall | 70 / 1,732.28 s | 70 / **1,820.14 s** |
| serial | 30,968 B sha `1794b776…` | **31,425 B sha `a5068d8d13cda1400c677c0f95cf989541ede31a0800b058096090106843fc06`** |
| markers | loader 25,318 @535.33 s; jumping 26,607 @690.40 s; Darwin 1,104.55 s; vm_page 1,375.45 s | loader 25,318 @538.57 s; jumping 26,607 @697.91 s; Darwin 26,628 @1,121.18 s; vm_page_bootstrap 26,870 @1,392.68 s; MAC Framework 31,161 @1,763.37 s |
| stop | `mla v2.2s` `0x0ea19402` at +0x84FE04 (kernel), `_compute_averunnable+0x28` | **`uadalp v0.2d, v4.4s` `0x6ea06880` at `fffffff0079a633c` = kernel +0x9A233C, `_copy_in_cksum+0x11c`** |
| bench.sh behavior | markers, screenshots/lit, fps, summary line | same arguments; markers/serial sha/summary written, no home (xlt has no framebuffer path) → shots.tsv empty, fps 0/0 as expected; summary label is hardcoded `t198` (cosmetic, see F4) |
| load | 8–17 (Windows VM + teammates) | 7.6–9.5 average, with a concurrent teammate 7G xlt run (pid 2778335) for the whole run |

The bench.sh markers match t198 within +0.6 %…+1.5 % (loader +3.2 s, jumping +7.5 s,
Darwin +16.6 s, vm_page +17.2 s) despite the concurrent 7G guest. The xlt starting point
now gets **past** the t198 MLA stop and reaches MAC Framework/`mbinit`, then stops on a
new instruction: `UADALP` (unsigned add pairwise accumulate) in `_copy_in_cksum+0x11c`.
MLA remains unimplemented but is not on this run's path, so the next P2.5 functional
blocker is UADALP (0x6ea06880), not MLA.

## 6. Regressions (all PASS on d3c8b05)

- tests 23/23; P1 `run.sh` PASS (7 ok); P2 `run.sh` PASS (259/19/419/316/26 B).
- Fixture matrix, TCG stderr vs `xlt run` vs P2 (`XLT_P2_AFTER_PC=0x40080000`):
  mmu16k `3e5b9b54…` (470 B); atpar `5fe2f402…`; fpmin `a4b0b094…`; hints `1a918de4…`;
  lse `64dae1a8…`; twomisc `2493e30d…`; vec2 `b14835f3…`; vec3 `a35465be…`;
  vec4 `af9a3cd7…`; vec5 `286f409a…`; vecdup `8f1c7601…`; vecimm `9d091c3c…`;
  vecmax `03d7047e…`; align2 TCG==P2 `c297701b…` (JIT host-trap text by design, rc70);
  aliases `f73a0823…`. All JIT outputs equal TCG except align2's intended trap.
- Distro 60 s: 78 B sha `b143e9d5…`, rc124 (unchanged).

## 7. Gates

- `python3 tools/provenance-check.py --root .`: clean.
- `python3 tools/check-links.py`: 57 pre-existing problems (main baseline).
- No binaries or private tokens in the report/snapshot.

## 8. Artifacts

`/data2/xlt-work/t205/{verify, qemu, flags, rand, fix, bench, out}`,
`/data3/xlt-logs/t205/{regress, xlt-run2}`, report artifacts in section 3–6.
