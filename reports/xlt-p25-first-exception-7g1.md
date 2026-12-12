# xlt P2.5 — first exception on 7G `-smp 1` at e032bee

Task: t313. Scope: isolate the *first* exception on the 7G `-smp 1` kernel
path, compare the TLBI/IC-broadcast HEAD (`e032bee`) with the previous HEAD,
and compare debug vs release firmware. No engine or repository changes were
made; instrumentation used for this report lived only in the throwaway
`/data3/xlt-work/t313/verify` snapshot.

## Build identity

| item | value |
|---|---|
| snapshot | `git archive e032bee` → `/data3/xlt-work/t313/verify` (866 files) |
| xlt (clean) | / `9fe65c24baad6f66c81a402d20efb090ad9aad5e63a612de5b0f76da67959231` |
| libxlt.a (clean) | `bcb46c9449170633caf56728922d77c8e1e076074443b9bdb3949d20b542c4f9` |
| QEMU (clean) | `3bc80b7067c407897e71e7163ea62226b9db64c6f052061480436e4ad8ab3e54`, 1971/1971 |
| xlt build log | `/data3/xlt-logs/t313/xlt-build.log` (187 warnings, all LLVM) |
| QEMU build log | `/data3/xlt-logs/t313/qemu-build.log` (`qemu-build3.log` is the instrumented rebuild) |
| instrumented QEMU | `682318e2de2c2477d3acdd53b771c0c93f5a57f19ce0ed99c3bf27e4aa3bed84` |

Firmware assets:

| image | build | sha256 |
|---|---|---|
| `/data3/xlt-work/p2-fixtures/boot/images/efi64.fd` | RELEASE_GCC5 (what t298/t311/t312 used) | `d37119b2c1173ecdc88d09c00848842fdf575899403b7549a5b51f06766c20d6` |
| `/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd` | DEBUG_GCC5 | `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11` |
| `/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd` | minimal M0 (not used here) | `39143b63e52bf91ba2d9ad1235b4c61ac678d911468de3cc76b897ab513bd725` |

Recipe: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, RELEASE pflash +
fresh vars, ESP `/data2/xlt-work/t133/esp`, XNULOADER payload at
`0xF0000000`, `-display none -monitor none -no-reboot -serial file:...`.
Script: `/data3/xlt-work/t313/run7g_t313.py`.

## Runs

| run | firmware | rc | wall | serial | note |
|---|---|---|---|---|---|
| rel-1 | RELEASE | 70 | 68.2 s | 7,983 B `89ff9d97…` | nested at `_skmem_sysctl_init+0x18` |
| rel-2 | RELEASE | 70 | 68.7 s | 7,983 B `3ed00b5f…` | same |
| rel-irq (`XLT_IRQ_LIFE=1`) | RELEASE | 70 | 70.2 s | 7,983 B `684d0b9a…` | 64 IRQ deliveries logged, all id=27 |
| rel-count (instrumented) | RELEASE | 70 | 71.3 s | 7,983 B `1b9ef964…` | counters: irq=2281 ex=1 eret=2280 |
| rel-count2 (instrumented) | RELEASE | 70 | 70.9 s | 7,983 B `666d7d81…` | counters: irq=2280 ex=1 eret=2279 |
| dbg-1 | DEBUG | 70 | 240 s (timeout) | 30,429 B `7bdfbff4…` | Shell stack-canary crash |
| dbg-2 | DEBUG | 70 | 75.2 s | 32,981 B `8d9034af…` | same crash |

All RELEASE runs stop at the same place as t311: serial ends in the
`dlil_init` lines, no BSD root / launchd.

## The first exception is an IRQ, not a sync fault

- With `XLT_P2_EXC` and `XLT_FAULT_LOG` enabled, **zero** `P2EXC` and **zero**
  `xlt: SYNC_FAULT` lines appear: the first exception did not go through the
  synchronous-exception logging path.
- `XLT_IRQ_LIFE=1` shows the first 64 deliveries: all `id=27` (PL011/EL1
  timer PPI), EL1h, `pstate=305`, firmware PCs (`0x1ffa…`/`0x1ffb…`). No
  malformed bank or misaligned SP.
- Scratch counters added to `P2Engine::Impl` (`take_irq`, `take_exception`,
  `eret`; snapshot-only, not committed) show, on two independent runs:
  **irq=2281, eret=2280, ex=1** and **irq=2280, eret=2279, ex=1** — exactly
  one IRQ was taken without a matching ERET before the synchronous abort.
- The resulting "nested" line is therefore an engine bookkeeping artifact:
  the last IRQ is still marked in-flight (`in_exception=true`), and the
  subsequent data abort is reported as nested, which is also why the
  `P2EXC`/`SYNC_FAULT` log lines are suppressed (the nested branch prints and
  returns before them).

First exception scene (RELEASE):

```
last IRQ (id 27) taken at EL1h, interrupted PC = irq ERET target, e.g.
  _ml_set_interrupts_enabled_with_debug+0x50 (0xfffffff0074615dc)
  _lck_mtx_lock+0x0                    (0xfffffff0072e45cc)
  OSOrderedSet::MetaClass::alloc       (0xfffffff0079cc5d4)
nested sync abort (the first *sync* fault, hidden behind the IRQ):
  ec=25 iss=47 pc=0xfffffff0076f76c8   (_skmem_sysctl_init+0x18, `str w8,[x0]`)
  elr = 0xfffffff0079…/0x72…/0x746…    (IRQ's saved ELR, not the fault PC)
  far = 0xfffffff1cbd20000 / 0xfffffff7ef768000 / 0xfffffff1cc000000 / 0xfffffff1ae000000
  sp  = kernel stack (0xfffffff9…/0xfffffffbc…)
  vbar=0xfffffff007459000 sctlr=0x3454593d
```

The `far` varies per run; the faulting PC is always
`_skmem_sysctl_init+0x18`. The caller of the store is
`_skmem_get_sysctls_obj`, which returns a non-null value that is not mapped
(`x0`). This is the first genuine synchronous fault; it is currently
misclassified because the engine keeps the IRQ's exception state across the
handler's non-ERET return (the kernel switches thread/continuation out of the
IRQ, xlt never executes `eret()` for that delivery).

## TLBI/IC broadcast (e032bee) vs previous HEAD

`e032bee` and t311's `6272919` behave identically on `-smp 1`: same stop,
7,983 B vs 7,980 B serial, same wall range (68–71 s). The TLBI/IC broadcast
change does not move or remove the first exception on the single-vCPU path.

## Debug vs release firmware

- All recent 7G tasks (t298, t311, t312) used **RELEASE_GCC5** `efi64.fd`.
- The DEBUG_GCC5 image does not reach the kernel at all: 2/2 runs die during
  Shell startup with
  `STACK FAULT: Buffer Overflow at 0x1FC478008.` followed by
  `Synchronous Exception at 0x00000001FC4C0234` and
  `ASSERT [ArmCpuDxe] DefaultExceptionHandler.c(343)`.
  `XLT_P2_EXC` reports `ec=0xf pc=0x1fc4c0234 far=0` — EC 0x0f is the
  breakpoint/unknown synchronous class; the Shell's stack canary trip fires
  before XNULOADER runs.
- This is a debug-firmware-only path (more verbose, bigger stack frames,
  stack-check library); it is not usable as a 7G oracle until that crash is
  fixed. RELEASE remains the only usable image.

## Conclusion / next steps

1. The "first exception" is the timer IRQ; the abort at
   `_skmem_sysctl_init+0x18` is a *later* real data abort that the engine
   mislabels as nested because `in_exception` survives the IRQ handler's
   non-ERET exit. Fix `in_exception` lifetime across kernel context switches
   (clear it when a continuation/thread resumes), and log the first IRQ
   delivery unconditionally, then the true first sync fault will print.
2. The IRQ itself looks architecturally sane (EL1h, id 27, 16-byte-aligned
   SP, DAIF masked on entry); the corruption at `_skmem_sysctl_init` still
   needs the thread-switch path inspected.
3. Debug firmware is a separate, earlier blocker (Shell stack canary); do not
   use it for the 7G gate.
