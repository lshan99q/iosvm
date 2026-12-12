# xlt P2.5 — UDIV/SDIV zero-divisor trap and W-form width in the JIT and P2

Status: fixed. JIT/U2 and P2 now agree with the TCG reference on divide-by-zero,
SDIV overflow and W-form division.

## Root cause

Two independent bugs:

1. **JIT (`xlt/src/lift.cpp`, kUdiv/kSdiv)** — the lowering computed

   ```
   div = udiv/sdiv(a, bv)
   res = select(bv == 0, 0, div)
   ```

   The select guards the *result*, not the division: a host `div` produced for
   `bv == 0` traps (SIGFPE on x86) before the select is reached, and the IR
   `udiv`/`sdiv` itself is UB for a zero divisor, so the optimizer is free to
   assume it never happens. Darwin hit this right after launchd is loaded
   (`div %rcx` with `rcx == 0`, t248) and the whole VM died.

2. **P2 (`xlt/src/p2.cpp`, kSdiv/kUdiv)** — the interpreter always did 64-bit
   division. W-form must divide the low 32 bits of the operands and write the
   quotient zero-extended, so `sdiv w0, w1, w2` with `w1 = 0x80000000`,
   `w2 = -1` returned 0 instead of `0x80000000`, and `-5 / 2` returned
   `0x7ffffffd` instead of `0xfffffffe`.

## Fix

* `lift.cpp`: the divisor is neutralized before the division is emitted —
  `safe = select(iszero || ovf, 1, bv)`, `div = udiv/sdiv(a, safe)`, then the
  architectural result is selected (`iszero -> 0`, `ovf -> INT_MIN`). No trap is
  introduced on any path.
* `p2.cpp`: W-form masks both operands to 32 bits, sign-extends to 64 for the
  SDIV overflow test (`INT32_MIN / -1` -> `0x80000000`, zero-extended into X),
  and masks the quotient; X-form keeps the 64-bit path.

## Reproducer

`xlt/tests/fixtures/p2/divzero` (new; operands are loaded from `.data` so the
JIT cannot constant-fold the division away) covers ten cases: 64-bit UDIV/SDIV
by zero, SDIV `INT64_MIN / -1`, W-form SDIV `0x80000000 / -1`, ordinary
truncating divisions, W-form UDIV `0xffffffff / 3`, W-form SDIV by zero and a
64-bit dividend with the sign bit set.

Before the fix:

* JIT: no output at all — SIGFPE on `case1` (the host `div` with a zero divisor);
* P2: `case4: 0x0000000000000000` (expected `0x0000000080000000`) and
  `case7: 0x000000007ffffffd` (expected `0x00000000fffffffe`).

After the fix the JIT, the P2 interpreter and the TCG reference
(`qemu-system-aarch64 -M virt -cpu cortex-a76 -semihosting`) print byte-identical
output (sha256 of `tests/fixtures/p2/divzero/expected.txt`).

## Validation

* `make -C xlt test`: 31/31 pass, including the new `tests/divzero_engine_test`
  (JIT and P2 output sha256 compared against `expected.txt`).
* `XLT_JIT_MMU=0 make -C xlt test`: 31/31 pass (legacy dispatch path).
* `xlt/qemu/p1/run.sh`: PASS. `xlt/qemu/p2/run.sh`: PASS (MMU/fault/ERET,
  semihosting, exceptions, GICv3/timer IRQ parity).
* 7G `-M xlt -accel xlt` re-run on the fixed binaries (log
  `/data3/xlt-logs/t251/serial.log`): the launchd SIGFPE is gone; the boot now
  reaches `No POST boot-arg set.` and the kernel takes a *different* fault —
  `Kernel data abort. at pc 0xfffffff0072f581c, lr 0xfffffff0072cfa48`,
  `esr 0x96000005`, `far 0x0000000000000878` (data abort, same EL, FAR 0x878),
  after which the nested-panic limit trips. That abort is a separate issue
  (kernel dereference of a tiny address, not a division) and is left to the
  exp/t248 follow-up; the fixture-level reproducer and the two-engine parity
  above are the gate for this fix.

## Artefacts

* `xlt/build/xlt` `sha256 afeff5201e3b89074cb19425402a1313047039c7321c33d9a8cc61f286255f46`
* `qemu-system-aarch64` (xlt accel) `sha256 6515ae10fb74f4dcb98dbe6bd562c08a10abd0f084f1cf61e5b5fa9955c41f37`
* `xlt/build/fixtures/p2/divzero.elf` `sha256 6327416aa93e5b538bde6089339cfd8ba172421261561a1ac5d3e180c404a9ec`
* Repro: `xlt/tests/fixtures/p2/divzero/build.sh && xlt/build/xlt run xlt/build/fixtures/p2/divzero.elf`
  and `XLT_P2_AFTER_PC=0x40080000 xlt/build/xlt run xlt/build/fixtures/p2/divzero.elf`.
