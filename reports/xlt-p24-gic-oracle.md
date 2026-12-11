# TCG GICv3 oracle at the BdsDxe wait (t101)

Purpose: ground-truth GIC state for the engine's group-gate investigation (t94).
Scratch: `/home/lshan/xlt/t101/`; no code changes, no commit.

## 1. How the state was captured

- Recipe: DEBUG ArmVirtQemu (`QEMU_EFI_64M.fd`, sha256
  `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11`) with the
  working P2.4 ESP (`/home/lshan/xlt/t95/esp`: XNULOADER `BOOTAA64.EFI` +
  `startup.nsh`; payload sha 74a987b8…) and `/tmp/t61/xlt.dtb`, 12G, TCG:
  `-M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 12G
   -net none`, pflash EFI + vars copy, vvfat ESP + virtio-blk, loader payload at
   `0xF0000000`, no `-no-reboot` differences.
- The run was stopped in the BdsDxe wait window: serial is pinned at **24,947 B**
  (clear #4 at 24,935; `[Bds]Booting` comes only at 5.765 s) and `info registers`
  shows `PC=0x33fd35204` (the `wfi` tail from t95). Stop time 0.865 s.
- Read method: QMP `stop`, then **gdbstub `m` packets with 4-byte reads** (a
  Python RSP client); `info registers` for PSTATE.
  Important: HMP `xp`/`pmemsave` issue 8-byte / 1-byte accesses; the GICD rejects
  them (`gicv3_dist_badread ... size 8`) and returns zeros. That is why a naive
  monitor dump shows all-zero GICD. ICC_* sysregs are not in QEMU's gdb
  `system-registers.xml`, so they were taken from QEMU trace events
  (`-trace enable=gicv3_icc_*`), which log the values firmware writes.

## 2. Values at the wait

GICD (0x08000000, 4-byte reads):

| register | value |
| --- | --- |
| GICD_CTLR | `0x00000052` |
| GICD_TYPER | `0x037a0008` |
| GICD_IIDR | `0x0000043b` |
| GICD_IGROUPR0 | `0x00000000` |
| GICD_ISENABLER0 | `0x00000000` |
| GICD_ISPENDR0 | `0x00000000` |
| GICD_IPRIORITYR0 / R6 | `0x00000000` / `0x00000000` |
| GICD_ICFGR0 / ICFGR1 | `0x00000000` / `0x00000000` |

GICD_CTLR = 0x52 => `DS` (bit 6) = 1, `ARE` (bit 4) = 1, `EnableGrp1NS` (bit 1) = 1,
`EnableGrp0` (bit 0) = 0. This is the raw single-security-state value; because
DS=1 the NS-view masking in `gicd_readl` does not apply.

GICR (CPU0, RD frame 0x080A0000; SGI frame 0x080B0000):

| register | value |
| --- | --- |
| GICR_CTLR | `0x00000002` |
| GICR_IIDR | `0x0000043b` |
| GICR_TYPER | `0x0000000001000011` (ProcessorNumber 0, Last) |
| GICR_STATUSR | `0x00000000` |
| GICR_WAKER | `0x00000006` |
| GICR_IGROUPR0 | `0xffffffff` |
| GICR_ISENABLER0 | `0x6c000000` (PPI 30, 29, 27, 26) |
| GICR_ISPENDR0 | `0x00000000` |
| GICR_IPRIORITYR0..7 | all `0x80808080` (priority 0x80 each) |
| PPI27 / PPI30 priority | `0x80` / `0x80` |
| GICR_ICFGR0 / ICFGR1 | `0xaaaaaaaa` / `0x00000000` |

CPU side:

- `PSTATE=0x60000205` => EL1h, D=1, A=0, **I=0**, F=0 (IRQs unmasked).
- ICC_* (from QEMU traces during the same boot):
  `ICC_BPR1_EL1=0x7`, `ICC_PMR_EL1=0xff`, `ICC_IGRPEN1_EL1=0x1`; no ICC_CTLR
  write was traced (reset/unchanged). QEMU also shows the GIC working earlier in
  the boot: `ICC_IAR1_EL1` read 0x1b (PPI27) and `ICC_EOIR1_EL1` write 0x1b.
- At this exact stop there is **no pending PPI** (`GICR_ISPENDR0=0`): the 5.1 s
  Bds wait is the CNTPCT/WFI timer path from t95, not an IRQ wait.

## 3. Implied reset / group semantics to match

QEMU 8.2.2 `hw/intc/arm_gicv3_common.c` reset:

```c
/* no security extensions (virt default) */
s->gicd_ctlr = GICD_CTLR_DS | GICD_CTLR_ARE;        /* line 507: 0x40|0x10 */
cs->gicr_waker = GICR_WAKER_ProcessorSleep | GICR_WAKER_ChildrenAsleep; /* 0x6 */
if (s->irq_reset_nonsecure) cs->gicr_igroupr0 = 0xffffffff; else ... = 0;
```

- With security disabled, GICD_CTLR resets to `DS|ARE` = 0x50; firmware adds
  `EnableGrp1NS` to reach 0x52. An engine modelling no-security must set DS=1 so
  the NS view and the raw register agree.
- Affinity routing (ARE) is always on, so **GICD_IGROUPR0 for SGIs/PPIs reads
  RAZ/WI (0)** and must not be used to decide PPI grouping; the authoritative
  PPI group register is **GICR_IGROUPR0**, observed `0xffffffff` (all Group 1).
- PPI27 is enabled in `GICR_ISENABLER0` (bit 27), priority 0x80, group 1;
  ICC_PMR=0xff and ICC_IGRPEN1=1, so with IRQs unmasked a pending PPI27 would be
  taken. At the stop it is simply not pending. GICR_WAKER reads 0x6 (the
  ProcessorSleep/ChildrenAsleep QEMU encoding documented in t23).
- Engine symptom (GICD_CTLR=0x12, IGROUPR0=0 treated as Group0, only Group1
  enabled) matches a model that (a) omits the no-security DS reset bit and
  (b) consults the GICD group register instead of GICR_IGROUPR0 for PPIs;
  matching this oracle means: reset GICD_CTLR=0x50, GICR_IGROUPR0=0xffffffff,
  GICR_WAKER=0x6, and gate PPI delivery on GICR group+enable+pending, PMR and
  IGRPEN1, not on GICD_IGROUPR0.

## 4. Reproduction

`python3 /home/lshan/xlt/t101/run2.py` starts the recipe, polls the serial for
the 24,947 B wait, QMP-stops, reads GICD/GICR through gdb 4-byte `m` packets,
QUITs. Captured JSON: `/home/lshan/xlt/t101/state2.json`; traces
`icc-trace.err`; serial `tcg-q2.serial` (sha256
`9a29becb15a2f9f9…`, 24,947 B).

Gates: check-links 57 pre-existing problems over 415 refs (no report problems);
provenance-check clean (614 tracked). Only this report was added.
