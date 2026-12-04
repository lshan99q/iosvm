# xlt P2 SIMD register file / q load-store verification (commit d242ccf)

Status: **PASS** for the committed change (SIMD register file + real q
load/store), with one residual DEBUG-firmware blocker documented in §7.
Verification is independent: clean `git archive` snapshot, from-scratch
libxlt capture and a separately rebuilt QEMU.

## 1. Under test

| Item | Value |
| --- | --- |
| Commit | `d242ccf932beaddb54ca9539780fe42c9de034b6` — `fix(xlt): add SIMD registers and real q accesses` |
| Author/committer | lshan99q (pushed `cd80f07..d242ccf`) |
| Diff | 12 files, +501/−78 |
| Snapshot | `/home/lshan/xlt/t72-verify` (`git archive d242ccf`, 593 files) |
| QEMU tarball | `/home/lshan/xlt/qemu-8.2.2.tar.xz` sha256 `847346c1…bc4f3` |
| QEMU tree/build | `/home/lshan/xlt/qemu-8.2.2-t75`, `/home/lshan/xlt/qemu-8.2.2-t75-build` |
| Patches (snapshot) | 0001 sha256 `8494ec14dc6f410dee3fdb36878bcebeb39ca0be17e8319ac66c7cfdc6811ab8`, 0002 sha256 `82f760b54a6fe08ddcd399650e33e263317c19ab2d68dd001e49dc14c01f95c1` |
| libxlt | `/home/lshan/xlt/t75-libxlt/libxlt.a` |
| xlt binary | snapshot `xlt/build/xlt`, 10,651,056 B |
| QEMU binary | `qemu-system-aarch64`, 112,255,904 B, 1971/1971 targets |

Build scripts: `/tmp/t75/build-qemu.sh`, sources list `decode jit libxlt
libxlt_c lift p2 exclusive` (see finding F1).

## 2. Commands and results

### 2.1 Clean build and unit tests (snapshot)

```
cd /home/lshan/xlt/t72-verify
make -C xlt clean && make -C xlt -j16      # wall 12.28 s, rc 0
make -C xlt test                            # rc 0
```

- warnings: 159 lines, **all 159 from `/usr/lib/llvm-18` headers, 0 from
  `xlt/src` or `xlt/tests`**.
- tests: `decode_test: 613`, `exclusive_test: 36`, `p2_idregs_test: 66`,
  `p2_irq_test: 35`, `vector_engine_test: q load/store smoke passed`;
  `xlt tests: pass (5 test binary(ies))`.
- logs: `/tmp/t75/xlt-build.time`, `/tmp/t75/xlt-test.log`.

### 2.2 Pre-existing P1/P2 regression suites (t75 QEMU)

```
XLT_TCG_QEMU=/tmp/t75/tcg-wrap.sh \
XLT_XLT_QEMU=/home/lshan/xlt/qemu-8.2.2-t75-build/qemu-system-aarch64 \
  bash xlt/qemu/p2/run.sh        # PASS
QEMU=/home/lshan/xlt/qemu-8.2.2-t75-build/qemu-system-aarch64 \
  bash xlt/qemu/p1/run.sh        # PASS
```

- P2: `p2-mmu 259 B`, `p2-semihost 19 B`, `p2-exc 419 B`, `p2-irq 316 B`,
  `p2-exc-off 26 B` — all TCG/xlt identical.
- P1: fixture1/fixture2/qemu-smoke identical twice; four failure paths
  (no-kernel, unknown-accel, machine-needs-accel, accel-needs-machine) rc 1.
- logs: `/tmp/t75/p2-parity2.log`, `/tmp/t75/p1-parity.log`.

`/tmp/t75/tcg-wrap.sh` only appends `-net none` to the pristine t9 QEMU
(`qemu-8.2.2-build`) because that build directory no longer finds
`efi-virtio.rom`; see F3.

### 2.3 q-store semantics through the P2 path (scratch fixture)

`/tmp/t75/vecp2/{start.S,main.c,link.ld,vecp2.elf}` (ELF sha256
`f216798de06d76c349788abffb427e811bbd93b2cbf5485afe3e18327517147d`,
69,016 B): CPACR_EL1.FPEN=3, MMU on (TCR_EL1=0x200003519, L1 1 GiB blocks
for RAM and UART), then `ldp q0,q1` / `stp q0,q1`, `str/ldr q`,
`stp [x,#32]!` + `ldp [x],#32`.

TCG (`-M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 256M
-net none -kernel vecp2.elf`) rc 0 and xlt CLI (`xlt run vecp2.elf`) rc 0
produce byte-identical stdout:

```
vecp2-start
stp-pair=0000000000000000
str-ldr=0000000000000000
writeback=0000000000000000
vecp2-ok
```

xlt stderr stats: `wall=33,809,368 ns translate=1,049,721 ns
opt+jit=28,370,880 ns regions=4 insns=913 dispatches=4 exit=0`. This covers
32-byte pair store/load, `str q`/`ldr q`, and pre/post-index writeback.

### 2.4 FP/SIMD must still trap loudly (not NOP)

`/tmp/t75/fptrap/fptrap.elf` sha256
`b47a9e147c88a5b451e6a21c4706e90f5e924bd9a7a7bc414e10eaffded12636`:
after MMU + FPEN, executes `fadd d0,d1,d2`.

- TCG: rc 0, prints `fp-start`, `fp-done`, `fp-ok`.
- xlt: rc 1, prints `fp-start`, then
  `xlt: unsupported P2 instruction 1e622820 at 4008017c` on stderr.
  The unsupported path fails loudly and does not silently NOP.

### 2.5 DEBUG ArmVirtQemu firmware on xlt

Firmware built from the in-tree EDK2 (see t69): `QEMU_EFI_64M.fd` sha256
`2b7fa1f7…ce5b11`, `QEMU_VARS_64M.fd` sha256 `1b48a285…e72246d`.

```
timeout 600 /home/lshan/xlt/qemu-8.2.2-t75-build/qemu-system-aarch64 \
  -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G \
  -drive if=pflash,format=raw,readonly=on,file=QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=vars-debug.fd \
  -display none -serial file:/tmp/t75/xlt-debug.log -monitor none -no-reboot
```

- rc **70**, serial **1,860 B** (was 0 B before the fix), last two lines:
  `Loading PEIM … DxeCore.efi` and
  `Loading DXE CORE at 0x0004792E000 EntryPoint=0x000479368F8`.
- stderr: `xlt: unsupported P2 instruction 4e010c40 at 4794cd0c` =
  `dup v0.16b, w2` (see F2). Serial contains zero `Synchronous Exception`.
- wall ≈ 252 s (serial birth 1796398372 → last write 1796398624).
- TCG reference on the same build: 26,403 B, reaches `Shell>`.

### 2.6 distro firmware (AAVMF 2024.02) on xlt

- 60 s run: rc 124 (timeout), serial **78 B** (banner) — meets ≥78 B.
- 330 s run: see §6 (no `Synchronous Exception` at the old failure point).

## 3. Before/after

| Check | Before (cd80f07) | After (d242ccf) |
| --- | --- | --- |
| clean build + tests | pass | pass (5 binaries; 613/36/66/35 + vec smoke) |
| P1 parity | pass | pass |
| P2 parity | pass | pass (259/19/419/316/26 B) |
| q store 32 B (`stp q0,q1,[sp]`) | NOP → va_list zeros | real store; vecp2 identical |
| `str/ldr q`, LDP/STP writeback | NOP | identical to TCG |
| unrelated FP/SIMD | silent NOP risk | loud `unsupported P2 instruction` |
| DEBUG xlt serial | 0 B, wild read at reset | **1,860 B** to DxeCore |
| DEBUG xlt rc | 70 | 70 (later blocker `dup v0.16b`) |
| distro 60 s | 78 B | 78 B |
| distro old 0x479219D4 | crash at ~5.5 min | see §6 |

## 4. Gates

| Gate | Result |
| --- | --- |
| `clang-format-18 --dry-run --Werror` (committed files) | clean (rc 0) |
| `bash -n xlt/tests/fixtures/vec/build.sh` | clean |
| `git show --check d242ccf` | rc 0 |
| provenance-check | clean, 595 tracked files |
| check-links | 57 pre-existing problems / 408 refs (no new) |
| binaries in commit | none |

Note: the uncommitted worktree file `xlt/src/libxlt.cpp` fails
clang-format; it is not part of d242ccf, so it is not counted against this
commit (F4).

## 5. Findings

- **F1 (medium, build):** `xlt/qemu/build-xlt.sh` at d242ccf builds libxlt
  from `decode jit libxlt libxlt_c lift p2` and omits `exclusive.cpp`;
  a from-scratch build then fails on `undefined reference to
  xlt_excl_active` (jit.cpp:121). Verification added `exclusive` to the
  source list. Fix: add `exclusive.cpp` to the script's list.
- **F2 (medium, DEBUG):** after this fix the DEBUG firmware advances from
  reset (0 B) to DxeCore load (1,860 B), then fails loudly on
  `dup v0.16b, w2` (`0x4e010c40`) at PC `0x4794cd0c` (rc 70). Next engine
  gap is vector `dup`; not a regression of the q-store change.
- **F3 (low, environment):** the pristine t9 QEMU
  `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64` cannot find
  `efi-virtio.rom` in its data directory; TCG reference runs used a wrapper
  adding `-net none`. This does not affect the engine under test.
- **F4 (low, hygiene):** uncommitted `xlt/src/libxlt.cpp` (teammate WIP)
  has clang-format violations; committed files are clean.

## 6. distro 330 s check

```
timeout 340 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G \
  -drive if=pflash,format=raw,readonly=on,file=…/efi64.fd \
  -drive if=pflash,format=raw,file=vars-distro330.fd \
  -display none -serial file:/tmp/t75/xlt-distro330.log -monitor none -no-reboot
```

Result: rc 124 (timeout), wall 340 s, serial **78 B** (the banner only),
**0** `Synchronous Exception`. The pre-fix build crashed at
`Synchronous Exception at 0x479219D4` after roughly 5.5 min; this 340 s
window does not reach that observation window, so the run shows no early
recurrence but is not by itself proof that the old fault is gone. The
distro firmware remains very slow on xlt (serial stays at the banner for
>5 min); a longer run is needed to settle 0x479219D4.

## 7. Residual blocker and artifacts

The q-store/SIMD verification passes: all targeted q forms are real, tests
and P1/P2 suites are green, and the DEBUG firmware now runs 1,860 B past
reset instead of dying at the first block. The next DEBUG blocker is the
unsupported `dup v0.16b` (F2).

Artifacts: `/tmp/t75/` (build scripts and logs, vecp2, fptrap, DEBUG/distro
serial logs, QEMU binary hash evidence), `/home/lshan/xlt/qemu-8.2.2-t75*`,
`/home/lshan/xlt/t75-libxlt`, snapshot `/home/lshan/xlt/t72-verify`.
