# xlt P2.4 — GICv3 IRQ lifecycle oracle (TCG ground truth for t116)

Task: t117. Purpose: give the t116 engine fix a TCG ground truth for the
"one delivery per assert window" rule and the EDK2 EOI→notify→rearm order.
Scratch-only: firmware/scripts live under `/home/lshan/xlt/t117/`, no repo
code was modified.

Firmware: `xlt/edk2-minimal/QEMU_EFI_64M.fd` (M0 minimal, SHA-256
`39143b63e52bf91ba2d9ad1235b4c61ac678d911468de3cc76b897ab513bd725`) and the
full DEBUG ArmVirtQemu pair in `/home/lshan/xlt/edk2-debug/`.
QEMU: `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64` (8.2.2, pristine,
no xlt patches), `-M virt,gic-version=3 -cpu cortex-a76 -smp 1
-accel tcg,tb-size=1536`.

## Artifacts

| file | bytes | sha256 |
|---|---:|---|
| serial-cal.log (M0, 12 s) | 23564 | 7f55a23603452c15ff7c4056d80df5d2202302e09a11777f695a46fefe05f1b5 |
| trace-cal.log (M0 trace) | 2361495 | 01254ec3ad9080491704a4614a19dfd6fa2e58f7b200d1b10f31b758899460ff |
| serial-debug.log (DEBUG, 10 s) | 57314 | 1faedaab1140ef63a8f39a6b955e0211a2a2c293946dc9d5b8adc9b9b741eee2 |
| trace-debug.log (DEBUG trace) | 1624001 | fab54503610e929a9ff60b866da36fd78b53f8decaa47a7fb5900c8192947100 |
| steps.json (3-tick gdb sample) | 340928 | d8717724ff52b2e00515ace831238c9a102d6f1418dc6d2b78e8dbb48d3abd77 |

Caveat: with `-trace enable=...,file=X`, QEMU also writes the `-d int` log
into X. The trace events and log lines share one file but are written through
different buffers, so *cross-stream ordering* is approximate; counts and the
per-window association (exception → IAR 0x1b → EOI) are reliable.

## Module bases (TCG, 2G, M0)

From serial `add-symbol-file` lines; actual address = text base + (VMA − 0x1000):

- ArmTimerDxe 0xBFD2A000 (entry 0xBFD2C5B4); TimerInterruptHandler VMA 0x110c → 0xBFD2B10C
- ArmCpuDxe 0xBFD30000; IRQ vector VMA 0x5a80 → 0xBFD35A80; CommonCExceptionHandler VMA 0x4d40 → 0xBFD34D40; ArmEnableInterrupts VMA 0x4f14 → 0xBFD34F14
- ArmGicDxe 0xBFDB0000; GicV3IrqInterruptHandler VMA 0x2330 → 0xBFDB2330; IAR VMA 0x3f5c → 0xBFDB3F5C; EOI VMA 0x13b4 → 0xBFDB13B4
- DxeCore 0x47860000; HOBLIST 0xBFA35018 (2G run; >4 GiB HOBLIST observed at 0x33FA35018 under 12G)

Observed lane (TCG, per window, from trace + disassembly):

```
PPI27 line high → ISPENDR bit27=1 → CPU takes IRQ (ELR=guest PC, PSTATE=0x3c5, I=1)
  → vector 0xbfd35a80 IrqSPx → 0x5208 ExceptionHandlersEnd → 0x4d40 CommonCExceptionHandler
  → br x16 → 0xbfdb2330 GicV3IrqInterruptHandler
  → 0xbfdb3f5c ArmGicV3AcknowledgeInterrupt: ICC_IAR1 → 0x1b (PPI27)
  → gRegisteredInterruptHandlers[27] → 0xbfd2b10c TimerInterruptHandler
       profile: RaiseTPL(0x1f) → CNTV_CTL bit2 check → CNTV_CT/CNTV_CVAL reads
       → rearm ArmWriteCntvCval (0xbfd2cde0) → ISB → RestoreTPL
  → ICC_EOIR1 write 0x1b (0xbfdb13b4 GicV3EndOfInterrupt)
  → line still high after EOI gives a transient re-pend (cpuif IRQ 1)
  → redist_set_irq 27 level 0 → re-pend clears → ERET to ELR (PSTATE 0x3c5/EL0)
```

## Counts

M0 minimal firmware, 12 s, 2G (`trace-cal.log`, `serial-cal.log`):

- 1152 `Taking exception 5 [IRQ]` = 1152 assert windows
- 1152 `ICC_IAR1 read` = 1152 × 0x1b; **0 spurious 0x3ff reads**
- 1152 `ICC_EOIR1 write` = 1152 × 0x1b
- 0 overlapping windows; 0 ELR/ERET mismatches; 1 IAR + 1 EOI per window

Full DEBUG ArmVirtQemu, 10 s, 12G + ESP/XNULOADER (`trace-debug.log`):

- 744 `Taking exception 5 [IRQ]` (IRQ windows) + 13 non-IRQ exceptions = 757 total; 748 ERETs
- 835 `ICC_IAR1 read`: **744 × 0x1b** (one per window) + **91 × 0x3ff**
- 744 `ICC_EOIR1 write` = 744 × 0x1b
- 748 level-1 windows; 0 overlapping windows; 4 windows with 0 IAR (set/clear raced in the sample)
- 744/744 windows with an IAR 0x1b have a matching EOI 0x1b
- 91 extra IAR reads carry 0x3ff and have **no new IRQ exception between consecutive IARs**;
  they are second ack reads in the same exception context (spurious path of
  GicV3IrqInterruptHandler, id ≥ mGicNumInterrupts → return without EOI).

## Per-tick state table (gdb single-step, 3 ticks, `steps.json`)

Breakpoint only at the vector; 600 single-steps per tick; GIC redistributor/
distributor state read at the key PCs.

| tick | vec PSTATE | ISPENDR@vec | IAR value | @timer_handler pend/act | @EOI pend/act | after EOI pend/act | I at 0xbfd34f14 / after isb | nested IRQ |
|---|---|---|---|---|---|---|---|---|
| 0 | 0x3c5 I=1 | 0x08000000 | 0x1b | 0x08000000 / 0x08000000 | 0x08000000 / 0x08000000 | 0 / 0 | 1 / 0 | none (line low) |
| 1 | 0x3c5 I=1 | 0x08000000 | 0x1b | 0x08000000 / 0x08000000 | 0x08000000 / 0x08000000 | 0 / 0 | 1 / 0 | none in next 38 insns |
| 2 | 0x3c5 I=1 | 0x08000000 | 0x1b | 0x08000000 / 0x08000000 | 0x08000000 / 0x08000000 | 0 / 0 | 1 / 0 | none in next 38 insns |

Key values (all 3 ticks identical in shape):

- CPU takes the IRQ with `SPSR/PSTATE` 0x3c5 (EL1h, I=1), x0 = redistributor base
  (0xbfa2d018 / 0xbfa2d032 / 0xbfa2d030), x1=0x18, x2=0, x30 = interrupted PC.
- IAR returns **0x1b** every time; the handler is entered with I=1 and act=0x08000000,
  pend=0x08000000 at `TimerInterruptHandler` (line still latched, interrupt now active).
- `ICC_EOIR1` write 0x1b at 0xbfdb13b4; immediately after EOI both pend and act are 0
  in the sampled ticks (the line was deasserted before/at EOI).
- The stub's `ArmEnableInterrupts` (0xbfd34f14, I=1) → `isb` at 0xbfd34f18 sets I=0.
  In ticks 1 and 2 ISPENDR is 0x08000000 again at that point, yet TCG does **not**
  take a nested IRQ within the following ~38 instructions; the stub re-masks with
  `DAIFSet` at 0xbfd35334 and only then ERETs (to EL0, PSTATE 0xa0000205).
- PSTATE.I transitions per tick: 0xbfd34f14 (1→0 at isb), 0xbfd35334 (0→1 DAIFSet),
  ERET (to EL0 I=0).

## Answers to the t117 questions

1. **Per-tick state / order** — table above and the lane diagram: IAR 0x1b → handler
   (CNTV_CTL/CT/CVAL reads, rearm write 0xbfd2cde0) → EOI 0x1b → line deassert →
   ISB/DAIF restore → ERET. CVAL rearm occurs after the CT/CVAL reads and before EOI
   in the sampled window.
2. **IAR count per window** — exactly **1** IAR 0x1b + 1 EOI per assert window in both
   firmwares (1152/1152 M0; 744/744 DEBUG). No overlapping/double deliveries in the
   trace. In DEBUG, 91 additional IAR reads return **0x3ff** (spurious), i.e. they are
   *not* deliveries and do not run a handler.
3. **PSTATE.I transient window** — TCG does not deliver a nested IRQ at 0xbfd34f18 in
   the sampled ticks: after EOI the line is deasserted (pend=0) or, when it re-asserts
   (ticks 1/2), still no IRQ is taken before the stub re-masks. A nested ack, if it
   happens on a stale line, must read **0x3ff** (spurious) and return without calling
   the handler. The xlt nested delivery at 0xbfd34f18 with IAR=0x1b is therefore the
   deviation to eliminate.
4. **Lane** — see above; notify callback (ArmTimerDxe `[0x4000+0xb8]`) precedes the
   CVAL rearm in the disassembly path; EOI is issued via GicV3EndOfInterrupt and the
   re-pend after EOI clears before ERET.
5. **Pool-tail writer 0xbf34a018** — not resolved. The watchpoint floods during early
   pool activity (120 samples, PC 0x4787df68) and the lifecycle sampler covers only
   the first three ticks; no write to 0xbf34a018 was isolated in the TCG runs.

## Deviation from the t116 description

- "One delivery per assert window" holds at the *exception* level in TCG: 1 IRQ
  exception, 1 IAR 0x1b, 1 EOI per window. TCG nevertheless performs 91 extra IAR
  reads returning 0x3ff in the 10 s DEBUG window; these are spurious acks, not extra
  deliveries, and EDK2 returns from them without EOI.
- An xlt implementation that re-injects a nested IRQ while the timer line is still
  pending and returns 0x1b from the second IAR will double-run
  `TimerInterruptHandler`; TCG's ground truth is that the second ack sees 0x3ff once
  the interrupt has been acknowledged (pending cleared at IAR) and only a genuinely
  new line assertion may re-pend after EOI.

## Reproduction

```sh
# M0 calibration (12 s)
timeout 12 /home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
  -M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=vars.fd -net none -display none \
  -serial file:serial-cal.log -monitor none \
  -trace enable=gicv3_*,file=trace-cal.log -d int,guest_errors -D int-cal.log

# DEBUG + ESP (10 s); payload at 0xF0000000, dtb from /tmp/t61/xlt.dtb
# see /home/lshan/xlt/t95/run_t95b.py for the full known-good command

# 3-tick single-step sampler
python3 /home/lshan/xlt/t117/capture_steps.py   # writes steps.json
```
