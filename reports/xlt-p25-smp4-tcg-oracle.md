# t325 — SMP4 TCG oracle and xlt stop-line alignment

## Run set

- TCG: `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`,
  `-M virt,gic-version=3 -cpu cortex-a76 -smp 4 -m 7G -accel tcg,tb-size=384`,
  debug pflash `efi64.fd`, fresh `vars-base.fd`, ESP `/data2/xlt-work/t133/esp`,
  payload @0xF0000000; runner `/data3/xlt-work/t325/tcg7g.py`; logs
  `/data3/xlt-logs/t325/tcg-smp4-{1,2}/`.
- xlt: same guest assets on the t321 `fc0be5c` build (`-M xlt -accel xlt`),
  `XLT_JIT_THRESHOLD=1`, `-smp 4`, fresh vars; runner
  `/data3/xlt-work/t321/run7g_t321.py`; logs `/data3/xlt-logs/t321/smp4-{1,2,3}/`.

## TCG records

| run | rc | wall | serial | sha256 |
|---|---|---|---|---|
| tcg-smp4-1 | 0 | 15.35 s | 36,260 B | `349eb96e…` |
| tcg-smp4-2 | 0 | 15.75 s | 36,432 B | `39a2d798…` |

SMP timeline (TCG, line numbers from serial; bracketed guest timestamps):

- L109–L112 (raw) / L322–L331 (timestamped mirror), guest time **13.277–13.286 s**:
  `GenericARMCPU: cpu 0 (phys id 0x0)` … `cpu 3 (phys id 0x3) registered`.
- No `slower cores started too:` line anywhere in TCG smp4 serial.
- No PSCI CPU_OFF / `did not stop` line; the panic is on cpu0 at **14.161 s**
  (`Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`).
- TCG therefore registers/discovers all four CPUs, then reaches the launchd exec failure;
  it never exercises a CPU_OFF path before panicking, and its serial contains no corrupted
  register dumps.

## xlt records (3 new smp4 runs)

| run | rc | wall | serial | sha256 | stop |
|---|---|---|---|---|---|
| smp4-1 | 70 | 127.2 s | 8,507 B | `36699f0c…` | engine `XLT ENGINE_LOST_PC reason=lost_successor` |
| smp4-2 | 70 (timeout) | 300.2 s | 14,378 B | `addebc17…` | mid-line during VM-zone print, after kernel mutex panic |
| smp4-3 | 0 | 188.5 s | 33,564 B | `72f6c2d8…` | kernel preemption/irq-handler panic + Stackshot |

- **smp4-1**: serial ends at `BSD root: md0, major 1, minor 0`. Engine logs
  `XLT ENGINE_LOST_PC reason=lost_successor pc=fffffff007303400 next=0000000000000000
  sp=fffffff7cdb6f750 nzcv=60000000`, x0=0, x1=0xfffffff7cdb6ff30, x2=0xfffffff7cdb6f630,
  x3=0x00000000f7bb3b58, x11=0x0000000106000000, x12=0x00000000414fd0b1, x15=0x80000000,
  x19=1, x20=0x0000004800000015; successor history ends at `fffffff007303400 → 0`.
  This is an engine-side PC lost during the BSD-root phase (rc 70), not a guest exception.
- **smp4-2**: timeout at 300 s while printing VM-zone lines; tail contains
  `panic(cpu 0 caller 0xfffffff007aef694): Attempt to take mutex 0xfffffff007b6c9b8 with
  preemption disabled (1) @lock_mtx.c:194` and `Memory ID: 0x0`, then the serial is cut
  mid-line. (QMP state not captured; runner has no QMP socket. Serial tail is preserved.)
- **smp4-3**: reaches a kernel panic, not launchd:
  `Attempt to take mutex 0xfffffff007b6c9b8 with preemption disabled (1) @lock_mtx.c:194`,
  `panic(cpu 0 caller 0xfffffff00745c46c): irq handler 0xfffffff0074739c4 changed preemption
  level from 1 to 2 @sleh.c:1873`, then `** Stackshot Succeeded **` and `== END OF LOG ==`
  (33,564 B). No `launchd`/`errno 8` in this run.

None of the three new runs reproduced `far=0x3130333637000000` or
`psci: cpu 1 did not stop`; those appear in the earlier t321 `th1-smp4-b` (13,717 B), which is
the reference for the alignment below.

## Aligning `psci: cpu 1 did not stop` and `far=0x3130333637000000`

From `/data3/xlt-logs/t321/th1-smp4-b/serial.log`:

- L151 and L182: a corrupted exception dump with impossible values
  `pc: 0xfffffff90879eb00 cpsr: 0x0879e8b0 esr: 0x079dd` (register file looks mixed between
  CPUs/objects).
- L159 and L187 (repeated):
  `pc: 0xfffffff0072f581c cpsr: 0x604003c4 esr: 0x96000005 far: 0x3130333637000000`.
  Decoding `esr=0x96000005`: EC = 0x25 (data abort from a lower EL), ISS = 0x05
  (translation fault, level 1). ELR/PC = `0xfffffff0072f581c`; CPSR = `0x604003c4`
  (EL1h, D/A/I/F set, NZCV=0); `far` = `0x3130333637000000` is ASCII `"10367\0"`, i.e. a
  pointer/stack slot filled with printed decimal text, not a real VA.
- L189: `psci: cpu 1 did not stop: it is left running` — the engine's PSCI emulation sees
  CPU 1 still running instead of being parked/stopped. There is **no matching TCG line**:
  TCG never attempts a CPU_OFF and only prints the four `GenericARMCPU … registered` lines.
- SP: not captured for the xlt run (no gdbstub attach to `-M xlt` in this task); the serial
  exception dump prints only pc/cpsr/esr/far. This is a limitation of the available evidence.

## Interpretation

1. TCG smp4 is stable on this guest: 2/2 reach the launchd errno8 panic at ~14 s; CPUs 0–3 are
   registered at 13.28 s; TCG has no CPU_OFF activity and no corrupted register dumps.
2. xlt smp4 shows three distinct SMP failure modes: engine PC loss at BSD root
   (`LOST_PC`, rc 70), a 300 s hang after a mutex-preemption panic, and a preemption-level
   panic inside an IRQ handler (`sleh.c:1873`) followed by Stackshot. Only 1 of the earlier
   six xlt smp4 runs reached the launchd path.
3. The `psci: cpu 1 did not stop` and `far=0x3130333637000000` lines are xlt-specific; they
   coincide with a corrupted cpu1 exception frame (garbage pc/cpsr) and a data abort
   (EC=0x25, level-1 translation fault) whose FAR is ASCII decimal text. Combined with the
   engine `LOST_PC` and the preemption-level panic, this points at SMP state/register-file
   handling rather than guest code.
4. Blockers for main-screen gate: SMP4 parity (TCG stable, xlt 1/6), engine PC tracking under
   SMP, IRQ preemption accounting (`sleh.c:1873`), and PSCI CPU_OFF emulation. SMP1 on the
   same build reaches the TCG-level launchd panic (t321), so the gate must stay smp1 until
   these are fixed.

## Artifacts

- `/data3/xlt-logs/t325/tcg-smp4-{1,2}/` — TCG serial, qemu.err, vars, cmd.
- `/data3/xlt-logs/t321/smp4-{1,2,3}/` — new xlt smp4 runs; `/data3/xlt-logs/t321/th1-smp4-b/`
  — earlier run with the PSCI/FAR lines.
- Runners: `/data3/xlt-work/t325/tcg7g.py`, `/data3/xlt-work/t321/run7g_t321.py`.
- No repository changes.
