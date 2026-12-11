# MPIDR Aff0 fix verification and 12G re-check — `a31aeb3` (t357)

Clean-snapshot independent verification of `a31aeb3` (`fix(xlt): give each vCPU its real
MPIDR affinity`, parent `33cf02a`, remote `feat/xlt-translator`). All builds from
`git archive`; QEMU built from pristine 8.2.2 + patches 0001–0004 in an isolated tree
(`/data3/xlt-work/t357/qemu`), never the old `/home/lshan/xlt` binaries.

## 1. Build identity

| item | value |
|---|---|
| snapshot | `git archive a31aeb3` → `/data2/xlt-work/t357/verify` (885 files) |
| xlt | `xlt/build/xlt` sha256 `82109e32989007d9931bd669b10f8394eb209b85cf2db02bb9eb5cba2632312f` |
| warnings | 191 total, all LLVM headers, 4 non-LLVM (known `lift.cpp:1508` array-bounds false positives) |
| tests | `make -C xlt test` → **38/38 PASS** (3 m 17 s) |
| QEMU | `5bf34baf8b9f4d73541042ba6db645cb9124e90c06d8721c4061ea6801d5b20e`, 118,011,344 B, 1971/1971 |

## 2. Regressions — PASS

- **P1** `xlt/qemu/p1/run.sh` PASS (parity, determinism, four failure paths).
- **P2** six byte-identical: `p2-mmu 259 B`, `p2-semihost 19 B`, `p2-exc 419 B`,
  `p2-irq 316 B`, `p2-exc-off 26 B`, `p2-uaddlp 759 B` (`p2/run.sh` PASS).
- Fixtures (TCG vs xlt, byte-identical):
  | fixture | bytes | sha256[:16] |
  |---|---|---|
  | mmu16k | 470 | `3e5b9b54…` |
  | lazy (`/data2/xlt-work/t332/lazy.elf`) | 231 | `d528e50f…` |
  | nested (`/data2/xlt-work/t332/nested.elf`) | 122 | `89629db4…` |
  | satshift | 561 | `1d4a12fc…` |
  | uaddlp | 759 | (P2 run) |

## 3. 7G `-smp 1/2/4` (fresh vars, branch QEMU, 300 s cap)

| run | rc | serial | “N of N processors” | first panic / stop |
|---|---|---|---|---|
| smp1 #1 | 0 | 34,944 B `fd6c8c56…` | — (1 core) | **flake**: `Kernel instruction fetch abort at pc 0xfffffff4ad2dc800` (2 panics), END OF LOG |
| smp1 #2 | 0 | 34,174 B `d467bd70…` | — | `Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`, END OF LOG |
| smp2 #1 | 0 | 30,746 B `9e2deff6…` | **2 of 2** | errno 8 panic, END OF LOG; **no nested** |
| smp2 #2 | 124 | 8,648 B `79264355…` | 2 of 2 | stalled after BSD root, no panic |
| smp4 #1/#2 | 124 | 8,507 B (`02a96420…`/`e4eef70b…`) | — (never reached) | stalls at `BSD root: md0`; no panic |

**vs t349:** t349 smp2 (`17,938 B`) and smp4 (`15,223 B`) both hit a nested panic; on
`a31aeb3` **no nested panic occurs in any run** and smp2 now reliably reports
`2 of 2 processors are running`. smp4 still never reaches `4 of 4` — it stalls much
earlier (BSD root, 8.5 kB serial) than t349's nested-panic point. smp1's #1 run is a
known flake shape (instruction-fetch abort); #2 reproduces the t349 errno-8 gate.

## 4. 12G `-smp 1` and `-smp 4` (JIT default, independent sparse RAM image)

Harness: `xlt/qemu/p2/boot.sh` from the snapshot, pristine APFS image sha `3c5c5300…`,
private `--ram-img` per run (never the shared `p2-fixtures/boot/ram.img`), ESP with
`startup.nsh`, 1800 s cap. The 12G RAM images were deleted after each run.

### 4.1 `-smp 1`

```
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 12G \
  -drive if=pflash,...efi64.fd -drive ...vars.fd \
  -drive file=fat:rw:<esp>,... -device virtio-blk-device \
  -device loader,file=payload.bin,addr=0xF0000000 -device ramfb
```
- markers: loader +42 s, darwin +48 s, pages +50 s, **mac +70 s**; `lsd/frames/home` FAIL.
- serial 9,285 B sha256 `a9e558616bb11e99…`; QEMU held 95–97 % host CPU for ~7.5 min with
  **no further serial output**; killed manually.
- last lines: `hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development`,
  `load_init_program: attempting to load /sbin/launchd`,
  `hakios: exec pid=1 path=/sbin/launchd`; **no panic, no END OF LOG** → hangs at launchd exec.
- **No `ipc_hash.c:286`** (t349 had it at this point).

### 4.2 `-smp 4`

- markers: loader +48 s, darwin +52 s, pages +54 s, **mac +74 s**; `lsd/frames/home` FAIL.
- serial 30,435 B sha256 `820a7cd0c1722b21…`; 2 × panic then END OF LOG.
- first panic: `panic(cpu 0 caller 0xfffffff007aed1c0): IOKitBSDInit.cpp:1042 Assertion
  failed: pe…` (serial line truncated at `pe`; preceded by `cpu 1 failed to halt with error
  -5: halt not supported for this configuration` / `Debugger synchronization timed out`).
- **No `ipc_hash.c:286`** either; the stop moved forward to IOKitBSDInit, still far from
  `frames/home`. No screenshot (frames never reached).

**vs t349:** t349 12G JIT stopped at 36,096 B with `ipc_hash.c:286`; on `a31aeb3` the same
recipe produces either a launchd-exec hang (smp1) or an IOKitBSDInit panic (smp4), with no
ipc_hash assertion. That is real forward movement of the stop line, but **home is not
reached** and smp4 still cannot bring all cores up (secondary CPU halt error).

## 5. Evidence for code2 (ipc / exec path)

| item | smp1 | smp4 |
|---|---|---|
| serial | 9,285 B `a9e55861…` | 30,435 B `820a7cd0…` |
| last meaningful line | `hakios: exec pid=1 path=/sbin/launchd` | panic `IOKitBSDInit.cpp:1042` |
| ipc_hash.c:286 | absent | absent |
| cpu1 halt error | — | `cpu 1 failed to halt with error -5`, debugger sync timeout |
| end | hang (no panic/END OF LOG) | 2× panic, END OF LOG |

## 6. Verdict

- Build/tests/P1/P2/fixtures: **PASS**.
- MPIDR fix **removes the 7G smp2 nested panic** and makes `2 of 2` reliable; smp4 still
  does not reach `4 of 4` (stalls at BSD root).
- 12G gate: **FAIL — no home**. Stop line moved past `ipc_hash.c:286` to
  launchd-exec hang (smp1) / `IOKitBSDInit.cpp:1042` (smp4).
- Flake record: 7G smp1 #1 instruction-fetch abort at `0xfffffff4ad2dc800`; smp1 #2 and
  t349 reproduce the errno-8 gate.

## 7. Commands / artifacts

`/data3/xlt-logs/t357/`: `xlt-build.log`, `tests.log`, `qemu-build.log`, `p1.log`,
`p2.log`, `fixtures/` (mmu16k/satshift/lazy/nested outputs), `7g-smp{1,2,4}/`, `7g-runs.log`
(5 runs incl. the smp1 repeat), `12g-smp1/`, `12g-smp4/` (serial/out/command), `12g-*.out`.
Gates: provenance clean (876), check-links 60/443 baseline.
