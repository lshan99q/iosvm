# P2.4 stack-fault investigation (t119)

Status: investigation complete for the reported `STACK FAULT: Buffer Overflow at
0x4796E08C`; no commit. The current build does not reproduce a canary mismatch, so
the old message is not evidence of a live stack overflow. A real EL1t IRQ-bank bug
was found and fixed locally as a candidate correctness fix, but it is not proven to
be the cause of the old 9,823 B stack-fault run.

## Environment

- Engine: `/home/lshan/iosvm&o/xlt` at `5d1ef19` plus local t119 diagnostics.
- Firmware: `/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd` (M0 DEBUG), fresh
  `/data3/xlt-work/t119/vars.fd`.
- Command: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 2G`, pflash pair, no ESP.
- Run: `XLT_STACK_DUMP=0x4795E000 XLT_IRQ_LIFE=1`, 700 s timeout.
- Logs: `/data3/xlt-logs/t119-serial.log` (14,291 B),
  `/data3/xlt-logs/t119-err.log` (P2STACK/P2IRQLIFE).

TCG reference (exp t120): 40/40 canary checks equal `0x0AFF`, PSTATE
`0x80000205` (EL1h), SP `0x4785E790..0x4785ECC0`, zero `__stack_chk_fail`.

## Fault context

The reported PC is DxeCore text. In this M0 boot DxeCore is loaded at
`0x4795E000` (`Loading DXE CORE at 0x0004795E000`), so:

| item | value |
|---|---|
| PC | `0x4796E08C` = DxeCore + `0x1008C` |
| local map symbol | `CoreFreePoolI` at `0x10028` (DxeCore.map), so +`0x64` |
| exp t120 symbol | `CoreFreePoolI+0xA8` from a different build/base (+0x38 map shift) |
| reported fault | `STACK FAULT: Buffer Overflow` from `__stack_chk_fail` path |
| expected branch | `b.eq` at DxeCore+`0x10084`, failure call at +`0x10088` |

The local and exp maps differ by 0x38 because they are different EDK2 builds; the
offset to `__stack_chk_fail` is consistent with the return address of the
`bl __stack_chk_fail` site, not with a different function.

### Current capture at the check

`XLT_STACK_DUMP=0x4795E000` logs at DxeCore+`0x10084` (b.eq) and +`0x10088`
(bl __stack_chk_fail). In the current run all captures were at `0x10084`; none at
`0x10088`. Representative lines:

```
P2STACK pc=4796e084 sp=4795d8f0 sp0=bfd3b180 sp1=4795d8f0 pstate=205 el=1 spx=1 cookie_ok=1 cookie=aff
P2STACK pc=4796e084 sp=4795d900 sp0=bfd3b180 sp1=4795d900 pstate=205 el=1 spx=1 cookie_ok=1 cookie=aff
P2STACK pc=4796e084 sp=4795da20 sp0=bfd3b180 sp1=4795da20 pstate=205 el=1 spx=1 cookie_ok=1 cookie=aff
```

- `[SP+0x18]` (the GCC stack-protector slot checked by `CoreFreePoolI`) is
  **0x0000000000000AFF**, exactly the TCG guard constant.
- PSTATE is `0x205` at the interrupted comparison (EL1h, DAIF.I clear) or `0x3c5`
  in handler contexts; no EL1t (`SPSel=0`) frame was observed at these checks.
- SP stays in `0x4795d8e0..0x4795dd70`; SP_EL1 equals SP; SP_EL0 is the firmware
  stack `0xbfd3b180` (later `0x47989680`). The stack pointer is not near a guard
  page.
- No `P2STACK pc=...10088` capture was produced, so the branch did not enter the
  failure function in this run. The capture contained 549 `P2STACK ... cookie=aff`
  lines and zero canary failures.

## What happened to the old 9,823 B stack fault

The old t116 run reported `STACK FAULT: Buffer Overflow at 0x4796E08C` at
9,823 B serial. On the current build (lifecycle commit + the local EL1t fix)
the same 2G M0 boot passes that point and reaches **14,291 B serial**, with every
canary check equal to `0x0AFF`. The old stack fault is therefore **not
reproducible as a canary underflow** on current code. The only way the EDK2 check
can print that message is a mismatch at the checked location; current dumps show
the value is correct. The old report was therefore either a transient from the
pre-lifecycle IRQ storm/state bug or a false positive caused by a corrupted
frame that no longer occurs.

It is not valid to attribute the old message to a StackCheckLib layout mismatch:
the layout (guard `0x0AFF`, slot at SP+0x18) matches TCG exactly.

## EL1t IRQ-bank bug (real, candidate fix)

While auditing exception entry, a real bug was found:

- `take_irq()` from EL1**t** (SPSel=0) used the EL1 branch without switching to
  `SP_EL1`. It saved the EL1t stack but left PSTATE.SPSel=0, so the handler and
  any nested C code ran on **SP_EL0**, overwriting the interrupted EL1t frame.
- `eret()` only reloaded `SP_EL0` when returning to EL0; an EL1t return needs
  `SP_EL0` restored after the handler used `SP_EL1`.

Candidate local changes in `xlt/src/p2.cpp` (not committed):

```c
/* take_irq EL1 branch */
const bool from_spx = uses_sp_elx();
save_active_sp();
pstate = 0x3c5u;          /* EL1h, DAIF masked */
if (!from_spx)
    load_active_sp();     /* EL1t entry: handler runs on SP_EL1 */
regs->pc = (vbar & ~0x7ffULL) + (from_spx ? 0x280 : 0x200);

/* eret */
if (target_el == 0 || (target_el == 1 && (saved & 1u) == 0))
    regs->sp = sp_el0;    /* return to EL0 or EL1t */
```

The current M0 run does not show EL1t delivery at the stack checks (PSTATE 0x205
is EL1h), so this fix is a correctness fix, not proven to be the stack-fault
cause. A dedicated EL1t IRQ fixture is still needed; existing t103 EL1/EL0
fixtures do not cover EL1t.

One intermediate version of the EL1t fix selected `+0x200` for every EL1 IRQ;
that broke the P2.3 fixture (EL1h expects `+0x280`). The candidate above selects
`+0x280` for EL1h and `+0x200` for EL1t.

## Current blocker after the fix

The stack-fault path is gone in this run, but the boot still does not reach
Shell/XNULOADER. At 14,291 B serial it reports:

```
Synchronous Exception at 0x00000000BFD2CEF4
SP 0x000000004795D9F0  ELR 0x00000000BFD2CEF4  SPSR 0x0000000060000205
ESR 0x00000000  FAR 0x0000000000000000
ASSERT [ArmCpuDxe] .../DefaultExceptionHandler.c(343): ((BOOLEAN)(0==1))
```

`BFD2CEF4` is ArmTimerDxe base `0xBFD2A000` + `0x2EF4`, inside its `.text`
(0x1000..0x3AB8). ESR is 0 (EC=0), SPSR 0x60000205, SP 0x4795D9F0. This is a
later ArmTimerDxe/ArmCpuDxe exception, not the CoreFreePoolI canary check. Stack
frames in the dump are ArmTimer `0xBFD2CD40` and DxeCore
`0x47968E70/0x47971DF4/0x47967DE0`. The IRQ life log's first record prints
`elr=0` because the diagnostic uses the `elr` field before it is assigned; the
actual delivered `regs->pc` is recorded in `record_exc`, not in that line. The
stack pointer itself is valid and canary-clean.

## A/B verdict

**B** for the reported `STACK FAULT`: at the checked instruction the canary is
`0x0AFF`, equal to TCG, and the failure branch is not taken. There is no evidence
of a real canary overflow on the current build. The old message was not
reproducible after the lifecycle/EL1t changes; the remaining blocker is the new
`0xBFD2CEF4` exception, which must be handled separately.

## Suggested next steps

1. Keep the EL1t IRQ-bank fix and add a dedicated EL1t IRQ/exception fixture
   (SP_EL0 preserved, handler on SP_EL1) before committing it.
2. Remove `XLT_STACK_DUMP`/`record_exc` diagnostics before any commit.
3. Investigate `0xBFD2CEF4` (ArmTimerDxe text) as the next P2.4 stop; compare
   TCG's ArmTimer window and the timer IRQ ordering.
4. Re-run the M0 2G stack check with a non-instrumented build to confirm the
   canary result is not timing-dependent.

## Verification performed

- `make -C xlt -j8` and `make -C xlt test`: pass 5/5.
- M0 2G run: no canary mismatch at any captured `CoreFreePoolI` check; serial
  14,291 B, no Shell.
- All scratch logs live under `/data3/xlt-logs`; no build tree was copied into
  the repo.
