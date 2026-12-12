# xlt M2/P2.1 verification: stage-1 MMU, aborts and ERET

**Verdict: PASS** for commit `23ab73ec447be2c2f9e139f326f89781e2ed1d1e` ("feat(xlt): add P2.3 GICv3 and
timer interrupts"), verified from a clean `git archive` snapshot with a fresh QEMU build.

Date: 2026-11-29. Host: 2x Xeon E5-2698B v3 (32 threads), 62 GB RAM, Linux 7.0.0-42-generic,
clang/lld 18.1.3, LLVM 18.1.3, capstone 4.0.2, QEMU 8.2.2 (upstream tarball). Host load during the
runs: 4.1-11.0 (shared machine; no benchmark used for this verdict depends on a quiet host).

## 0. Why a snapshot, not the shared worktree

The shared worktree `/home/lshan/iosvm&o` was dirty during verification (code's uncommitted P2.4
WIP in `xlt/src/lift.cpp`, plus docs edits and untracked negative fixtures). Every number below was
produced from:

```sh
rm -rf /tmp/xlt-verify-23ab73e && mkdir -p /tmp/xlt-verify-23ab73e
git -C "/home/lshan/iosvm&o" archive 23ab73e | tar -x -C /tmp/xlt-verify-23ab73e
```

The snapshot is the reproducibility anchor for this report. The dirty worktree was not used for
`libxlt.a`, the QEMU build, the fixtures, the tests or the benchmark. An earlier build made from the
shared `xlt/src` was discarded and is not cited as evidence.

## 1. Inputs

| Item | Value |
| --- | --- |
| Commit under test | `23ab73ec447be2c2f9e139f326f89781e2ed1d1e` |
| `xlt/qemu/patches/0001-accel-add-xlt-accelerator.patch` | 4,788 B, sha256 `7f1600df6e51ad34e9be2fcaf469fe29f98ff9aa50dfb604548e8a171b6950e9` |
| `xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch` | 10,130 B, sha256 `f6cc522177a45fd77ba47118bb38822e9d9875e1266ce301ad126b76ffe32eb0` |
| QEMU source | upstream `qemu-8.2.2.tar.xz`, sha256 `847346c1b82c1a54b2c38f6edbd85549edeb17430b7d4d3da12620e2962bc4f3` |
| Clean QEMU tree | `/home/lshan/xlt/qemu-8.2.2-t20-clean` (pristine commit `9728ee9`, patched commit `fcd8527`) |
| Snapshot | `/tmp/xlt-verify-23ab73e` (`git archive`; 569 source files before builds) |
| PIC libxlt | `/home/lshan/xlt/t20-clean-libxlt/libxlt.a`, 16,207,602 B |

Patch application on the fresh tree: `git apply --check`/`git apply` from the tree root, plus an
independent `patch -p1 --dry-run`, all clean. `git apply` prints a whitespace warning for a blank
line at EOF of 0002; it applies and is not a fuzz/reject.

`libxlt.a` sources are exactly the ones in `xlt/qemu/build-xlt.sh:53`:
`decode.cpp jit.cpp libxlt.cpp libxlt_c.cpp lift.cpp p2.cpp`. The P2.1 sysreg/MMU/HVC helpers live
in `p2.cpp`; a first archive without it failed the QEMU link with undefined
`xlt::P2Engine::*`/`xlt::p2_*` references, which confirms the source list is required.

## 2. QEMU build (fresh, patched, no cache)

Configure (out of tree, `/home/lshan/xlt/qemu-8.2.2-t20-clean-build`, exit 0,
`/tmp/qemu-t20-clean-configure.log`):

```sh
../qemu-8.2.2-t20-clean/configure --target-list=aarch64-softmmu --disable-docs --disable-werror \
  --disable-gtk --disable-sdl --disable-vnc --disable-opengl --disable-spice --disable-libssh \
  --disable-guest-agent \
  --extra-cflags="-I/tmp/xlt-verify-23ab73e/xlt/src -I/usr/lib/llvm-18/include" \
  --extra-ldflags="-L/home/lshan/xlt/t20-clean-libxlt -lxlt -lLLVM-18 -lcapstone -lpthread -ldl \
  -lz -ltinfo -lstdc++ -lm -Wl,-rpath,/usr/lib/llvm-18/lib"
ninja -j16 qemu-system-aarch64
```

| Metric | Value |
| --- | --- |
| Targets | 1971/1971 |
| Wall time | 90.87 s (load 7.12 -> 10.95) |
| warnings / errors | 0 / 0 (`/tmp/qemu-t20-clean-build.log`) |
| Binary | `/home/lshan/xlt/qemu-8.2.2-t20-clean-build/qemu-system-aarch64`, 111,929,424 B |
| sha256 | `e6c88d4503d03941b69ecf2c9ee4bd84021091f4b777968a701bbfcb7f5db1af` |
| `--version` | `QEMU emulator version 8.2.2` |
| `-M help` | `xlt  xlt AArch64-to-x86-64 translator (P1)` |
| `-accel help` | `xlt` listed next to `tcg` |

## 3. P2.1 acceptance: MMU / abort / ERET parity

Fixtures were built from the snapshot with the committed `build.sh` scripts. The MMU image is the
t17 image and matches the sha256 documented in `xlt/qemu/p2/NOTES.md`:

| Fixture | Size | sha256 |
| --- | --- | --- |
| `xlt/build/fixtures/p2/mmu.elf` | 75,344 B | `92b291eaff109277d61b0dea6beb9eace5a35052aa39ccd1cba7d86a970991fe` |
| `xlt/build/fixtures/p2/semihost.elf` | 66,264 B | `63c8d01c84cf0b3e00220cf72bbe1d69193f6b307be1bcd5707278ea5e37751e` |
| `xlt/build/fixtures/p2/exc.elf` | 133,320 B | `c9b4c53d1ca74104df2695fc405cecaa86c235fbb9e044fe7f52e2a4a6f723ae` |
| `xlt/build/fixtures/p2/irq.elf` | 74,304 B | `6c37156db61eba89035be2994f722ffe12aa9b958caeab0d8be61a16ab885e11` |

`XLT_TCG_QEMU=<t9 pristine build> XLT_XLT_QEMU=<clean t20 build> xlt/qemu/p2/run.sh` -> exit 0
(`/tmp/t20-clean-p2.log`):

```text
ok: p2-mmu: TCG/xlt identical (259 bytes)
ok: p2-semihost: TCG/xlt identical (19 bytes)
ok: p2-exc: TCG/xlt identical (419 bytes)
ok: p2-irq: TCG/xlt identical (316 bytes)
run.sh: PASS (P2.1 MMU/fault/ERET + semihosting, P2.2 exceptions and P2.3 GICv3/timer IRQ parity)
```

The 259-byte P2.1 oracle (`sha256 53c45c140060a81b5806de54686cef69827c04d4aec8711f306b09d684e9d4c6`)
is byte-identical under TCG (pristine and patched builds), under `-M xlt -accel xlt`, twice each,
with empty stderr and exit code 0:

```text
xlt-p2.1-start
alias: pa=0x0000000040200000 va=0x0000000080080000 val=0x1122334455667788
abort: esr=0x0000000096000006 far=0x0000000070000000 elr=0x0000000040081550 elr_off=0x0000000000001550 recovered=0x00000000600df00d faults=0x0000000000000001
xlt-p2.1-ok
```

The semihosting image (`SYS_WRITE0`/`SYS_EXIT` through `hlt #0xf000`) prints the 19-byte
`xlt-p2-semihost-ok` on both engines.

CLI path, with the snapshot's `xlt/build/xlt` (10,307,464 B,
sha256 `83447eeeba54f799c82ff0032441a636c6db1683d2e368bdf638b7eae11e565b`):

| Command | Result |
| --- | --- |
| `xlt run .../p2/mmu.elf` | rc 0, stdout == TCG oracle (259 B, sha `53c45c14…`); stderr stats `regions=5 insns=2092 dispatches=5 exit=0` |
| `xlt run .../p2/semihost.elf` | rc 0, prints `xlt-p2-semihost-ok` |
| `xlt run .../p2/exc.elf` | rc 0, stdout == TCG oracle (419 B, sha `b9eef314…`) |

Additional negative coverage (supplementary, **not part of commit `23ab73e`**): an untracked
`xlt/tests/fixtures/p2/mmu/{neg.c,neg_probe.S,build-neg.sh}` in the shared worktree builds a
75,432-byte image (sha256 `a765d71bf1fded41e98a0178bf9e3600972e6249a0c787cc55274acf43c62e11`). It
adds a same-EL instruction abort at an unmapped VA (ESR `0x86000006`, EC 0x21/FSC 6), an MMIO write
and an SCTLR.M off/on with alias remap; TCG and xlt agree byte-for-byte
(`47aebf71bc47409e3e981144d50613d0c7ab7025370907fc0e375cecd4eebb87`). It is reported only as extra
evidence because the fixture sources are not committed at the verified commit.

## 4. P1 regression and failure paths

`QEMU=<clean t20 build> xlt/qemu/p1/run.sh` -> exit 0 (`/tmp/t20-clean-p1.log`):

```text
ok: fixture1: TCG/xlt identical twice: xlt-p1-fixture1
ok: fixture2: TCG/xlt identical twice: xlt-p1-fixture2 fr=0x0000000000000090 ram=0x1122334455667788 el=0x0000000000000004
ok: qemu-smoke: TCG/xlt identical twice: xlt-p1-ok
ok: no-kernel (rc=1)
ok: unknown-accel (rc=1)
ok: machine-needs-accel (rc=1)
ok: accel-needs-machine (rc=1)
run.sh: PASS (P1 parity, determinism and failure behaviour verified)
```

Direct failure-path messages with the clean binary (all exit 1, no hang):

| Invocation | stderr |
| --- | --- |
| `-M xlt -accel xlt` without `-kernel` | `qemu-system-aarch64: xlt: -kernel <elf> is required` |
| `-M xlt` without `-accel xlt` | `qemu-system-aarch64: -M xlt requires -accel xlt` |
| `-M virt -accel xlt` | `qemu-system-aarch64: -accel xlt: -accel xlt is only supported by -M xlt` |
| `-M xlt -accel nope` | `qemu-system-aarch64: -accel nope: invalid accelerator nope` |

## 5. M1 regression (LIBXLT refactor must not disturb M1)

From the snapshot: `make -C xlt clean && make -C xlt` -> exit 0, `xlt/build/xlt` 10,307,464 B
(sha `83447ee…`); `make -C xlt test` -> exit 0:

```text
decode_test: 481 checks passed
p2_irq_test: 26 checks passed
xlt tests: pass (2 test binary(ies))
```

`xlt/bench/build.sh bench` reproduces the benchmark ELF
(`d28c71ecd46ccd5ed9b0a24ddccdf407044900dc45d1618f52afd5e3fd643113`), and `xlt/bench/run.sh` exits 0
with all five checksums matching (`/tmp/t20-clean-bench.log`):

| test | TCG ticks | TCG ms | xlt ticks | xlt ms | speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| alu64 | 10,926,838 | 174.82 | 5,662,747 | 90.60 | 1.92x |
| memcpy | 147,697,271 | 2363.15 | 3,149,145 | 50.38 | 46.90x |
| hash | 133,436,700 | 2134.98 | 13,577,739 | 217.24 | 9.82x |
| ptrchase | 132,167,610 | 2114.68 | 11,433,397 | 182.93 | 11.55x |
| indcall | 16,088,400 | 257.41 | 11,621,512 | 185.94 | 1.38x |
| **total** | **440,316,819** | **7045.06** | **45,444,540** | **727.11** | **9.68x** |

That is well above the 1.5x acceptance floor, and all five checksums match.

Build warnings: 184 warning lines total, 159 from `/usr/lib/llvm-18` headers and **25 from
`xlt/src/p2.cpp`** (`ISO C++ does not support '__int128'` under `-Wpedantic`, lines 1085-1103 and
1827-1830). The build succeeds because the project does not pass `-Werror`; these are logged as a
non-blocking finding (see §7).

## 6. Clock and locking

* The engine's clock contract is documented in `xlt/qemu/p2/NOTES.md` ("Known limits / next
  stage"): the CNTFRQ/CNTVCT bridge is a host-clock model with the timer/IRQ progress re-checked
  for P2.3. The committed P2.3 oracle confirms it end-to-end: `cntfrq=0x0000000003b9aca0`
  (62,500,000 Hz) and `timer: count=1..3 istatus=1` are byte-identical between TCG and xlt, twice.
* Locking: `xlt/qemu/p2/NOTES.md` states the accelerator runs the guest without the BQL and takes it only
  around `address_space_rw`. This was checked live: with the clean build running the benchmark
  guest, QMP answered 44/44 `query-status` calls as `running` (average 0.65 ms, max 0.83 ms,
  QEMU exit 0 after 0.956 s). No monitor/BQL deadlock was observed (`/tmp/t20/clean-qmp.json`).

## 7. Findings

1. **Non-blocking: 25 `-Wpedantic` warnings from `xlt/src/p2.cpp`** (the `__int128` uses). They do
   not fail the documented build, but a `-Werror` gate would reject them and they are the only
   warnings originating in xlt sources. Recommendation: annotate/suppress the `__int128` block (or
   use the `__extension__`/`__int128_t` spelling) before the final P2 sign-off.
2. **Non-blocking/doc:** `git apply` warns `0002-hw-arm-add-xlt-machine.patch:350: new blank line at
   EOF`; the patch applies cleanly. This is cosmetic.
3. The fresh-tree build needs `p2.cpp` in the PIC libxlt archive; `xlt/qemu/build-xlt.sh` already
   lists it, so the committed script is correct. Only a hand-rolled archive can miss it.
4. Everything else in this checklist (patch application, clean build, P2.1/P2.2/P2.3 oracles,
   P1 parity, failure paths, CLI, M1 tests and benchmark, clock/locking) passed.

## 8. Reproduction artifacts

| Path | Contents |
| --- | --- |
| `/tmp/xlt-verify-23ab73e` | clean `git archive` snapshot of `23ab73e` plus the snapshot builds |
| `/home/lshan/xlt/qemu-8.2.2-t20-clean` | fresh pristine QEMU 8.2.2 + the two snapshot patches (`9728ee9` -> `fcd8527`) |
| `/home/lshan/xlt/qemu-8.2.2-t20-clean-build` | out-of-tree QEMU build (binary sha `e6c88d45…`) |
| `/home/lshan/xlt/t20-clean-libxlt` | PIC `libxlt.a` built from the snapshot |
| `/tmp/qemu-t20-clean-configure.log`, `/tmp/qemu-t20-clean-build.log` | configure/build evidence (0 warnings/errors) |
| `/tmp/t20-clean-p2.log`, `/tmp/t20-clean-p1.log` | suite logs |
| `/tmp/t20-clean-m1-build.log`, `/tmp/t20-clean-m1-test.log`, `/tmp/t20-clean-bench.log` | M1 evidence |
| `/tmp/t20/clean-qmp.json`, `/tmp/t20/clean-evidence.txt` | QMP probe and aggregate hashes |

No repo file was modified except this report (untracked; commit owner is t13/t8). The shared
worktree's unrelated P2.4 WIP and docs edits were not touched.
