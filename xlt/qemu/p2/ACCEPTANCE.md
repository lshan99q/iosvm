# P2.5 acceptance: booting the real payload on `-M xlt -accel xlt`

This is the checklist a verifier follows to accept — or reject — the first boot of the real
payload (EDK2 → xnuloader → XNU → SpringBoard) on the custom machine. It is derived from
[PLAN.md](PLAN.md) §5, [MACHINE-SPEC.md](MACHINE-SPEC.md) and [FDT-NOTES.md](FDT-NOTES.md); it
does not add requirements, it makes the existing ones runnable and evidence-producing.

Scope: P2.5 only. P2.4 uses the marker-scoped gate in the next section: at least three fresh
`-M xlt` 7G boots, each reaching `pmap_startup` or a later kernel marker with no engine trap up to
and including that marker; traps after the marker are P2.5 backlog, not a P2.4 failure. A first
`Darwin Kernel Version` serial line without a trap proves the payload kernel runs, but it is a
conditional milestone, not acceptance; `== XNULOADER v3 ==` is a checkpoint, not the gate.
Performance is P3 and is not part of this gate. P2.3's interrupt/timer oracles are regression inputs
here, not part of this acceptance.

## P2.4 gate: marker-scoped engine traps

The P2.4 gate is scoped to the boot boundary it actually owns (EDK2 → XNULOADER → early kernel),
not to a full XNU boot. Requiring a whole run with zero engine traps would demand coverage of every
code path the kernel takes after bring-up, which is P2.5/P3 work.

| Clause | Requirement |
|---|---|
| Runs | at least **3 fresh `-M xlt` 7G boots** under the documented recipe, variable store copied from a stopped QEMU |
| Marker | each run reaches `pmap_startup` **or a later kernel marker** |
| Pre-marker traps | **none** — an unsupported instruction, bad PC or alignment fault before or at the marker fails the gate |
| Post-marker traps | recorded on the **P2.5 backlog** table (PC, instruction, time); they do **not** fail P2.4 |
| Flakes | type and ratio recorded; a pre-marker flake (BDS/DXE assert, wild PC) does not count toward the three runs — retry |
| Old wording | `== XNULOADER v3 ==` is a checkpoint, and the first `Darwin Kernel Version` line is only a conditional milestone |

The engine now carries the payload past the P2.4 marker to PID1: on `09e11aa` three fresh 7G
runs reach `BSD root: md0` → `hakios: exec pid=1 /sbin/launchd` and then the TCG-identical
`panic(errno 8 @kern_exec.c:7161)` (t275;
[`reports/xlt-p37-verify.md`](../../../reports/xlt-p37-verify.md)). That is P2.5 evidence, not P2.4
acceptance. What the home-screen gate still needs is the payload/userland handover (SpringBoard)
with the SMP + framebuffer path; until then marker 5 (`home-screen screendump`) is not reachable and
no acceptance run is attempted. The engine stops that preceded it (`casp x0,x1,x0,x1,[x8]` at
kernel `+0x2FA918` and the earlier ladder entries) are passed; see
[P2.4-STATUS.md](P2.4-STATUS.md).

The SMP scaffolding (`e76bdad`…`a30c3c8`, docs `870d680`) is on `main`: `-smp 1` EDK2 reaches
`Shell>` at 512M/1G/2G (1,354 B), 7G `-smp 1` reaches launchd errno 8 in 108.7–116 s, and
`-smp 2/4` do not regress (t296). The acceptance recipe stays **7G `-smp 1`**; the four-vCPU 7G
path stops at `BSD root: md0` and then panics in XNU's own scheduler checks (t286), so no
home-screen acceptance run is attempted. The EL1t demand-fault retry (`491b1f7`, t331; oracle
t332; verified t333) is on its branch, not in the merged `5f60c1b`; that tree was cleanly
re-verified in t349 as 1 PASS (107 s, serial 34,497 B `fffab2f4…`) plus one flake (127 B) at the
same TCG-identical launchd errno-8 panic. The distro AAVMF baseline moved from the old 78 B
banner stall to the built-in Shell: **1,354 B** sha256
`df7c6c32…` on t333 and `d476c2f9…` on the seed-dependent t349 run, rc 124 (`BdsDxe: loading Boot0001 "EFI Internal Shell"`); 78 B is no longer
reachable. `-smp 4` still early-stops at ~10.9–11.4 kB (~30 s).

## 0. What "accepted" means

All of the following, on one machine, with one command line and a fresh variable store:

1. the serial anchors (loader, kernel banner, VM up, `frames in`) appear in the same order as
   the TCG baseline;
2. a screenshot of the guest frame is byte-identical (sha256) to the TCG capture;
3. the image md5 list is unchanged;
4. cold boot wall time is ≤ the TCG baseline, same host load, median of three runs;
5. zero guest panics, zero QEMU assertions/aborts, with the same vCPU count as the baseline it is
   compared against (the captured HomeScreen baseline is `-smp 4`; see the vCPU-count caveat in §1).

Anything else — frame rate, cache behaviour, SMP — is reported but not gated until P3/P4.

## 1. Boot markers and expected serial lines

The HomeScreen marker set comes from exp's captured baseline
([`BOOT-BASELINE.md`](BOOT-BASELINE.md) §5, run6). It supersedes the five M0 smoke markers in
`tools/qemu-open.sh:166-174`
(`== XNULOADER v3 ==`, `Darwin Kernel Version`, `vm_page_bootstrap`,
`MAC Framework successfully`, `initproc failed to start`): those stay useful for a run that never
reaches userspace, but `initproc failed to start` is the *expected* launchd panic for a payload
without user space and says nothing about HomeScreen readiness.

| # | Marker | Emitted by | Meaning | run6 time |
|---|---|---|---|---|
| 1 | `== XNULOADER v3 ==` | xnuloader | firmware ran the ESP's `BOOTAA64.EFI` and the loader started | 8 s |
| 2 | `Darwin Kernel Version` | XNU | the loader built `boot_args`, jumped, and the kernel's early console is up | 10 s |
| 3 | `vm_page_bootstrap` | XNU | kernel memory management initialised | 10 s |
| 4 | `MiniIOMobileFramebuffer` … `frames in` | XNU display driver | framebuffer alive and presenting (example `3 frames in 297524 ms`) | 346.15 s |
| 5 | home-screen screendump | guest UI | 1,125×2,436, lit-pixel fraction ≥ 0.5%, sha256 equal to the baseline capture | 486.96 s |

For a full P2.5 diff, the log must additionally contain the EDK2 and loader preamble in the same
order as the baseline. Expected sequence, from QEMU start:

```text
UEFI firmware (version ... )          # EDK2 banner on the PL011
BdsDxe: loading Boot....              # boot manager selects the ESP's BOOTAA64.EFI
BdsDxe: starting ...                  # (a fresh vars store discovers \EFI\BOOT\BOOTAA64.EFI)
<loader output, begins == XNULOADER v3 ==>
<Darwin banner, then the kernel's boot lines>
```

The exact text between those anchors is not part of the gate; the anchors and their order are.
Keep the baseline log under `reports/` (or the harness's `logs/`) and diff against it with the
anchor script below rather than eyeballing.

```sh
# serial anchors, in order; exits 0 only if all four appear and are ordered.
# Marker 5 is the screendump check in section 2, not a serial line.
last=0
for m in "== XNULOADER v3 ==" "Darwin Kernel Version" "vm_page_bootstrap" "frames in"; do
  n=$(grep -cF -- "$m" "$LOG")
  [ "$n" -ge 1 ] || { echo "MISSING: $m"; exit 1; }
  ln=$(grep -nF -- "$m" "$LOG" | head -1 | cut -d: -f1)
  [ "$ln" -gt "$last" ] || { echo "OUT OF ORDER: $m"; exit 1; }
  last=$ln
done
echo "serial anchors: 4/4 in order; now do the screenshot gate"
```

**Baseline captured.** The canonical reference is now [`BOOT-BASELINE.md`](BOOT-BASELINE.md)
(repo copy of exp's capture; the scratch directory is not needed to reproduce it). Reference run
`run6` reached the home screen **486.96 s** after QEMU launch on the documented 4-vCPU recipe
(`-smp 4 -m 12G -accel tcg,tb-size=1536`, EDK2 2024.02 pflash pair, vvfat ESP, `-device loader`
payload at `0xF0000000`, `cpus=4 fb_beat=0`, `loader_return_after=1440`). Serial log: 627,800 B /
5,314 lines, sha256 `1ba31f2a7bcffcfad5566cacd0cffbdac213541a23cdfc1e06fa18034c578790`.
Screenshot `home-screen-run6.png`: 1,125×2,436, 322,078 B, sha256
`08fd041d5a87a2cebeca2eb98ac52a9b9c43623a562427163140887bba5186b3`, lit fraction 0.4339. Marker
times: loader 8 s, `Darwin Kernel Version` 10 s, `vm_page_bootstrap` 10 s, first `frames in`
346.15 s, home screen 486.96 s; host load 2.88 → 7.43.

**Caveats carried from the capture.** (i) A single run is not evidence: the HomeScreen timing race
is real (documented at ~40 % of boots; 3 of the 6 capture attempts lost it at spinner/black), so
acceptance uses the **median of three** `-M xlt` runs and records every attempt. (ii) A screenshot
passes only if it is at least 30,000 bytes **and** has a lit-pixel fraction ≥ 0.5 % — a black frame
with dither noise reached 67,975 B and still failed. (iii) The captured TCG side is still one
passing run (`run6`); the pair must be re-measured TCG-vs-xlt on the same host and load band, and
two more good TCG runs are owed before the TCG median itself is trustworthy.

### Timing measurement

Wall clock from `qemu-system-aarch64` start to the moment the last marker is flushed (or to the
screenshot, whichever the team standardises). Record `uptime`/load average for each run. Use the
median of three; a single run is not a measurement on a shared host.

| Metric | TCG baseline (run6) | P2.5 requirement |
|---|---|---|
| cold boot to the home-screen capture | 486.96 s (8.1 min), 4 vCPU, `-m 12G`, `tb-size=1536`, load 2.88 → 7.43 | ≤ 486.96 s, median of 3, same load band |
| stretch target | — | < 50 % of baseline (≤ 244 s) |
| boot to the loader marker | 8 s (`== XNULOADER v3 ==`) | record paired; isolates firmware+loader cost |
| kernel banner / VM up | 10 s / 10 s | record paired |
| first `frames in` (display alive) | 346.15 s | record paired; the long pole after userspace starts |
| steady-state fps (reported, not gated) | 13.9 fps / 75 ms at load 5.5–8; 11.7 fps / 87 ms at load 10–15.5 | report fps; the gate is zero panics (fps targets and frame pacing are P3) |

Because the race is timing-based, a failing run must be reported (with its screenshot and serial
tail), not silently retried: "three attempts, one home screen" is a useful result, "one attempt,
success" is not.

**vCPU-count caveat.** The captured HomeScreen baseline uses `-smp 4` (`cpus=4` in the guest
command line); the single-vCPU probe only reached the boot logo, and HakiOS expects four processor
entries (with one it runs its clock about 8× slow). The parity run must therefore use the same
vCPU count and device set as the baseline it is compared against (§0 item 5). MACHINE-SPEC
§TODO(vCPU count) scopes the two honest options (cooperative time-sliced 4-vCPU engine on one host
thread first; real parallel engine threads in P3). TODO(p25-smp): captain/exp re-decision; the rest
of this checklist is independent of that choice.

The TCG baseline must be re-measured on the same host and load band as the `-M xlt` run; the
recorded 8 min is the reference, not a substitute for a paired run. Record the kernel's own
timestamps too (`[ <sec> ]:` lines) so the comparison does not depend on host scheduling.

## 2. Screenshot and scanout parity

Two capture modes exist and they mean different things:

* **Serial-only acceptance (`-display none`)** — still the mode for the four serial anchors and
  boot time; it cannot check the frame.
* **ramfb mode (`-display none` + the machine's own `ramfb`, optionally `-device ramfb`)** — the
  mode P2.5 needs for screenshot parity. `-M xlt` creates fw_cfg with DMA *and* publishes the
  `qemu,fw-cfg-mmio` DT node the firmware's fw_cfg client needs, and instantiates `ramfb` by
  default (MACHINE-SPEC §3, patches/0003); without the node `QemuRamfbDxe` never writes `etc/ramfb`
  and every capture is the 640×480 placeholder. With the node it exposes a GOP and the loader
  repoints it at 1125×2436 XR24. The QMP capture has exactly the guest-programmed *panel* size — QEMU does not
  scale — so a different panel resolution is not comparable and must not be substituted. (The
  750×1624 size seen in the guest GL path is a separate IOSurface that the guest composites into
  the panel; it is P3 context, not an alternative capture size — see MACHINE-SPEC §10.4.)

Capture with the existing harness, not by hand:

```sh
# start QEMU with a monitor socket (the run-darwin recipe uses -monitor tcp:127.0.0.1:4444+10n)
qemu-system-aarch64 ... -monitor tcp:127.0.0.1:4454,server,nowait ...
tools/screendump.sh -o shots/xlt-p25.png --ppm /tmp
```

**Parity definition.** Byte-for-byte: same PNG dimensions, same pixel bytes, same sha256 as the
TCG capture taken from the same guest state (same marker crossed, same wait time). This is the
gate; the repo has done screenshot sha256 equivalence before (docs/handover.md). A semantic check
(same size, identical non-black pixel fraction within 0.1%, mean absolute difference < 1 LSB) is a
*diagnostic* for narrowing a diff, never a substitute for the byte comparison.

Before capturing, verify the scanout path: the loader must not print `no display`, and the first
QMP `screendump` must not still be the 640×480 placeholder. The cheap way is
`p2/display-selftest.sh`, which boots EDK2 alone and requires an 800×600+ frame with >=1% lit
pixels. If either check fails, the frame is black or stale and parity is meaningless.

## 3. Device checklist

Each row is a thing the machine must have for the payload; "verify" is the observable that proves
it on a real run.

| Device | Address / IRQ | Verify |
|---|---|---|
| pflash code bank | `0x0`, 64 MiB, 256 KiB sectors | EDK2 banner appears at all; without it the CPU executes nothing |
| pflash vars bank | `0x04000000`, 64 MiB | EDK2 boot menu stores/keeps a boot entry; a second boot with the same vars file skips rediscovery |
| GICv3 distributor | `0x08000000` + 64 KiB | firmware proceeds past `ArmGicDxe`; no GIC assert |
| GICv3 redistributor | `0x080A0000` + 128 KiB per vCPU | ICC_* sysregs present; `ArmGicArchLib` does not error; with four vCPUs the frame grows to 0x80000 (`0x080A0000–0x080A7FFF`) |
| GICv3 ITS (delta vs `virt`) | `0x08080000` + 128 KiB on `virt` | **not provided by `-M xlt` in P2.4**; EDK2 boots without it (FDT-NOTES §4 removed `/its`). Only needed for MSI/PCIe; treat as a P2.5+ risk, not a P2.4 gate |
| PL031 RTC (delta vs `virt`) | `0x09010000` + 4 KiB on `virt` | **not provided by `-M xlt`**; optional — add only if a boot stage stalls on RTC/date access (EDK2 falls back to the generic timer) |
| PL011 | `0x09000000`, SPI 1 → INTID 33 | all serial output; RX needed only when the guest reads input |
| generic timer | INTIDs 27/30 delivered at EL1; 26/29 appear in the DT for the firmware | XNU's timer calibration and the `[ <sec> ]:` timestamps advance |
| virtio-mmio ESP | `0x0A000000 + 0x200*i`, SPI 16+i → INTID 48+i | `FS0:` in EDK2's mapping table, then `BOOTAA64.EFI` starts |
| payload loader | RAM at `0xF0000000` | loader finds the `XNUP` payload; without it prints its "no payload" error |
| fw_cfg + ramfb | `0x09020000`, fw_cfg DMA | GOP installed, `-device ramfb` window shows the frame, screenshot non-black |
| virtio tablet + keyboard | virtio-mmio slots, SPI 16+i → INTID 48+i | the guest accepts input through the virtio input devices (QMP `input-send-event` reaches SpringBoard); the frame still comes up without them — hypothesis, verify at the first full boot |
| PSCI (HVC) | n/a | reset/shutdown behave; no `unknown PSCI` panic |

The IRQ numbers are the DT values from MACHINE-SPEC §2; the GIC's internal line indices differ and
are not what this checklist verifies.

## 4. Regression gate (run before declaring P2.5)

All of these must pass on the candidate build, in this order:

| Check | Command | Expected |
|---|---|---|
| M1 engine | `make -C xlt clean && make -C xlt && make -C xlt test` | build ok; `decode_test: 481 checks passed` + `p2_irq_test: 26 checks passed`; no new warnings |
| M1 benchmark | `xlt/bench/build.sh`, `xlt/bench/run.sh` | 5/5 checksums, overall `10.04×` on the P2.3 tree (spread 9.46–10.04× across runs) |
| P1 accelerator | `xlt/qemu/p1/run.sh` | `run.sh: PASS`; fixtures `xlt-p1-fixture*` byte-identical |
| P2.1 MMU | `xlt/qemu/p2/run.sh` | `p2-mmu: TCG/xlt identical (259 bytes)` |
| P2.1 semihosting | same | `p2-semihost: ... (19 bytes)` |
| P2.2 exceptions | same | `p2-exc: ... (419 bytes)`, sha256 `b9eef314…` for the xlt output too |
| P2.3 oracles | `xlt/qemu/p2/run.sh` | `p2-irq: ... (316 bytes)`, sha256 `f1c4aa2156c36d3da84d00f391a4a7a7ec17c5beed96e81e671c58fc53006893`; TCG uses `-M virt,gic-version=3` |
| distro AAVMF (EDK2-only) | one `-M xlt` 7G `-smp 1` run with the AAVMF pflash pair | reaches the built-in Shell; serial **1,354 B** sha256 `df7c6c32…` (t333) / `d476c2f9…` (t349, seed-dependent) (rc 124, `BdsDxe: loading Boot0001 "EFI Internal Shell"`); the pre-EL1t-fix 78 B banner stall is no longer reachable |
| P2.6 SMP display | `xlt/qemu/p2/smp4-smoke.py --cpus 4` | `PASS cpus=4 800x600 with <n> distinct rows` within 120 s on a fresh vars copy; `-smp 4` serial reaches the UEFI shell |
| fixtures under `-M xlt` | p1 + p2 runs | exit 0, no QEMU assertion, `-M xlt` alone still rc 1 |
| provenance | `python3 tools/provenance-check.py --root .` | clean on tracked files; no new SPDX gaps |
| links | `python3 tools/check-links.py` | no new FAIL lines from touched files (repo baseline is already red) |
| formatting | `clang-format --dry-run --Werror` on changed C/C++, `bash -n` on changed scripts | clean |

If any oracle changes, the acceptance entry is "no": fix the engine's behaviour, do not update the
oracle to match, unless the oracle itself is being corrected — then record old/new bytes and the
reason in the report.

## 5. Failure triage

Symptom → first suspicion → first check. This table assumes the `-M xlt` machine from
MACHINE-SPEC and the virtio-mmio ESP (MACHINE-SPEC §8).

| Symptom | Likely cause | Check |
|---|---|---|
| No serial output at all | PL011 not wired to the chardev, wrong PC, or the guest never starts | QEMU starts? any output on `-serial stdio`? PC/exception dump from the accel |
| EDK2 banner then hang with no further output | DTB missing/invalid at `0x40000000`; EDK2 asserts on `fdt_check_header` | dump the first 64 KiB of RAM at `0x40000000`; compare `fdt_totalsize`; check the FDT magic |
| EDK2 runs, then `Shell>` with `map: No mapping found` | ESP not virtio-mmio, or `/virtio_mmio` nodes missing/mismatched | the DT node regs vs the transport addresses; the `-device virtio-blk-device` form |
| EDK2 sees no boot option with a fresh vars file | ESP has no `\EFI\BOOT\BOOTAA64.EFI` | list the ESP contents; the loader copy step |
| EDK2 boots an old entry or falls back to the Shell with a reused vars file | stale NVRAM boot order | refresh `AAVMF_VARS.fd`; never reuse across device-topology changes |
| `XNULOADER` never appears but the ESP is found | wrong file on the ESP (not the loader) or a loader crash | compare the ESP's `BOOTAA64.EFI` sha256 with the loader build |
| Loader prints a payload/`XNUP` error | payload absent at `0xF0000000`, or RAM does not cover `0xF0000000` | `-m` size; the `-device loader,...,addr=` value; RAM end ≥ `0xF0000000` |
| Kernel banner then panic with an ESR/ELR dump | an unimplemented instruction or a wrong syndrome/vector | map the ESR/EC to ARM-DETAILS §2; check the faulting instruction against the lifter's coverage |
| Kernel boots, then hangs before `initproc` | timer/IRQ not delivered, or PSCI CPU_ON mismatch | PPI 27/30 delivery, DAIF state, the loader's `psci-method`, the HVC answers in MACHINE-SPEC §6 |
| QEMU aborts/asserts during boot | machine bug (e.g. ROM/MMIO overlap, pflash aliases, buffer overrun) | QEMU's stderr and the assertion line; reproduce with `-d guest_errors,int` |
| Display black or stale | ramfb/fw_cfg missing, or GOP absent | loader's `no display` line; fw_cfg DMA enabled; `-device ramfb` present |
| Boot time ≫ TCG | unbounded engine loop, missing fast path, or a trap storm | slice timing/exit counters; compare with the P2.4 profiling run |

Record the symptom, the first failing marker and the evidence in the report; "it hangs" is not a
finding.

## 6. Reproduction and evidence

The single 12G capture is [`xlt12g-capture.sh`](xlt12g-capture.sh) (Stage 0, 2026-12-10). It
pins the reference capture's vCPU count and device set ([`BOOT-BASELINE.md`](BOOT-BASELINE.md) §3):
four vCPUs, EDK2 2024.02 pflash pair, vvfat ESP, `-device loader` payload at `0xF0000000`,
12 GiB file-backed RAM, `-device ramfb`, and a fresh vars store. Substitute the payload paths used
by the build and run it from the repository:

```sh
bash xlt/qemu/p2/xlt12g-capture.sh --smp 4 --timeout 1800 --out /data3/xlt-logs/<label> \
  --label <label> --qemu <build>/qemu-system-aarch64 --assets <assets-dir> --ram <12G-image>
```

The script polls `serial.log` for the marker ladder, takes QMP `screendump` frames every 30 s after
the first frame, and applies one home rule: `frames in .* ms` **and** a 1,125×2,436 image with
`lit >= 0.30` (lit is the share of pixels with max(R,G,B) > 32). Exit 0 means home, 1 means the boot
ran but did not reach home (panic/timeout included), 2 is configuration/usage. `--smp 1` is a
diagnostic; `--dry-run` prints the command without running.

The vCPU count is part of the acceptance, not a convenience: the home reference used `-smp 4`
(`cpus=4` in the payload). The machine now implements four vCPUs (per-vCPU MPIDR, t352/t357), but
xlt has not reached home: 12G `-smp 1` panics in the launchd exec path (`ipc_entry.c:247`) and
`-smp 4` nested-panics before launchd (`IOKitBSDInit.cpp:1042`), both TCG-reproduced (t351). A
run without the home rule is diagnostic and must not be reported as a P2.5 pass.

Evidence to attach to the acceptance report:

* `git rev-parse HEAD`, the two patch files' sha256, and the QEMU binary's size/sha256;
* the full serial log, plus the marker script's output (`== XNULOADER v3 ==`, `Darwin Kernel
  Version`, `vm_page_bootstrap`, `frames in`), and a diff against [`BOOT-BASELINE.md`](BOOT-BASELINE.md);
* paired TCG and xlt timings (three runs each) with load averages, against the TCG homes
  (+817 s `-smp 4`, +1,260 s `-smp 1`, t341);
* the TCG and xlt screenshots (or their sha256s) and the dimensions; the reference homes are
  `3c66619e…` (301,855 B, lit 0.4320, `-smp 4`) and `ffe609ff…` (308,329 B, lit 0.4275,
  `-smp 1`), each 1,125×2,436; an xlt capture must show the `frames` marker and `lit ≥ 0.30`
  (the current xlt ramfb shots reach only 0.0985/0.0024);
* the image md5 list before/after (unchanged expected);
* the regression table from §4 with pass/fail per row;
* any deviation from MACHINE-SPEC/FDT-NOTES, with the observed behaviour that justified it.

## 7. Sign-off

| Item | Owner | Result |
|---|---|---|
| machine + devices per MACHINE-SPEC | code | ☐ |
| markers 5/5 in order | verifier | ☐ |
| boot time ≤ TCG (median 3, same load) | verifier | ☐ |
| screenshot sha256 equal | verifier | ☐ |
| image md5 unchanged | verifier | ☐ |
| regression gate §4 green | verifier | ☐ |
| evidence attached per §6 | verifier | ☐ |

Verdict is PASS only when every box is ticked; otherwise it is a documented blocker with the
triage row that applies and the next experiment.
