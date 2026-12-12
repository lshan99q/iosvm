# xlt P2.6: model TPIDRRO_EL0, launchd past the shared-region window

Status: implemented, unit tested, and accepted at 12 GiB on 2026-12-12.
Scope: `xlt/src/p2.cpp`, `xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch`,
`xlt/tests/p2_idregs_test.cpp`, new `xlt/tests/p2_tpidrro_test.cpp`.

## 1. Root cause (from the t415 analysis, not re-investigated here)

At 12 GiB, `shared_region_check_np` (syscall 294) fails with `ENOMEM` because
`vm_shared_region_start_address()` cannot place the region. That is normal and TCG does
the same. dyld then calls `_cerror_nocancel(12)`, which loads the per-thread errno slot
with `mrs x8, TPIDRRO_EL0; ldr x8, [x8, #8]`. The engine returned 0 for
`TPIDRRO_EL0`, so the guest dereferenced address 8:

```
shared_region: ... check_np(...) vm_shared_region_start_address() failed
pid 1 exited -- exit reason namespace 2 subcode 0xb
EXC-DUMP ec=0x24 iss=0x5 pc=<dyld base>+0x7eac far=0x8 x0=0xc x8=0x0
```

`x8 == 0` is the dropped `TPIDRRO_EL0` read, `x0 == 12` the errno, `pc` the
`ldr x8, [x8, #8]` inside `_cerror_nocancel`.

## 2. Fix

`TPIDRRO_EL0` (S3_3_C13_C0_3, encoding `0xde83`) is kernel-writable and EL0-read-only
thread state, exactly like the already-modelled `TPIDR_EL0` (`0xde82`). It is now a
`P2Engine::Impl` field (`xlt/src/p2.cpp:204`) with:

- read: `case 0xde83: *value = tpidrro_el0` (`xlt/src/p2.cpp:2282`), replacing the
  constant `0`;
- write: `case 0xde83: tpidrro_el0 = value` (`xlt/src/p2.cpp:2513`), removed from the
  discard list that returned `true` without storing;
- per-vCPU reset: `reset_for_cpu_on()` clears it (`xlt/src/p2.cpp:3352`).

Both entry points are covered because the interpreter `sysreg_read/write` and the JIT
trampolines `xlt_sysreg_read/xlt_sysreg_write` (`xlt/src/libxlt.cpp:193-215`) both go
through `p2_sysreg_read/p2_sysreg_write` first; `TPIDR_EL0` was audited at the same
time and was already modelled read/write/reset.

`xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch` carried the same two stubs in the
`-M xlt` machine model. It now stores `0xde83` reads in `r->tpidrro_el0` (`:176`) and
writes it in `set_reg` (`:227`) instead of returning 0 / discarding, and the struct
gains the field so a rebuilt QEMU no longer intercepts the register.

## 3. Tests

New `xlt/tests/p2_tpidrro_test.cpp` (8 checks) drives real guest instructions through
`step_one`: `msr TPIDRRO_EL0, x0` / `mrs x1, TPIDRRO_EL0` / `msr xzr` round trip,
the same state machine for `TPIDR_EL0`, and the lifted trampoline path
`xlt_sysreg_read/xlt_sysreg_write` for both registers. `xlt/tests/p2_idregs_test.cpp`
now also requires a `TPIDRRO_EL0` write/read round trip instead of pinning the old
always-zero value.

```
$ make -C xlt test
xlt tests: pass (40 test binary(ies))
```

(43 individual test sources are built into 40 binaries; both `p2_idregs_test` and
`p2_tpidrro_test` are green.)

## 4. Build

```
QEMU_WORK_DIR=/data2/xlt-work/qemu-t420 QEMU_JOBS=16 xlt/qemu/build-xlt.sh
$ /data2/xlt-work/qemu-t420/qemu-8.2.2-xlt-build/qemu-system-aarch64 -M help | grep xlt
xlt                  xlt AArch64-to-x86-64 translator (P2.4)
```

## 5. 12 GiB acceptance

Harness: `xlt/qemu/p2/dyld-window.sh --run --ram 12 --smp 1 --timeout 800`, which
rebuilds the ESP (`startup.nsh` -> `fs0:\BOOTAA64.EFI`), copies a fresh vars store,
and copies a fresh 12 GiB RAM image per run. Assets: `efi64.fd`
`d37119b2...`, `payload.bin` `74a987b8...` (19,969,368 B), vars seed `4e51be77...`.
`XLT_CACHE=off`, single QEMU instance, `-M xlt -accel xlt -cpu cortex-a76`.

The dyld window is reached nondeterministically (the engine also has a pre-existing
early SIGILL mode, see risks), so runs were repeated; the accepted run is the first
that reached `check_np`.

| | before fix (clean 97f0bed build) | after fix |
|---|---|---|
| log | `/data3/xlt-logs/t420/acc4` | `/data3/xlt-logs/t420/acc5` |
| serial | 37,655 B, sha256 `256faf1a...` | 42,073 B, sha256 `3c3897ef...` |
| after `check_np` ENOMEM | `pid 1 exited ... subcode 0xb` immediately (94.80 s -> 95.20 s) | `minisandbox: request 2 (first seen from launchd[1]): allowed`, `Darwin Ignition Sequence Version 1.0.0 ...`, second `check_np`, `unable to create a validated cs_blob object: 85` |
| dyld `_cerror` SIGSEGV | `EXC-DUMP n=33 ec=0x24 iss=0x5 pc=<dyld>+0x7eac far=0x8 x0=0xc x8=0` | absent |
| kernel dump | `TPIDRRO_EL0` not visible before the crash | `TPIDRx_ELy = {1: ..., 0: 0x0  0ro: 0x000000010103dee0}` |

Marker timeline of the accepted run (guest time): `check_np ... failed` at 91.19 s,
`minisandbox: request 2 ... allowed` at 102.72 s, second `check_np` at 107.99 s,
then the Ignition banner and dyld-cache messages. Host wall time for the run was
about 2 min 45 s including the 12 GiB sparse image copy.

`hakios: srmap` (syscall 536) was not reached: after the Ignition banner the guest
kernel panicked on its own:

```
panic(cpu 0 caller 0xfffffff007af7224): Synchronous exception taken while SP1 selected
  at pc 0x0000000100fe3658, lr 0x0000000100fe3648
  esr: 0x8600000f  far: 0x0000000100fe3658
```

That is a guest kernel panic (EL1 synchronous exception at a user-space address), not
an engine trap: `qemu.err` contains only guest `EXC-DUMP` lines and no
`qemu-system-aarch64:` fatal/assert output. Per the acceptance contract (request 2 or
`srmap`, no `far=8` far fault at `dyld+0x7eac`, no engine trap) this run passes; the
`srmap` step is still open.

## 6. Remaining risks

- The early crash mode (`pid 1 exited ... subcode 0x4`, SIGILL before `check_np`, often
  an EL0 undefined instruction right after an instruction-abort page-in) exists on the
  baseline build too: only 4 of the 9 historical t413 runs on the pre-fix tree reached
  `check_np`, and it was seen again today. It makes reaching the 294->536 window
  probabilistic and is not addressed here.
- After the fix the guest progresses further and now panics in the kernel at
  `pc=0x100fe3658` (`esr=0x8600000f`). Whether this is a guest-state consequence of the
  same early page-in fault family or a separate missing engine feature is not yet
  diagnosed; `hakios: srmap` therefore still awaits a clean run.
- `-smp 1` only; SMP > 1 was not exercised for this register (it is per-vCPU state, but
  the per-CPU reset path is only unit-tested).
