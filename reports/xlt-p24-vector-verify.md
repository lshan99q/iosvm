# Verification: P2.4 vector dup/extract/movi slice (t80, 3dc9442)

Status: **PASS** for the committed vector slice and the from-scratch QEMU build (`build-xlt.sh` F1).
The known next blocker (data abort at `0x4794CE08`) is reproduced exactly and is not a regression.
Task t81, attempt `55d89b0e-5ace-489b-a455-96ff41bebdc6`.

## 0. Commit verified

`3dc94422f379bcdce61a5c30de886d3d5d4b7b56` — `feat(xlt): add vector dup, extract and movi support`,
author/committer lshan99q, 8 files +212/−12:
`xlt/qemu/build-xlt.sh` +1/−1, `xlt/qemu/p2/run.sh` +3/−1, `xlt/src/decode.cpp` +81,
`xlt/src/lift.cpp` +37, `xlt/src/p2.cpp` +39, `xlt/src/xlt_insn.h` +9/−4,
`xlt/src/libxlt.cpp` +6/−4 (format only), `xlt/tests/decode_test.cpp` +37/−3.
Snapshot: `git archive 3dc9442 | tar -x -C /home/lshan/xlt/t81-verify` (clean; shared-worktree
t49/SMP WIP and reports excluded, exactly as committed).

## 1. Build and tests (clean snapshot)

```sh
make -C xlt clean && make -C xlt -j16      # rc 0
make -C xlt test                            # rc 0
```

- xlt binary: `/home/lshan/xlt/t81-verify/xlt/build/xlt`, 10,668,336 B,
  sha256 `bf92450f5f0f72834ff62debad40c54db2279cb35a4cccb0437b5afa38ea48bf`.
- Warning lines: 159 total, all from `/usr/lib/llvm-18` headers, **0** from `xlt/src` or
  `xlt/tests` (`/tmp/t81-xlt-build.log`).
- Tests: `decode_test 633`, `exclusive_test 36`, `p2_idregs_test 66`, `p2_irq_test 35`,
  `tests/vec_engine_test` (q load/store smoke) — 5 test binaries, "xlt tests: pass".
  (`decode_test` went 613→633 with the new vector cases, matching the t80 claim.)

## 2. Repo gates on the commit

| Check | Result |
| --- | --- |
| `git show --check 3dc9442` | rc 0 |
| `clang-format-18 --dry-run --Werror` on committed xlt/src + xlt/tests files | rc 0 |
| `python3 tools/provenance-check.py --root .` | clean (612 tracked files) |
| `python3 tools/check-links.py` | 57 problems over 408 refs (pre-existing baseline) |
| binaries in commit | none (diffstat is source/tests only) |

## 3. From-scratch QEMU rebuild via `build-xlt.sh` (F1 regression)

Isolated work dir, no shared-tree writes:

```sh
mkdir -p /home/lshan/xlt/t81-qemu
ln -s /home/lshan/xlt/qemu-8.2.2 /home/lshan/xlt/t81-qemu/qemu-8.2.2   # pristine source, read-only
cd /home/lshan/xlt/t81-verify
QEMU_WORK_DIR=/home/lshan/xlt/t81-qemu QEMU_JOBS=16 bash xlt/qemu/build-xlt.sh
```

- rc 0, wall **342 s** (rsync of the 826 MiB tree + patches + libxlt + configure + `ninja -j16`;
  1971/1971 targets). Log `/home/lshan/xlt/t81-qemu-build.log`, **0** `warning:` lines.
- Patches applied from the snapshot: `0001-accel-add-xlt-accelerator.patch` 5,289 B
  sha256 `8494ec14dc6f410dee3fdb36878bcebeb39ca0be17e8319ac66c7cfdc6811ab8`;
  `0002-hw-arm-add-xlt-machine.patch` 22,747 B
  sha256 `82f760b54a6fe08ddcd399650e33e263317c19ab2d68dd001e49dc14c01f95c1`.
- Binary: `/home/lshan/xlt/t81-qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`, 112,275,016 B,
  sha256 `4b5704edb7c79a1adb4ff65c4d4847c66e774357734a3c5ed609420676af660f`.
- **F1 evidence**: `build-xlt.sh` source list now contains `exclusive.cpp`
  (`for srcfile in decode.cpp exclusive.cpp jit.cpp libxlt.cpp libxlt_c.cpp lift.cpp p2.cpp`),
  and `nm -C <binary>` finds `xlt_excl_active` in the linked binary (1 symbol). The t75 failure
  (`undefined reference to xlt_excl_active` from `jit.cpp:121`) is fixed; a from-scratch build
  works with no manual intervention.

## 4. Accelerator parity with the from-scratch binary

```sh
XLT_TCG_QEMU=/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
XLT_XLT_QEMU=/home/lshan/xlt/t81-qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
  bash xlt/qemu/p2/run.sh                       # rc 0
QEMU=/home/lshan/xlt/t81-qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
  bash xlt/qemu/p1/run.sh                       # rc 0
```

P2 (`/tmp/t81-p2.log`): `p2-mmu 259 B`, `p2-semihost 19 B`, `p2-exc 419 B`,
`p2-irq 316 B`, `p2-exc-off 26 B` — TCG/xlt identical, `run.sh: PASS`.
P1 (`/tmp/t81-p1.log`): fixture1/fixture2/qemu-smoke identical twice, four failure paths
(`no-kernel`, `unknown-accel`, `machine-needs-accel`, `accel-needs-machine`) all rc 1,
`run.sh: PASS`. The from-scratch build is accelerator-valid, so F1 is closed for real.

## 5. DEBUG ArmVirtQemu boot (known next blocker reproduced)

```sh
timeout 400 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=vars-debug.fd \
  -display none -serial file:debug.serial -monitor none -no-reboot
```

- rc **124** (killed at the 400 s timeout, QEMU stays alive after the exception), wall 400 s.
- Serial: **5,858 bytes**, sha256 `a7728d4dd6091419526221f8b62f082b03a0a53a4862c507cda58653b473ae5a`;
  last line `ASSERT [DxeCore] .../DefaultExceptionHandler.c(343): ((BOOLEAN)(0==1))`.
- First failure at serial offset 1,864: `Synchronous Exception at 0x000000004794CE08`
  (`ESR 0x96000047`, `FAR 0x0000000000000000`, `EC 0x25 IL 0x1 ISS 0x47`), then PC/backtrace
  (`0x4794CE08`, `0x479422DC`, `0x4794709C`, `0x4793042C`, `0x4793769C`), GPR and V0–V9 dumps.
- Ladder position (t79 baseline `reports/xlt-edk2-debug-baseline.md`, TCG 26,403 B
  sha `86f07d06…`): xlt's firmware progress still ends at the same point — after the
  `Loading DXE CORE` line. Address relation re-verified: `0x478EB000 + 0x43000 = 0x4792E000`
  (DxeCore), `0x478F38F8 + 0x43000 = 0x479368F8` (EntryPoint). After subtracting `0x43000`
  from xlt address tokens, the normalized prefix matches the TCG reference **exactly to byte
  1,860** and diverges at 1,864 (the exception line); `match_all` over the full 5,858 B is false.
- **Important for t82**: the 5,858-B serial is the firmware progress (1,860 B) plus the EDK2
  exception report (≈4 KB of register/stack/backtrace dump). It is not 5,858 B of boot progress.
  Ladder rows reached: step 0 (1,860) only; steps 1–6 are still unreached. The newly supported
  vector instructions are what let DxeCore start; the next stop is the `0x4794CE08` write fault.

## 6. Distro firmware regression (unchanged)

```sh
timeout 60 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/p2-fixtures/boot/images/efi64.fd \
  -drive if=pflash,format=raw,file=vars-distro.fd \
  -display none -serial file:distro.serial -monitor none -no-reboot
```

rc 124, serial **78 bytes** (AAVMF banner only), wall 60 s — identical to the pre-vector baseline
(t75). No distro regression from the vector slice.

## 7. Before/after

| Item | t75 (`d242ccf`) | t81 (`3dc9442`) |
| --- | --- | --- |
| xlt tests | decode 613, exclusive 36, p2_idregs 66, p2_irq 35, vec smoke | decode **633**, others same (5 binaries PASS) |
| P1/P2 parity | PASS 259/19/419/316/26 | PASS 259/19/419/316/26 |
| from-scratch build-xlt.sh | failed: missing `exclusive.cpp` (F1) | **PASS** (342 s, binary 112,275,016 B sha `4b5704ed…`, `xlt_excl_active` linked) |
| DEBUG xlt stop | 1,860 B; `dup v0.16b` unsupported at 0x4794cd0c | 5,858 B serial (1,860 progress + dump); **data abort 0x4794CE08** (ESR 0x96000047, FAR 0, ISS 0x47), ASSERT DefaultExceptionHandler.c(343), rc124 |
| distro 60 s | 78 B rc124 | 78 B rc124 |
| gates | n/a | show --check 0, clang-format 0, provenance 612, links 57/408 |

## 8. Findings

- **F1 (was blocker, now verified fixed)**: `xlt/qemu/build-xlt.sh` source list lacked
  `exclusive.cpp`, so a from-scratch build failed to link `xlt_excl_active` (`xlt/src/jit.cpp:121`).
  The fix is in the t80 commit; rebuilt from an empty build dir and verified the symbol is linked.
- **F2 (known, not a regression)**: DEBUG firmware on `-M xlt` stops with a data abort at
  `0x4794CE08` / `ESR 0x96000047` / `FAR 0` / `ISS 0x47` (write, level-3 translation) after
  DxeCore starts. This is the t82 target; t81's job is to show it is reachable only because the
  vector slice works. Serial length must not be read as progress (see §5).
- No other medium+ findings: the committed vector code paths pass decode tests, the q-store
  verifier, and engine parity; no code or test modification was needed or made.

## 9. Artifacts

Snapshot `/home/lshan/xlt/t81-verify`; isolated QEMU `/home/lshan/xlt/t81-qemu`
(`qemu-8.2.2-xlt-build/qemu-system-aarch64` sha `4b5704ed…`); run dir
`/home/lshan/xlt/t81-run/{debug.serial,debug.stderr,distro.serial,vars-*.fd}`;
logs `/tmp/t81-xlt-build.log`, `/tmp/t81-xlt-test.log`, `/tmp/t81-p1.log`, `/tmp/t81-p2.log`,
`/home/lshan/xlt/t81-qemu-build.log`. No repo source edits, no commit.
