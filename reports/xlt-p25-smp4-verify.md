# xlt SMP-4 F1 fix — end-to-end verification (t286)

- Date: 2026-12-08
- Verifier: `exp` (independent). Code under test: code5's local tree `/data3/xlt-work/t284/integ`
  branch `t285`, HEAD `ef8bc73` (p37 + p25 framebuffer + p36 + t277 cooperative SMP + F1 fix +
  GICR full-frame/narrow host-MMIO windows). No repo code was changed for this verification.
- Verdict: **FAIL / blocked** — the F1 wild-MMIO/rc70 crash is indeed fixed on `-smp 4`, but the same
  stack introduces a deterministic `-smp 1` EDK2 boot stall at ≥2 GiB RAM (136 B, TianoCore
  splash), so the SMP patch cannot be merged as-is. Details in §5/§6.

## 1. Inputs and snapshot identity

| Item | Value |
|---|---|
| Tree | `git clone --local /data3/xlt-work/t284/integ` → `/data2/xlt-work/t286/tree`, `git checkout t285` |
| HEAD | `ef8bc737…` "fix(xlt): model every GICR frame and narrow the host MMIO windows", clean worktree |
| Patches shipped by t284 | `0001-t277-cooperative-smp.patch` `94401643…`, `0002-fix-xlt-deliver-guest-data-aborts.patch` `c665ddea…` |
| Independent re-application | on clean `git archive e2dc314` (`/data3/xlt-work-t286/verify`): both apply with 0 rejects; `diff -r` of the patched tree vs the clone is **empty** (23 changed/untracked paths, 1,785 files) |
| xlt build (clone) | `make -C xlt -j8` 26.6 s; `xlt/build/xlt` sha256 `1c3ed34446087a7d0bd3db04918e16a4cb3de3f826c339c4a53111de0c4d3bf5`; 187 warnings, all LLVM 18 headers, 0 non-LLVM |
| QEMU | pristine 8.2.2 tarball + repo patches via `build-xlt.sh`; 1971/1971; `qemu-system-aarch64` 117,933,104 B sha256 `0dd42d0c454f557c845d41a2e9c3916263d83f8bd8516ff69f0a33b0a7f47f15` |
| Reference binaries | code5 built QEMU `/data3/xlt-work/t284/qemu/...` sha `9bea738f…`; p36 baseline QEMU (no SMP patch) `/data3/xlt-work-t288/qemu/...` sha `3e938358…` |

## 2. Tests and parity

| Check | Result |
|---|---|
| `make -C xlt test` | **34/34 PASS** (incl. `mmio_guard_test`: 11/11 cases vs the TCG oracle, `jit_mmu_test` 230/230) |
| P1 `xlt/qemu/p1/run.sh` | PASS (TCG/xlt identical twice, determinism, 4 failure paths) |
| P2 `xlt/qemu/p2/run.sh` | PASS — 259/19/419/316/26 B byte-identical |
| P2 matrix `-smp 1` | mmu 259, exc 419, semihost 19, irq 316, exc-off 26 — all identical TCG vs xlt |
| P2 matrix `-smp 4` | same five, all identical |
| mmu16k | stdout 470 B sha256 `3e5b9b54…` on TCG and xlt (identical) |
| atpar | stdout 832 B sha256 `5fe2f402…` on TCG and xlt (identical) |
| display self-test | PASS — guest owns an 800×600 ramfb surface (2.434 % lit) |
| `smp4-smoke.py --cpus 1 / --cpus 4` | PASS — 800×600, 41 distinct rows, 0 burned at 4.8 s / 5.8 s |
| `-smp 4` EDK2 → Shell (2 GiB) | reached `Shell>` (serial 1,354 B), idle timeout 200 s |
| `distro` AAVMF path (60 s, 7 GiB) | **136 B**, sha256 `8fc14aa3…`, rc 124 (2/2) — see §7 |

Note for reproduction: `make -C xlt test` must be run with `XLT_XLT_QEMU` pointing at the freshly
built QEMU. With the default `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64` (mtime
19:21, sha `77b31c22…`, pre-F1) the `mmio_guard_test` correctly reports the known F1 gap (rc 70) and
the suite is 33/34; with the t286 build it is 34/34.

## 3. 7G `-smp 4` fresh runs (fresh sparse image + fresh `vars-base.fd`)

Recipe: `-M xlt -accel xlt -cpu cortex-a76 -smp 4 -m 7G`, pflash `efi64.fd` + fresh vars, ESP
`/data2/xlt-work/t133/esp` (XNULOADER), payload @ `0xF0000000`, `-display none`, QMP screendump,
`bench.sh --timeout 600`, fresh image per run. No cache dir set.

| Run | rc | wall | serial | sha256 | markers loader/jump/darwin/pages/mac (s) | stop |
|---|---|---|---|---|---|---|
| smp4-1 | 143 (harness timeout) | 602.6 s | 8,513 B | `e093b89d…` | 47.170 / 48.853 / 51.915 / 53.026 / 76.410 | `BSD root: md0`; then spins in JIT at pc `0xfffffff007a48724`, 3.74 G insns |
| smp4-2 | 0 (guest exit) | 195 s | 33,852 B | `2c233c70…` | 47.0 / 48.6 / 51.7 / 52.8 / 76.2 | XNU's own panic: `Attempt to take mutex … with preemption disabled @lock_mtx.c:194` → `panic: irq handler 0xfffffff0074739c4 changed preemption level from 1 to 2 @sleh.c:1873` → Stackshot → END OF LOG |

- **F1 fixed**: 0 `guest MMIO` lines and no rc 70 in either run; engine stderr contains only
  heartbeats (588 lines, no XLTCACHE flood) and no fatal. Diagnostic guard counters (BADPHYS) never
  fired, i.e. legal accesses were not misclassified.
- **Not reached**: `GenericARMPE: the slower cores started too: 1 processors` is absent in both
  runs; neither run reaches `launchd`/home screen. smp4-2's panic is a guest XNU assertion, not an
  engine fault; smp4-1 is a guest-side hang/spin (no engine fatal) that the harness kills at 600 s.

## 4. `-smp 1` controls (2 required, this is the blocker)

Same recipe with `-smp 1`, fresh image/vars each, 600 s cap:

| Run | rc | wall | serial | sha256 | state |
|---|---|---|---|---|---|
| smp1-1 | 143 (timeout) | 600.9 s | 136 B | `8fc14aa3…` | stuck at TianoCore splash (banner + 3 console clears only) |
| smp1-2 | 143 (timeout) | 600.7 s | 136 B | `8fc14aa3…` | identical byte stream |

The identical 136 B output in both runs is a deterministic state, not random flake. Isolation:

| Control | Result |
|---|---|
| EDK2-only (no ESP/payload), `-smp 1 -m 7G` | 136 B stall, rc 124 |
| EDK2-only, `-smp 1 -m 2G` | 136 B stall, rc 124 |
| EDK2-only, `-smp 2 -m 2G` | **reaches `Shell>`** (1,354 B) |
| EDK2-only, `-smp 4 -m 2G` | reaches `Shell>` (1,354 B) |
| `smp4-smoke.py --cpus 1` (1 GiB) | PASS, 800×600 at 4.8 s |
| p36 baseline QEMU (no SMP patch), `-smp 1 -m 2G` EDK2-only | **reaches `Shell>`** (1,354 B) |
| code5's own t284 QEMU (`9bea738f…`), `-smp 1 -m 2G` | 136 B stall (reproduces with code5's binary) |

So the t284 SMP stack breaks 1-vCPU EDK2 boot as soon as RAM is ≥2 GiB (1 GiB smoke passes; 2 vCPU
and 4 vCPU are fine), while the p36 baseline boots the same 2 GiB 1-vCPU configuration to the Shell.
Our standard 7G recipes (t274/t288/P2.4 baseline) are `-smp 1`, so this blocks merging the SMP patch
even though F1 itself is fixed.

## 5. Verdict vs t286 acceptance

| Criterion | Result |
|---|---|
| 1. Clean t284 stack builds; `make -C xlt test` | **PASS** 34/34 (with the fresh QEMU; see §2 note) |
| 2. P1/P2 full at `-smp 1/4`, mmu16k/atpar unchanged | **PASS** (all byte-identical; outputs above) |
| 3. Two fresh 7G `-smp 4`; at least one 600 s with no `guest MMIO`/rc70; record `slower cores`/launchd/serial | **PASS on F1, FAIL on progress**: 2/2 with 0 MMIO/no rc70; neither crosses `slower cores started too` nor reaches launchd; serial 8,513 B (`e093b89d…`, 600 s spin) and 33,852 B (`2c233c70…`, XNU panic at 195 s) |
| 4. `-smp 1` controls 2/2 | **FAIL** — 0/2: deterministic 136 B (`8fc14aa3…`) EDK2 stall at ≥2 GiB; p36 control boots; only 1 GiB passes |
| 5. Report + merge decision | this report: **do not merge SMP yet** |

## 6. Findings

- **F1 (t279/t284) — fixed and verified.** `-smp 4` 7G no longer produces `guest MMIO write failed`
  or rc 70; bad PAs now become guest data aborts per t284, and the guard does not fire on legal
  accesses (0 hits over two runs).
- **F2 (new, blocker) — `-smp 1` EDK2 boot regression at RAM ≥2 GiB.** 136 B TianoCore-splash stall,
  deterministic (2/2 7G, 2/2 EDK2-only 2G), reproduced with code5's own QEMU; `-smp 2/4` work and
  the 1 GiB/1-vCPU smoke works, and the p36 baseline's `-smp 1/2G` boots to Shell. This must be
  diagnosed before the SMP patch can be merged; the 7G verification recipes are `-smp 1`.
- **F3 (residual) — SMP bring-up still incomplete.** `slower cores started too` remains absent on
  `-smp 4`; smp4-1 hangs in a guest spin at `0xfffffff007a48724` after `BSD root`, smp4-2 panics in
  XNU at `lock_mtx.c:194`/`sleh.c:1873` (preemption level changed by an IRQ handler). Both are guest
  state observations on the current stack, not engine fatals.
- **F4 (observation) — AAVMF distro path** gives 136 B sha `8fc14aa3…` rc 124 in 2/2 runs, whereas
  the historic baseline in earlier reports is 78 B `b143e9d5…`. It is the same TianoCore-splash stall
  class (banner + clears), no engine fatal, and it is not by itself an SMP merge blocker, but the
  "distro unchanged" assertion is **not** byte-identical this round.
- **F5 (tooling)** — `make -C xlt test`'s `mmio_guard_test` defaults to the shared
  `/home/lshan/xlt/qemu-8.2.2-xlt-build` binary; unless `XLT_XLT_QEMU` points at the fresh build the
  suite reports 33/34 with the expected F1 XFAIL text. Worth making the test prefer an in-tree build
  or failing with a clear "stale QEMU" message.

## 7. Merge decision

**Do not commit the t277 engine + cooperative-SMP patch yet.** F1 is fixed, and P1/P2/GOP/Shell at
`-smp 2/4` are green, but F2 regresses the `-smp 1` 7G/P2.4 boot path that our baseline and CI
recipes use. Recommended next step: diagnose the 1-vCPU ≥2 GiB DxeIpl stall (suspect the SMP
machine's per-vCPU setup / GICR frame modelling when `MachineState::smp_cpus == 1`, or the
cooperative scheduler waiting for a non-existent second vCPU), fix, then re-run this verification
including the two `-smp 1` controls.

## 8. Artifacts

- Clone/tree: `/data2/xlt-work/t286/tree` (ef8bc73); independent patch check `/data3/xlt-work-t286/verify`.
- Builds: `xlt/build/xlt` sha `1c3ed344…`; QEMU `0dd42d0c…` (117,933,104 B) in
  `/data3/xlt-work-t286/qemu/qemu-8.2.2-xlt-build/`.
- Logs: `/data3/xlt-logs/t286/` — `run-smp4-1/`, `run-smp4-2/`, `run-smp1-1/`, `run-smp1-2/`
  (`serial.log`, `bench.log`, `cmd.txt`, `xlt-stderr.log`), `edk2-smp1{,-2g}/`, `edk2-smp2-2g/`,
  `ctl-288-2g-smp1/`, `ctl-code5-2g-smp1/`, `distro/`, `p1.log`, `p2.log`, `p2matrix.sh|log`,
  `tests-t286qemu.log`, `qemu-build.log`, `attempts.tsv`, `smoke1/`, `smoke4/`, `selftest.log`,
  `shell4/`.
- Gates: provenance clean (842 tracked files in the working tree), check-links 57 problems / 433 refs
  baseline; this report is untracked (no commit).
