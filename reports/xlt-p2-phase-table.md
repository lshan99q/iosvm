# P2 phase table: xlt stops before DXE driver dispatch, not in notify matching

Status: investigation report for t64 follow-up. No engine patch, no commit.

## Method

- **xlt**: one full `-M xlt -accel xlt` 420 s boot (AAVMF + ESP + payload) with
  `XLT_TRACE=1` covering `0x4791b8d8..0x4791ba00` (install helper and its
  `CoreRegisterProtocolNotify` call). Serial: 127 B, banner + `Synchronous
  Exception at 0x479219D4`. Logged 261 instruction lines, 4 helper entries.
- **xlt PCTRACE**: one full 420 s boot with `XLT_PCTRACE`; hit the 16M-record cap
  before the event path, so it is not usable for these late functions. No
  conclusion drawn from it.
- **TCG**: one 60 s full boot with a QEMU TCG plugin counting instruction
  execution at the TCG addresses. The plugin observed 311,268 instructions and
  12,809 in the `0x47800000..0x47a00000` range, but **all target counts were
  zero**, while the same run reached `XNULOADER v3` and serial showed BdsDxe.
  The plugin's `qemu_plugin_insn_vaddr` evidently does not report the same
  virtual addresses as the gdbstub measurements. Therefore the TCG column below
  uses exp t68's gdbstub counts (reported in `reports/xlt-p2-proto-notify.md`);
  this run is not presented as an independent TCG count.

## Call counts

TCG addresses are exp t68 gdbstub counts; xlt addresses are TCG + 0x43000.
`n/c` = not independently counted in this run.

| function | TCG | xlt |
|---|---:|---:|
| install helper `0x478d88d8` / `0x4791b8d8` | n/c | **4** (full trace) |
| install notify walk `0x478e4bcc` / `0x47927bcc` | 431 | n/c (4 installs call it) |
| `CoreInsertEvent` `0x478e4b68` / `0x47927b68` | 38 | **2** (t66/t68 traces) |
| `CoreSignalEvent` `0x478e7b70` / `0x4792ab70` | 38 | **1** (t68 trace) |
| dispatch notify `0x478dfa7c` / `0x47922a7c` | 539 | **2** (t68 trace) |
| CreateEventEx `0x478e73f0` / `0x4792a3f0` | 68 | **15** (registration dispatcher) |
| RegisterProtocolNotify `0x478d5648` / `0x47928648` | 27 | **15** (registration dispatcher) |
| BdsDxe registration `0x478de744` / `0x47921744` | n/c | **>=15** (17 dispatcher passes) |
| protocol-notify callback `0x478e52ec` / `0x479282ec` | 8 | **0** |

xlt install-helper entries (x0 = GUID pointer, x1 = interface, x2 = caller return):

```
0x4792fdd8
0x479301f0
0x479301e0
0x479301d0
```

All four calls pass `x1=0x78` and return via `x2=0x47915e6c`. The helper is
reached, so the basic install function is not missing.

## Verdict

**A — drivers are never dispatched.** BdsDxe itself runs (it creates 15
protocol-notify registrations), and the DXE core installs four protocols, but
xlt then stops making progress: only 4 `CoreInstallProtocolInterfaceNotify`
entries versus TCG's much larger install population (t68 measured 27
`CoreRegisterProtocolNotify` and 431 notify-walk entries), and the four
protocol-notify events that were created are never signalled because their
protocols are never installed. The notify list/queue code is byte-identical and
registration nodes are correct; this is not a notify-walk implementation break.

The last successful function before the missing phase is the install helper
`0x4791b8d8` (4 calls), followed by the BdsDxe registration dispatcher
`0x4792a608` (15 `CreateEventEx` + register calls). No driver install occurs
after that.

The fault at `0x479219D4` is downstream: the missing protocol interface leaves
`gCpu` (`0x47931930`) zero; `0x479219d0` loads it and `ldr x1,[x0]` faults with
FAR=0. `gHandleList`/protocol database size was not dumped in this run.

## Next step

Instrument the DXE dispatcher/FV path (not the notify code): log
`CoreInstallProtocolInterfaceNotify` callers and the dispatcher's driver list,
and check whether the FV protocol/driver discovery path ever runs. A second
phase table should count:
`CoreDispatcher` / `CoreFvFindNextFile` / `LoadImage` / `StartImage` in both
engines, then dump the protocol database at the fault. Fix should target driver
dispatch, not event queue insertion.
