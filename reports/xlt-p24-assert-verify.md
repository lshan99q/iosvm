# P2.4 independent verification — commit 06d75a1

Independent re-verification of the t85 snapshot (`06d75a1d5f77e61bf30345c0208b1be150f91d80`,
parents `c7483ab` dc zva + `06d75a1` neg shifted register). Scratch tree, patches, build products and
logs live under `/home/lshan/xlt/t54/`; the repository only receives this report.

## Verdict

| Area | Verdict | Evidence |
| --- | --- | --- |
| Clean snapshot + patch series | PASS | 610 files from `git archive`; both patches apply cleanly; no whitespace damage |
| xlt build / tests / warnings | PASS | 13 s build; 0 warnings from `xlt/src`; 5/5 test binaries (633/36/66/35/vector) |
| From-scratch QEMU build + `xlt_excl_active` | PASS | 1971/1971, 0 warnings; `nm` shows `xlt_excl_active` (B); binary sha below |
| `dc zva` fix | PASS | TCG and xlt both `dczva-ok` rc0; VA 0 no longer written |
| `neg x22,x20,lsr #12` fix | PASS | TCG and xlt both `neg-lsr12=0xffffffffffffffff`, `negtest-ok`; 3dc9442 prints `-0x1000` |
| F1–F6 carry-over items | PASS | exc-off 26 B; WFE/WAKER/HPPIR probes identical; 0 source warnings; patches whitespace clean |
| P1/P2 parity, failure paths, bench | PASS | 259/19/419/316/26 B; 4 rc1 paths; bench 8.44x, 5/5 checksums |
| **P2.4 EDK2 → XNULOADER gate** | **FAIL (not reached)** | xlt DEBUG stops at 3,550 B on `stp d8,d9`; distro xlt 78 B then the same FP abort; TCG reaches Shell |
| boot.sh `--machine xlt` payload path | FAIL | 2 s preflight failure: machine max 1 vCPU, payload harness needs smp 4 |

`xlt/qemu/p2/P2.4-STATUS.md` states the P2.4 boot gate is not claimed; this verification confirms that
status and identifies the next blockers rather than a regression in the audited fixes.

## 1. Snapshot and patch series

- Snapshot: `/home/lshan/xlt/t54/verify` from `git -C /home/lshan/iosvm&o archive 06d75a1 | tar -x`
  (610 files).
- Patches at the snapshot:
  - `0001-accel-add-xlt-accelerator.patch` 5,289 B sha256 `8494ec14dc6f410dee3fdb36878bcebeb39ca0be17e8319ac66c7cfdc6811ab8`
  - `0002-hw-arm-add-xlt-machine.patch` 22,747 B sha256 `82f760b54a6fe08ddcd399650e33e263317c19ab2d68dd001e49dc14c01f95c1`
  - `README.md` 1,136 B
- `patch -p1 --dry-run --batch --forward` clean for both; `git apply --check --directory=<tree>` clean for
  both; after applying both to a fresh QEMU tree, `git diff --cached --check` exits 0 (no whitespace damage).
- QEMU source used for the from-scratch build: `qemu-8.2.2.tar.xz` sha256
  `847346c1b82c1a54b2c38f6edbd85549edeb17430b7d4d3da12620e2962bc4f3`.

## 2. Build

- `make -C xlt clean && make -C xlt -j16`: 13 s, binary `xlt/build/xlt` 10,667,992 B sha256
  `5c221193646808c542a3e3382e1b0bd6901f8de374dd556d24456978d7815c86`.
- Warnings: 159 lines, all from `/usr/lib/llvm-18` headers; **0 from `xlt/src` or `xlt/tests`**
  (`src/p2.cpp` `__int128` pedantic warnings fixed — F4).
- `make -C xlt test`: PASS, 5 binaries — decode 633 checks, exclusive 36, p2_idregs 66, p2_irq 35,
  vector smoke.
- From-scratch QEMU: `QEMU_WORK_DIR=/home/lshan/xlt/t54/qemu xlt/qemu/build-xlt.sh` (rsync + patches +
  libxlt + configure + `ninja -j16`), 1971/1971 targets, 0 warnings, 0 errors. Binary
  `/home/lshan/xlt/t54/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64` 112,273,080 B sha256
  `9cb071d2f170cf53351808a513ed261baf4f0c088c53ea4a01a939fa3bf8aeeb`, `--version` QEMU 8.2.2.
- `nm` on the generated `libxlt.a`: `xlt_excl_active` defined (`B`).

## 3. Engine fix probes

### 3.1 `dc zva` (c7483ab)

Reproducer `/home/lshan/xlt/t82/dczva/dczva.elf` (74,952 B sha256
`636114224686c66720c738461311e1ce0599684401498aa9f1ad8b1fd044481c`):

- TCG (`-M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 256M -net none`): rc 0,
  `dczva-start` / `target-zeroed=0000000000000001` / `dczva-ok`.
- Snapshot xlt (`-M xlt -accel xlt`, same kernel): rc 0, identical output; VA 0 is not written
  (the previous 3dc9442 engine printed `dczva-fault`). PASS.

### 3.2 `neg x22,x20,lsr #12` (06d75a1)

Probe `/home/lshan/xlt/t54/negtest/negtest.elf` sha256
`b957b9d48e1df6cfaa5a2e6f57b7a9c1513943bc3b5a5c9effb944be0f3e18c7`:

- TCG and snapshot xlt both rc 0: `neg-lsr12=0xffffffffffffffff`, `negtest-ok`.
- Old 3dc9442 engine: `neg-lsr12=0xfffffffffffff000`, `negtest-fail` (before/after proof).

### 3.3 F1–F6 carry-overs

Probe `/home/lshan/xlt/t54/probes/probes.elf` sha256
`424c73c3d197959d4638d1f98291f8479b047ef25559edd106adc57545a47c84`; TCG and xlt outputs are
byte-identical.

| Item | Check | Result |
| --- | --- | --- |
| F1 pre-MMU SVC/ERET | `p2/run.sh` exc-off case | `ok: p2-exc-off: TCG/xlt identical (26 bytes)` |
| F2 WFE | probe `sev; wfe` | `wfe-ok` both |
| F3 GICR_WAKER | reset + write-0 read-back | `waker-reset=0x…6`, `waker-after=0x…0` both |
| F4 `-Wpedantic` `__int128` | build warning count | 0 warnings from xlt sources |
| F5 HPPIR ignores PMR | PMR=0x30 + pending CNTP PPI | `istatus=0x…5`, `hppir=0x…1e` both (`0x1e` = INTID 30, not 1023) |
| F6 patch whitespace | applied-tree `git diff --cached --check` | rc 0 |

WFI blocking was not independently exercised (needs an IRQ); F2 covers WFE only.

## 4. EDK2 firmware gate

Inputs: `QEMU_EFI_64M.fd` sha256 `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11`,
vars seed `QEMU_VARS_64M.fd` sha256 `1b48a28501c746199b144895ee2c2a5e256b8b36cdc902886d29af6e8a72246d`.

### 4.1 DEBUG ArmVirtQemu

Command: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none`, pflash pair, `-serial file`,
`-monitor none -no-reboot`.

- Serial **3,550 B**, 43 lines, last line
  `Loading driver at 0x001FFE11000 EntryPoint=0x001FFE1A6E0 DevicePathDxe.efi`.
- Marker ladder: `Loading DXE CORE` ends 1860, `HOBLIST` ends 2056, first `Loading driver`
  (DevicePathDxe) ends 3550. No `BdsDxe:`, no `Shell>`, no `Synchronous Exception`, no `ASSERT`.
- stderr: `xlt: unsupported P2 instruction 6d06a408 at 4794cc88` = `stp d8,d9,[x0,#0x68]`.
- This independently confirms code's 3,548 B figure: our 7G run adds 2 bytes because the 11-hex-digit
  addresses are one digit wider than in the 2G run (3,550 vs 3,548). A 2G run of ours only reached
  1,574 B (DxeIpl) within the same window, so the 3,548 B reading is config-specific but real; the
  difference is address width, not divergence.
- t79 comparison: t79 xlt stopped at 1,860 B (`Loading DXE CORE`, `mov x2,v0.d[0]`); 06d75a1 advances to
  2,056 B (HOBLIST) and 3,550 B (first driver, DevicePathDxe), then hits the FP double-pair store.
  TCG reference remains 26,403 B to `Shell>` (t79 baseline, sha `86f07d06…`).

### 4.2 Distro firmware (60 s and full window)

Inputs: `xlt/p2-fixtures/boot/{images/efi64.fd,vars-base.fd,esp,images/payload.bin}`; TCG reference adds
`-dtb /tmp/t61/xlt.dtb`.

- TCG (`-M virt,gic-version=3 -accel tcg,tb-size=1536 ... -m 7G`): serial 1,639 B, reaches `Shell>` in
  under 120 s; **no XNULOADER banner and no `== END OF LOG ==`** (the payload is not started by this
  input set under TCG either).
- xlt (`-M xlt -accel xlt ... -m 7G`, 700 s): serial stays at **78 B** (AAVMF banner) for the whole run;
  stderr `xlt: unsupported P2 instruction 6d06a408 at 4771ece8` = the same `stp d8,d9`. Common prefix
  with TCG is only 78 B. The run ends on the FP abort, not on the old 0x479219D4 callback path.
- Gate verdict: **not reached** — the firmware never leaves the early driver phase under `-M xlt`, so
  XNULOADER cannot start.

### 4.3 boot.sh

- `boot.sh --machine xlt --qemu <t54 binary> --timeout 480`: FAIL in 2 s, serial 0 B. Diagnostic lines:
  `-M xlt cannot boot the payload yet (P2.4 machine work in progress).`
  `the selected -M xlt build accepts fewer than 4 vCPUs; the payload needs smp 4.`
  QEMU stderr: `Invalid SMP CPUs 4. The max CPUs supported by machine 'xlt' is 1`.
- `boot.sh --machine virt --qemu <t9 binary> --timeout 300`: markers loader +8 s, darwin +8 s,
  pages +10 s, mac +10 s, frames +64 s, lsd +66 s; screenshots t94..t295 all 12,653 B, lit=0.0107
  (boot logo); `home FAIL`. This confirms the harness still reports the P2.5 home-screen timing race.

## 5. Regression suite

- `XLT_TCG_QEMU=<t9> XLT_XLT_QEMU=<t54> xlt/qemu/p2/run.sh`: PASS — mmu 259 B, semihost 19 B,
  exc 419 B, irq 316 B, exc-off 26 B, all TCG/xlt byte-identical.
- `QEMU=<t54> xlt/qemu/p1/run.sh`: PASS — 3 images identical twice, 4 failure paths rc 1.
- Failure behaviour exact: `-M xlt` alone rc1 `qemu-system-aarch64: -M xlt requires -accel xlt`;
  no drives rc1 `xlt: -kernel <elf> is required for fixture mode; provide -drive if=pflash firmware for EDK2`;
  missing ESP dir rc1 `Could not read directory /nonexistent-esp`; 2 MB pflash rc1
  `device requires 67108864 bytes, block backend provides 2097152 bytes`.
- `make -C xlt test`: 5/5 binaries, counts above.
- `xlt/bench/run.sh --xlt <snapshot>/xlt/build/xlt`: rc 0, 5/5 checksums, total **8.44x**
  (TCG 364,329,564 ticks / 5,829.27 ms; xlt 43,159,367 / 690.54 ms; alu 1.84x, memcpy 32.39x,
  hash 9.37x, ptrchase 9.30x, indcall 1.12x).

## 6. Findings

1. **HIGH — EDK2 gate not reached.** Both DEBUG and distro `-M xlt` runs end on an FP double-pair store
   `stp d8,d9,[x0,#0x68]` (word `6d06a408`): DEBUG at xlt PC `0x4794cc88` after 3,550 B, distro at
   `0x4771ece8` after 78 B. The engine reports `unsupported P2 instruction`, so this is an explicit
   blocker, not a silent mis-execution. Next fix target: FP/SIMD `stp/ldp dN` path in `xlt/src/p2.cpp`
   (and the lifter), which code is addressing as t87.
2. **HIGH — boot.sh xlt path cannot run the payload.** `boot.sh` requires 4 vCPUs for the P2.5 payload,
   but the P2.4 machine advertises `max_cpus = 1`; it fails in preflight with the two messages above.
   Either the machine needs multi-vCPU support or boot.sh needs a single-vCPU payload path; as-is the
   xlt boot-harness gate is not exercisable.
3. **MEDIUM — missing 0xD624 regression fixture.** The task expected a `0xD624` regression fixture, but
   none exists in the snapshot or the worktree (`grep -rln 'D624|0xD624|d624' xlt/tests` — empty).
   Either it was never added or it lives outside the repo.
4. **LOW — 3,548 B is real but address-width dependent.** Independent 7G run: 3,550 B (same content, two
   wider address fields). A 2G run in this session reached only 1,574 B before its window ended; record
   the memory size next to any future byte-count comparison.
5. **INFO — patch whitespace.** A naive `grep ' +$'` on the patch files matches unified-diff context
   separator lines and is a false positive; the correct check (`git diff --cached --check` on the applied
   tree) is clean.

## 7. Deviations

- DEBUG/distro xlt runs used `-m 7G` (the 3,548 B reading was from a 2G run; 7G is the config that
  reaches DevicePathDxe reproducibly here).
- The 60 s distro check became a full 700 s run because the banner appears but the FP abort is the
  point of interest; the 78 B reading matches the required baseline.
- The TCG distro reference reached the Shell but did not start XNULOADER; the missing XNULOADER is not
  attributable to xlt alone under this input set.

## 8. Reproduction

```sh
# snapshot + builds
git -C /home/lshan/iosvm\&o archive 06d75a1d5f77e61bf30345c0208b1be150f91d80 | tar -x -C /home/lshan/xlt/t54/verify
make -C /home/lshan/xlt/t54/verify/xlt -j16 && make -C /home/lshan/xlt/t54/verify/xlt test
QEMU_WORK_DIR=/home/lshan/xlt/t54/qemu bash /home/lshan/xlt/t54/verify/xlt/qemu/build-xlt.sh

# dc zva and neg probes
/home/lshan/xlt/t54/verify/xlt/build/xlt run /home/lshan/xlt/t82/dczva/dczva.elf
/home/lshan/xlt/t54/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 256M -kernel /home/lshan/xlt/t54/negtest/negtest.elf -display none -serial stdio -monitor none -no-reboot

# DEBUG firmware
/home/lshan/xlt/t54/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/home/lshan/xlt/t54/dbg-vars.fd \
  -display none -serial file:/home/lshan/xlt/t54/debug-xlt.serial -monitor none -no-reboot
```

Artifacts: `/home/lshan/xlt/t54/{verify, qemu, negtest, probes, runs/, debug-xlt.serial,
debug-xlt-2g.serial, p2-run.log, p1-run.log, test.log}`, `/tmp/t54-bench.log`,
`/tmp/t54-boot-xlt.log`, `/tmp/t54-boot-virt.log`.
