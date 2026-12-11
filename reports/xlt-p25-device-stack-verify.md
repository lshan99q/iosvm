# xlt P2.5 — combined device-stack verification (p37 + framebuffer + cooperative SMP)

Task: t279. Verifier: `exp`. Date: 2026-12-08. Scope: independent verification of the combined
device stack on one clean snapshot — p37 root-level alignment, the P2.5 framebuffer (p25-all), and the
P2.6 cooperative-SMP patch (t277). No engine or machine code was changed for the verification; two
local QEMU rebuilds added MMIO-fault diagnostics and are marked as such.

## 1. Inputs

| Item | Value |
|---|---|
| Base commit | `2ea6fa6` (`git archive`), clean snapshot `/data3/xlt-work/t279/verify` |
| p37 patch | `/data2/xlt-work/t272/p37-root-align.patch` sha256 `7a34c83f…`, applied clean (`git apply --index`, commit `595c129`) |
| Framebuffer patches | `/data3/xlt-work-t252/out/p25-all.diff` sha256 `310210e0…`; `0001` fw_cfg sha `588e69dc…`, `0002` docs sha `06426bb6…`, `0003` ramfb sha `f5036404…`; `git am` 0001+0002, 0003 only into the QEMU tree |
| SMP patch | `/data2/xlt-work/t277/t277-all.patch` sha256 `0713952b…`; `git apply --index` (commit `a70b2dc`); 11 files +1264/−82, adds QEMU `0004-hw-arm-xlt-cooperative-smp.patch` |
| QEMU source | extracted tarball `/data3/xlt-work-t279/qemu/qemu-8.2.2` (a symlink to the shared tree fails configure: missing `tests/tcg`); build via `QEMU_WORK_DIR=… ./xlt/qemu/build-xlt.sh` |

Patch application order matters: the SMP patch edits `hw/arm/xltm.c` created by `0001`, so it must be
applied after 0001/0002 and before the QEMU build. Zero rejects, zero fuzz.

## 2. Build

| Artifact | Value |
|---|---|
| `xlt/build/xlt` | sha256 `92269dfc96edd39ec1ff898444fd496af3d64e96d3abc0aa2cb25743114cab7b`, 19.79 s |
| Warnings | 187, all from LLVM 18 headers; 0 non-LLVM (0 from `xlt/src`) |
| `make -C xlt test` | PASS 33/33 (incl. vecdup/vecimm/vecmax and the VM tests) |
| QEMU (clean stack) | 1971/1971 targets; `qemu-system-aarch64` 116,945,688 B sha256 `6ae71cbe…` |
| QEMU (diag rebuilds) | `aecaa31c…`, `4514370f…` — only `hw/arm/xltm.c` fatal prints changed (address/PC/CPU); used solely to locate the stop point, not part of the pass/fail evidence |

## 3. Device / GOP

- `display-selftest.sh` on the combined stack: PASS (640×480 lit 0.340 % → 800×600). The saved
  auto-ramfb shot from code5 is 800×600, 18,405 lit px (3.834 %).
- `smp4-smoke.py --cpus 1/2/4`: PASS at 800×600, 41 distinct rows, burned-row lit fraction 0 in
  all three, first frame 19.2/19.4/19.8 s. `-smp 4` gets a working EDK2 GOP console.
- `-smp 4` EDK2 boot to the UEFI Shell: xlt serial 1,354 B sha256 `8568fa25…`; TCG on the same
  assets also 1,354 B sha256 `8568fa25…` — byte-identical. Both reach the idle `Shell>` prompt and
  time out at the 200 s cap (no input source), so the Shell stage itself is at parity.

## 4. P1 / P2 parity

- P1 suite: PASS.
- P2 5/5 fixtures at `-smp 1` **and** `-smp 4` (xlt vs TCG, byte-identical): mmu 259 B,
  p2-exc 419 B, semihost 19 B (TCG stderr ≡ xlt stdout), irq 316 B, exc-off 26 B. So the SMP
  patch does not perturb the single-vCPU fixture semantics.

## 5. 7G `-smp 4` boot (600 s cap, fresh sparse image + fresh varstore + ESP/XNULOADER payload)

Recipe: `-M xlt -accel xlt -cpu cortex-a76 -smp 4 -m 7G`, pflash `QEMU_EFI_64M.fd` + fresh vars,
ESP `BOOTAA64.EFI`=XNULOADER + `startup.nsh` + payload at `0xF0000000`, `-display none`, QMP
screendump every ~4–5 s, lit-fraction decode. Runner: `/data3/xlt-logs/t279/run7g_smp4.py`.

| t (s) | frame | lit | serial B | note |
|---|---|---|---|---|
| 0.6 | 640×480 | 0.340 % | 0 | EDK2 banner |
| 12.5 | 800×600 | 0.000 % | 78 | GOP mode change |
| 20.8 | 800×600 | 2.332 % | 136 | TianoCore splash |
| 29.5 | 800×600 | 2.537 % | 1,050 | BDS drivers load |
| 37.6 | **1125×2436** | 0.000 % | 3,009 | payload panel taken over |
| 66.3 | 1125×2436 | 0.000 % | 8,132 | HakiOS kernel; `BSD root: md0` |
| ~70.9 | 1125×2436 | 0.000 % | 8,507 | **QEMU exits 70** |

Serial (8,507 B sha256 `674f6180…`) reaches `BSD root: md0, major 1, minor 0`; the last messages
are the `md0/rmd0`/`md1/rmd1` memory devices. CPU enumeration is present
(`GenericARMCPU: cpu 0..3 (phys id 0x0..0x3) registered`, `mcache: 4 CPU(s), 64 bytes CPU cache
line size`) — but the t277 report's marker `GenericARMPE: the slower cores started too: 1
processors running` is **not** reached before the exit. No `panic`, no `launchd`, no home screen.

### Stop point (reproduced 3/3 runs, ~71 s)

The unmodified combined-stack binary exits on its own with

```
xlt: guest MMIO write failed
```

QEMU exit code 70 (`xltm_fatal` in `hw/arm/xltm.c:151`, `address_space_rw` not `MEMTX_OK`).
Two diagnostic rebuilds that only print the faulting access:

```
xlt: guest MMIO write failed addr=0xfffffffbc4ba3a80 size=8 value=0x1
xlt: guest MMIO write failed addr=0xfffffff9b9e27a80 size=8 value=0x1 pc=0xfffffff0072c907c cpu=0
```

- PC `0xfffffff0072c907c` == kernel `_clock_interval_to_deadline` entry
  (`__TEXT_EXEC`; the immediately preceding function is `_delay` at `0xfffffff0072c906c`,
  which tail-branches to `_delay_for_interval`).
- The faulting address is a wild high half-space VA (`…fff9b9e27a80` / `…ffbc4ba3a80`; the two runs
  differ), size 8, value 1. At the function entry the architectural stores are
  `stp x20,x19,[sp,#0x10]` / `stp x29,x30,[sp,#0x20]` — i.e. this looks like a corrupted stack
  pointer (`sp+0x10` landing in that half-space) and/or the engine forwarding an untranslated
  virtual address to the host MMIO path, rather than raising a data abort.
- `-smp 1` controls on the same combined stack: 2/2 runs stalled at 136 B / TianoCore splash
  (`800×600 lit 2.434 %`) for the whole 150 s and 240 s windows — the known slow-load flake class,
  with **no** engine fatal. `smp4-smoke --cpus 1` passes (800×600, 0 burned rows) in 19.2 s, and the
  framebuffer-era `-smp 1` 7G captures (t276) reached `launchd` without an engine fatal. The ~71 s
  wild-MMIO exit is therefore observed only on `-smp 4` (3/3); attribution to the SMP path is
  supported but the `-smp 1` 7G control could not complete its boot this round (flake), so it is not
  a clean A/B yet.

## 6. SMP residual risk (from `xlt/qemu/p2/SMP-PLAN.md`, t277 implementation status)

| Item | State | Impact on the main-screen gate |
|---|---|---|
| per-vCPU `CpuRegs`/PSTATE/SP bank/sysregs/timers/ICC/GICR, PSCI CPU_ON/OFF, SGI router, DT `/cpus` | done | — |
| TTBR0/TLB per-vCPU sharding | **not done** — one shared `JitTlbState`; every TLBI bumps the shared epoch | correct-but-conservative for shared kernel tables; heavy cross-vCPU flushing once userland processes with different TTBR0s run (performance, and any ASID assumption needs auditing) |
| WFE/SEV event semantics | partial — WFE/SEV execute as no-ops; a spinning WFE loop burns its slice | idle/userland wait loops waste the cooperative slice; slows but does not corrupt state |
| Exclusive monitor per-vCPU | **not done** — one thread-local `ExclusiveMonitor` + one global `xlt_excl_active`; cooperative preemption can occur between LDXR and STXR | **main correctness risk for userland**: ticket/spin locks and semaphores in launchd/WindowServer can false-succeed across vCPU switches. Must be fixed before claiming userland parity |
| kHotThreshold per vCPU | not done (one promotion counter per block) | acceptable for the shared block cache |

## 7. Verdict

**FAIL** for the combined gate as stated by t279's acceptance:

| Criterion | Result |
|---|---|
| 1. Patch stack applies cleanly on `2ea6fa6` | **PASS** (0 rejects, 0 fuzz) |
| 2. `-smp 1/2/4` display/GOP smoke, 800×600 | **PASS** (41 distinct rows, 0 burned-row lit) |
| 3. P2 5/5 byte-identical (and `-smp 4`) | **PASS** (259/19/419/316/26 B, both SMP modes) |
| 4. 7G `-smp 4` 600 s, record stop point / enter launchd | **FAIL** — reproducible engine fatal `guest MMIO write failed` at ~71 s (3/3), no `slower cores started`, no userland |
| 5. Regression vs 2ea6fa6 baseline | **INCONCLUSIVE** this round: blocked by F1; the `-smp 1` combined-stack 7G control hit the known slow-load flake (2/2), and the fixtures/P1/P2 did not regress |

Findings:

- **F1 (blocker)** — `-M xlt` `-smp 4` 7G exits 70 at ~70.9 s in `guest MMIO write failed`
  (addr wild VA, size 8, value 1, pc `_clock_interval_to_deadline` entry, cpu 0). 3/3 runs.
  The engine must either inject a data abort for a failed translation or fix the vCPU state that
  corrupts `sp`; do not merge the SMP patch until this is diagnosed.
- **F2** — the t277 marker `slower cores started too: 1 processors running` does not appear before
  the crash, so the earlier "SMP userland" claim is not reproducible on the combined stack yet.
- **F3** — residual SMP gaps (per-vCPU TTBR0/TLB, WFE/SEV, exclusive monitor) are documented in
  SMP-PLAN and are acceptable for the EDK2/GOP gate but are blockers for userland/launchd parity;
  the single global exclusive monitor is the most dangerous of the three.

**Merge recommendation:** ship the framebuffer (`0001`–`0003`) and p37 stack; hold `0004`
(cooperative SMP) and the engine SMP patch until F1 is fixed and a `-smp 4` 7G run reaches at least
the t277 marker set with no engine fatal.

## 8. Artifacts

- Snapshot/build: `/data3/xlt-work/t279/verify`, `/data3/xlt-work/t279/qemu/`.
- Logs/runs: `/data3/xlt-logs/t279/` — `smp4-7g/` (unmodified binary), `smp4-diag/`, `smp4-diag2/`
  (fault addresses/PC), `smp1-control/`, `smp1-control2/`, `p2smp/` (P2 matrix), `shell-{xlt,tcg}.log`,
  `qemu-build.log`, `p2matrix.sh`, `run7g*.py`.
- Serial sha256: smp4 7G `674f6180f5e2e793…` (8,507 B); Shell xlt≡TCG `8568fa25…` (1,354 B).
- Clean combined QEMU sha256 `6ae71cbe…`; diagnostic QEMU `aecaa31c…`/`4514370f…` are scratch only.
