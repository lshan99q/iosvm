# t327 — SMP4/SMP2 forensics with QMP and the 2-core ladder

## Environment

- xlt: t321 clean build at `fc0be5c` (`/data3/xlt-work/t321/verify`, xlt sha `4a4ac723…`),
  QEMU `/data3/xlt-work/t321/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  (`117,930,928 B`, 1971/1971), `-M xlt -accel xlt -cpu cortex-a76`, 7G, debug pflash
  `efi64.fd`, fresh `vars-base.fd`, ESP `/data2/xlt-work/t133/esp`, payload @0xF0000000,
  `XLT_JIT_THRESHOLD=1`.
- Runner `/data3/xlt-work/t327/run7g_qmp.py`: adds
  `-qmp unix:<dir>/qmp.sock,server=on,wait=off`; on timeout it probes QMP **before**
  terminating; on normal exit it probes after; it saves `serial.tail` (last 2 KB), full
  `qemu.err`, `meta.json` (rc/end/wall/bytes/sha/load) and `qmp.json`.
- Logs `/data3/xlt-logs/t329/qmp-smp4-{1,2,3}/`, `/data3/xlt-logs/t329/qmp-smp2-{1,2,3}/`.

Important correction to the task text: t329 does not exist in the shared list; this work is
**t327** (claimed as t327, attempt `1e97f346`).

## Run matrix (all rc = QEMU process rc; rc70 = engine exit, rc0 = guest reset/END OF LOG)

| run | smp | end | rc | wall | serial | sha256 | stop class |
|---|---|---|---|---|---|---|---|
| qmp-smp4-1 | 4 | timeout | 70 | 300.2 s | 13,735 B | `3286452a…` | FAR = ASCII digits + `psci: cpu 1 did not stop`; 7 nested panics |
| qmp-smp4-2 | 4 | exit | 0 | 189.5 s | 34,794 B | `58d6b779…` | nested panic at `_sleh_synchronous_sp1` + Stackshot END |
| qmp-smp4-3 | 4 | exit | 0 | 189.4 s | 34,664 B | `277f901d…` | nested panic ("Synchronous exception taken") + Stackshot END |
| qmp-smp2-1 | 2 | exit | 0 | 161.7 s | 22,405 B | `ea9002d5…` | nested panic cascade (entry 3/4, `_panic_with_options`/`__cnputs`), "exceeds limit 5", END |
| qmp-smp2-2 | 2 | exit | 0 | 186.1 s | 32,370 B | `3ae7a683…` | nested panic at `_sleh_synchronous_sp1` + Stackshot END |
| qmp-smp2-3 | 2 | timeout | 70 | 300.2 s | 14,110 B | `0600ae41…` | serial cut mid VM-zone print, 2 nested panics, no engine stderr |

- **0/6 reached `launchd` / `errno 8`.** So `-smp 2` is **not stable** on this build:
  2/3 die in nested panics, 1/3 hangs at 300 s. Per the task condition, the 12G `-smp 2`
  ladder was **not** run.

## QMP findings (`-M xlt`)

- `qmp_capabilities` → `{"return":{}}`; `query-status` → `{"status":"running", ...}`
  (both on the smp4-1 timeout probe and on a live attach to smp2-3 while it ran).
- `query-cpus-fast` → `{"return": []}` — **no QOM CPU objects** are exposed.
- `human-monitor-command info registers` → `No CPU available`.
- Runs that exited before the probe produce `ConnectionRefusedError(111)` after the
  process is gone — recorded in `qmp.json` for qmp-smp4-2 etc.
- Conclusion: QMP is usable for machine state but **cannot** give per-vCPU registers under
  `-M xlt` (consistent with t325's no-gdbstub/CPU finding). Live probe saved at
  `/data3/xlt-logs/t329/qmp-smp2-3/qmp-live.json`.

## Failure forensics

Marker counts across the six runs: `ENGINE_LOST_PC` **0/6**, `lock_mtx.c:194` **0/6**,
`sleh.c:1873` **3/6** (smp4-2, smp4-3, smp2-2); `qemu.err` contained no `xlt:` lines in any
run. Symbolization uses `/data3/xlt-logs/t264/kernel.syms`.

### Class A — FAR is console ASCII, then PSCI refuses to stop cpu1 (qmp-smp4-1)

Serial tail:

```
x28: 0x0  fp: 0xfffffffbc4bbb2d0  lr: 0xfffffff0072cfa48  sp: 0xfffffffbc4bbb1f0
pc: 0xfffffff0072f581c  cpsr: 0x604003c4  esr: 0x96000005  far: 0x3534313638340000
psci: cpu 1 did not stop: it is left running
```

- `esr 0x96000005` = EC 0x25 (data abort from lower EL), ISS 5 (level-1 translation fault).
- `far 0x3534313638340000` is ASCII `"541684\0"` — a pointer/stack slot holding the digits of
  a printed number, not a VA. (t321 `th1-smp4-b` had `far 0x3130333637000000` = `"10367"`;
  the value changes per boot, matching text produced by the panic printer.)
- `pc 0x2f581c` = `___doprnt.specialized.2+0x534`; `lr 0x2cfa48` =
  `_handle_debugger_trap+0x3cc` — the reported frame is inside the printf/debug path.
- 7 nested panics by the time of the timeout; engine wrote nothing to stderr (no
  `ENGINE_LOST_PC` this time).

### Class B — nested sync/instruction-fetch panic in the IRQ handler path (smp4-2/3, smp2-2)

Representative lines:

```
panic(cpu 0 caller 0xfffffff007af7224): Kernel instruction fetch aboNested panic detected - entry count: 2 ...
irq handler 0xfffffff0074739c4 changed preemption level from 1 to 2 @sleh.c:1873
** Stackshot Succeeded ** ... == END OF LOG ==
```

- `0xaf7224` = `_sleh_synchronous_sp1` (panic while taking/handling a synchronous exception);
  smp4-3's text is `Synchronous exception taken while S...`.
- `0x4739c4` = `_gic_irq_handler` — the IRQ handler raises the preemption level from 1 to 2,
  the exact marker t325 saw. `sleh.c:1873` appears in 3/6 runs.
- The panic text is interleaved with `Nested panic detected` because the panic printer itself
  faults (console/`__cnputs` path), so the serial is truncated/mixed — the first panic is
  therefore not reliably readable from serial alone.

### Class C — nested cascade hits the limit (qmp-smp2-1)

```
Nested panic detected - entry count: 3 panic_caller: 0xfffffff00742454c
Nested panic detected - entry count: 4 panic_caller: 0xfffffff00742454c
Nested panic count exceeds limit 5, machine will reset or spin
== END OF LOG ==
```

- `0x42454c` = `__cnputs` — panic re-enters the console put routine.
- This class ends in firmware/kernel reset, no launchd.

### Class D — 300 s hang mid VM-zone print (qmp-smp2-3)

- Serial stops inside a `[455442.…]: zone_meta …` block (14,110 B), 2 nested panics earlier;
  `qemu.err` empty; QMP still answers `running` at the timeout probe.

## Answers

1. **smp4 ×3**: one class-A 300 s hang, two class-B nested panics; no launchd.
2. **smp2 ×3**: one class-C cascade, one class-B nested panic, one class-D 300 s hang;
   **not stable** — the 2-core ladder does not reach the SMP1 parity line.
3. QMP: state yes, registers no; `-M xlt` has no CPU objects/HMP `info registers`.
4. Marker capture: `ENGINE_LOST_PC`/`lock_mtx` did not occur this round (were t325/t320
   classes); `sleh.c:1873` and `_gic_irq_handler` did, plus panic re-entry in `__cnputs`
   and `___doprnt`. These point at IRQ/preemption/console re-entry under SMP, not at a
   single guest instruction.
5. 12G `-smp 2` was skipped because smp2 is unstable (task condition).

## Artifacts

- `/data3/xlt-logs/t329/qmp-smp4-{1,2,3}/` and `qmp-smp2-{1,2,3}/`: full `serial.log`,
  `serial.tail`, `qemu.err`, `meta.json`, `qmp.json`; `qmp-smp2-3/qmp-live.json`.
- Runner `/data3/xlt-work/t327/run7g_qmp.py`.
- No repository changes.
