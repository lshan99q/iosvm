# t374 — SPSR_EL1/NZCV fix independent verification: fixture PASS, 12G still broken

**Verdict: the SPSR/NZCV fix itself is verified (`svccarry` four paths byte-identical), but the
12 GiB Stage-1 blocker is NOT resolved. 0/3 12G smp1 runs produced `hakios: srmap`, frames or
home; the three runs died three different ways (SIGSEGV 0xb / SIGILL 0x4 / SIGKILL ns9), so this is
"fix effective, new stop unstable", not PASS.**

- Task: t374, attempt `55c8c348-0470-4229-b0e6-c97a60340e48` (exp); commit under test `64cf29a`
  + report `3984c5b`.
- Clean snapshot: `git archive 3984c5b` → `/data3/xlt-work/t374/verify-exp` (904 files)
- xlt: `50ce28cf9753d375a5aac25816f35dd61fe9a17191ea3355ccae1c1ee3740881`
- QEMU: fresh build in `/data3/xlt-work/t374/qemu-exp` (new build dir, new libxlt), 118,045,752 B
  sha256 `5a81f9e0e1fdc528…`; prints `QEMU emulator version 8.2.2`
- Fixture: `xlt/tests/fixtures/p2/svccarry/build.sh` → `611230579fd7920b30dde2b0a38793bde7c6b379cd67099ba537dc8a532d3dd6`
- Logs: `/data3/xlt-logs/t374/` (`svccarry-mxlt.out`, `exp-12g-r1..r3`, `7g-smp1`, `7g-smp2b`)

## 1. Fix verification — PASS (four paths)

`svccarry` prints the same three body lines, byte for byte, on all four paths; `-M xlt` was run with
the freshly rebuilt QEMU and proves the new engine is the one under `-M xlt`:

```
svccarry-start
svccarry: case1=0x0000000000000001 case2=0x0000000000000001 svcs=0x0000000000000002
xlt-p0-ok
```

| path | command | body |
|---|---|---|
| TCG | pristine 8.2.2, `-M virt,gic-version=3 -cpu cortex-a76 -accel tcg` | identical |
| CLI JIT | `xlt run svccarry.elf` | identical |
| CLI P2 | `XLT_JIT_MMU=0 xlt run svccarry.elf` | identical |
| `-M xlt` | fresh QEMU `-M xlt -accel xlt` | identical |

CLI adds its `xlt: wall=… translate=… opt+jit=…` stats line after `xlt-p0-ok`; the fixture body is
identical. The earlier empty `fix-mxlt.out` was from the pre-build window (QEMU binary not yet
linked); the rebuilt binary now reproduces `xlt-p0-ok` (evidence `svccarry-mxlt.out`).

## 2. 12G smp1 ×3 on the fixed engine — FAIL (no srmap / no frames / no home)

`xlt/qemu/p2/xlt12g-capture.sh --smp 1 --timeout 600`, pristine `system.apfs` image at
0xBC000000 (fresh 12 GiB file, verified APFS region `3c5c5300…`), fresh vars each run. Logs under
`exp-12g-r{1,2,3}`.

| run | serial B | serial sha256 | panic after | final shot | stop |
|---|---|---|---|---|---|
| r1 (`XLT_FAULT_LOG=1 XLT_P2_EXC=1`) | 13,341 | `99bbf51a…` | +190 s | 1125×2436 lit 0.0985 `56bab1d0…` | `check_np … vm_shared_region_start_address() failed` → `subcode 0xb` → initproc panic |
| r2 | 12,610 | `f0a7d554…` | +172 s | same | `panic … unexpected SIGKILL of init … namespace 9 code 0x1` (no check_np line) |
| r3 | 13,232 | `a1144cc0…` | +189 s | same | `pid 1 exited … subcode 0x4` (SIGILL) → initproc panic (no check_np line) |

- `grep 'hakios: srmap'`: **0 hits**; `frames`/home: 0; final shot always lit 0.0985 (spinner).
- Three runs → three stop modes. This is not a single deterministic branch, and the stop differs
  from the pre-fix baseline (which was 3/3 `check_np`→0xb at +111…119 s).

## 3. TCG control shows `check_np` failure is a normal retry

t367 TCG 12G smp1 serial (`/data3/xlt-logs/t367/tcg-smp1-r1/serial.log`) contains:

```
165: shared_region: 0x9123f4bd4e9e3101 [1(launchd)] check_np(0x16fb4fc60) vm_shared_region_start_address() failed
203: shared_region: 0x9123f4bd4e9e3101 [1(launchd)] check_np(0x16fb4f1f0) vm_shared_region_start_address() failed
204: hakios: srmap pid=1 comm=launchd files=44 maps=52 kr=0
```

and reaches home at +1071 s (lit 0.4214). So on TCG the same `check_np` failure is retried and dyld
continues to `srmap`; xlt dies around that retry instead.

## 4. Fault evidence at the new stop (r1, `XLT_FAULT_LOG=1 XLT_P2_EXC=1`)

`qemu.err` records 4 `SYNC_FAULT` + P2 exception lines, including these EL0 entries:

| EC | PC | FAR | note |
|---|---|---|---|
| 0x24 (data abort EL0) | `0x10033feac` | `0x8` | null-adjacent VA (captain's suspect) |
| 0x15 (BRK) | `0x10039d5f8` | 0 | BRK/breakpoint |
| 0x20 (instr abort EL0) | `0x10034bc00` | same | fetch abort in userland |
| 0x24 | `0x10033feac`-family (`0x10033bc04`, …) | `0x1003a6cb0` | several further userland aborts |

Counts: 13× `ec=24`, 6× `ec=15`, 15× `ec=20`, 4× `SYNC_FAULT`. Sample line:

```
P2EXC ec=24 pc=10033feac el=0 spx=0 sp=16fc0fba0 sp1=fffffff25c768000 sp0=16fc0fba0 pstate=0 far=8
```

**Full x0..x30 are not obtainable on this build without an engine change** (out of scope):
`-M xlt` exposes no vCPU, so `-gdb` fails with `gdbstub: meaningless to attach gdb to a machine
without any CPU`; `XLT_P2_EXC` logs only pc/ec/el/sp/spx/sp1/sp0/pstate/far, and there is no
register-dump env. Register-level comparison with TCG therefore needs a new engine hook
(suggested: `XLT_EXC_DUMP=N` printing pc/sp/elr/spsr/esr/far + x0..x30 for the first N exceptions,
once per pc).

Userland attribution is also limited: `sysimage/rootfs/sbin/launchd` is 525,088 B and its
`__TEXT` vmsize is only 0x64000, so `0x10033feac` is **outside** /sbin/launchd — it lies in the
dyld/userland shared region (the 12G image's dyld cache layout), not in the executable we can
symbolize here. No `srmap` was reached in any xlt run.

## 5. 7G sanity

- smp1: rc0, serial 34,571 B sha `66e64b7c…`; markers `pmap_startup` ×4, `launchd` ×12,
  `errno 8` ×4, `BSD root` ×2 — **baseline holds** (pmap→launchd ENOMEM path unchanged).
- smp2: 300 s attempt reached `pmap_startup`/`BSD root` but not launchd; a fresh 420 s retry with
  explicit `startup.nsh` ended at `panic(cpu 1 …): Kernel instruction fetch abort at pc
  0xfffffff5e8d34800, lr 0xfffffff5e8d34800` (serial 36,893 B sha `f6817c54…`). This is an AP/SMP
  fetch-abort class seen before, **not attributable to the SPSR fix**; smp1 is the sanity anchor.

## 6. Conclusion / recommendation

- SPSR_EL1 NZCV fix: **verified** at fixture level (four engines identical).
- 12G Stage-1: **still broken**; stop moved from a deterministic `check_np`→0xb at +111…119 s to
  three modes (0xb / 0x4 / SIGKILL ns9) at +172…190 s. Because TCG tolerates `check_np` failure and
  proceeds to `srmap`, the next investigation should target the EL0 exception delivery/handling in
  the launchd retry path (ec=0x24 far=8, ec=0x15 BRK, ec=0x20 fetch abort), with an exception
  register dump hook.
- Do not mark the Stage-1 12G gate as fixed; keep t373 closed until a rerun shows ≥2/3
  `hakios: srmap` + frames (1125×2436, lit ≥ 0.30).

## 7. Gates

`python3 tools/provenance-check.py --root .` and `python3 tools/check-links.py` re-run at hand-off;
this report is untracked scratch evidence (no tracked file added/changed).
