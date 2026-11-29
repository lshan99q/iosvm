# P2.1-P2.3: stage-1 MMU, synchronous aborts, exceptions and interrupts

P2.1 keeps the P1 contract (`-M xlt` only with `-accel xlt`, CPU-less machine, PL011, PSCI
SYSTEM_OFF/RESET) and adds the minimum EL1 architectural state and translation path needed by the
P2 fixtures. The implementation lives in `xlt/src/p2.cpp`; the QEMU machine only owns the
authoritative sysreg block and MMIO/semihosting callbacks.

## What is implemented

- `ArmSysRegs` in `hw/arm/xltm.c`: SCTLR_EL1, TTBR0/1_EL1, TCR_EL1, MAIR_EL1, VBAR_EL1, ESR/FAR/
  ELR/SPSR_EL1, SP_EL0/SP_EL1, MDSCR_EL1, DAIF, CurrentEL. The engine mirrors every write through
  `HostOps::write_sysreg`, so machine state and engine state stay identical.
- 4 KiB granule stage-1 EL1 translation: T0SZ/T1SZ and TTBR selection, L0-L3 walks, 4 KiB pages and
  2 MiB/1 GiB blocks, MAIR normal/device attributes, AF, AP[2:1] and UXN/PXN checks. MMIO is never
  cached; RAM uses the direct host pointer when translation permits it.
- 512-entry direct-mapped software TLB, indexed by `(va >> 12) & 511`; a generation counter is
  bumped on `tlbi`, SCTLR/TTBR/TCR/MAIR/VBAR writes and `ic ivau`.
- Synchronous instruction/data aborts (EC 0x21/0x25 for the current EL), including the IL bit and
  the TCG-compatible `0x96000006` WnR/translation-level encoding. The vector is `VBAR_EL1 + 0x200`
  (current EL, SPx), with ELR/SPSR/FAR/ESR/DAIF/SPSel/SP_EL1 set for EL1h.
- `eret` restores PC, NZCV, DAIF, SPSel and the SP bank; `msr spsel/daifset/daifclr` update the same
  state. `smc`, `hlT #0xf000` semihosting and PSCI `hvc #0` remain available.
- QEMU semihosting: `SYS_WRITE0` writes the guest string to the PL011 chardev; `SYS_EXIT` exits with
  its argument; any other operation is a clean fatal error instead of a silent no-op.

## Fixtures and oracle

`xlt/tests/fixtures/p2/mmu/` is the t17 P2.1 image (SHA-256
`92b291eaff109277d61b0dea6beb9eace5a35052aa39ccd1cba7d86a970991fe`). It installs L1/L2/L3 tables,
aliases `0x80080000` to `0x40200000`, takes exactly one data abort at `0x70000000`, repairs the
table, executes `dsb`/`tlbi vmalle1`/`dsb`/`isb`, and returns through `eret`.

```text
xlt-p2.1-start
alias: pa=0x0000000040200000 va=0x0000000080080000 val=0x1122334455667788
abort: esr=0x0000000096000006 far=0x0000000070000000 elr=0x0000000040081550 elr_off=0x0000000000001550 recovered=0x00000000600df00d faults=0x0000000000000001
xlt-p2.1-ok
```

`xlt/tests/fixtures/p2/semihost/` exercises `SYS_WRITE0`/`SYS_EXIT` through `hlt #0xf000` and
prints `xlt-p2-semihost-ok`.

Run both engines and compare bytes:

```sh
xlt/qemu/p2/run.sh
# ok: p2-mmu: TCG/xlt identical (259 bytes)
# ok: p2-semihost: TCG/xlt identical (19 bytes)
# ok: p2-exc: TCG/xlt identical (419 bytes)
# ok: p2-irq: TCG/xlt identical (316 bytes)
# run.sh: PASS (P2.1 MMU/fault/ERET + semihosting, P2.2 exceptions and P2.3 GICv3/timer IRQ parity)
```

The CLI path (`xlt run <elf>`) models the PL011 FR/DR registers and PSCI SYSTEM_OFF/RESET, so the
same MMU image runs without QEMU.

## P2.2: EL0/EL1 exceptions and privileged state

P2.2 extends the same engine with the exception state needed by user-mode fixtures; the machine
still owns the authoritative sysreg block, while `p2.cpp` applies the EL/vector/SP-bank rules.

- `PSTATE` keeps M[3:0], DAIF, NZCV, SPSel and IL; SPSR_EL1/ELR_EL1 carry the saved state. EL0/EL1
  and EL1h/EL1t banks are supported, including `msr spsel`, `msr daifset`, `msr daifclr` and
  `mrs daif`.
- Synchronous entry uses `VBAR_EL1 + 0x400` for exceptions from EL0 and `VBAR_EL1 + 0x200` for
  current-EL SPx exceptions. Entry saves ELR/SPSR/FAR/ESR, selects EL1h, masks DAIF and loads
  SP_EL1; `eret` validates the target EL/M/nRW fields and restores PC, NZCV, DAIF, SPSel and the
  SP bank.
- `svc` raises EC 0x15 with the 16-bit immediate in ISS and ELR pointing past the instruction.
  Lower-EL data aborts use EC 0x24 with WnR/FSC; an invalid SPSR on `eret` sets PSTATE.IL and the
  next fetch raises EC 0x0e, matching the TCG IL behaviour.
- The fixture `xlt/tests/fixtures/p2/exc/` (SHA-256
  `c9b4c53d1ca74104df2695fc405cecaa86c235fbb9e044fe7f52e2a4a6f723ae`) prints the 419-byte
  P2.2 oracle: SVC `esr=0x56000042`, lower-EL data abort `esr=0x9200000f` at
  `far=0x40203000`, DAIF `0x3c0/0x0/0x3c0`, and illegal-ERET `esr=0x3a000000`,
  `spsr=0x1003c5`, `il=1`. P2.1 MMU and semihosting output remain byte-identical.
- `xlt/qemu/p2/run.sh` compares P2.1 MMU (259 B), semihosting (19 B), P2.2 exceptions (419 B)
  and P2.3 GIC/timer (316 B) between TCG and xlt; the same images also run through `xlt run`
  with identical stdout and exit 0.

## Known limits / next stage

- Single vCPU and single GIC cluster; SGI affinity routing only targets CPU0, no 1-of-N, no
  GICv2, no secure state, no LPIs/ITS. WFI/WFE do not yet block (the engine returns to the host
  loop, which is enough for the P2.3 oracle but not a power model).
- Device IRQ input beyond PL011 SPI 33 (virtio-mmio SPI 48+i, PL011 RX) is P2.4 work; the
  `xlt_engine_set_irq` ABI is ready. PL011 RX and virtio interrupts are not exercised by P2.3.
- The xlt accelerator runs the guest without holding the BQL; MMIO callbacks take it only around
  `address_space_rw`. Timer/IRQ/QMP progress was re-checked for P2.3; P2.4 device models must keep
  the same callback discipline.
- `-M xlt` remains a CPU-less machine, not `-M virt`: the t15 spike showed that making `virt`
  legal without TCG needs CPUARMState/libxlt state synchronisation and is not a bounded change.
- The engine GIC is not a QEMU device; P2.4 must not instantiate `TYPE_ARM_GICV3`.

## P2.3: GICv3, generic timer and IRQ delivery

P2.3 moves interrupt delivery into the engine. The P2 engine owns a single-cluster GICv3
distributor/redistributor and CPU-interface model, because QEMU's real `TYPE_ARM_GICV3` CPU
interface is bound to a `CPUARMState`: `arm_gicv3_common_realize()` calls `qemu_get_cpu(i)` and
`gicv3_set_gicv3state()` (`hw/intc/arm_gicv3_common.c:395,401`), and `arm_gicv3_realize()` calls
`gicv3_init_cpuif()` (`hw/intc/arm_gicv3.c:403`), which takes `ARM_CPU(qemu_get_cpu(i))`
(`hw/intc/arm_gicv3_cpuif.c:2799,2807`). The xlt machine has no vCPU, so instantiating that device
would require a fake ARMCPU or invasive QEMU changes. The fallback was accepted by the captain; the
machine must not create a GIC device in P2.4. The engine model is in `xlt/src/p2.cpp:326`
(`gic_read`)/`:423` (`gic_write`), with the IRQ entry at `:902` (`take_irq`).

Exact address map: GICD `0x08000000` 64 KiB, GICR `0x080A0000` 128 KiB, redistributor SGI frame at
`0x080A0000 + 0x10000`; accesses outside these ranges are not treated as RAM and reach the host
MMIO path (which fails cleanly). `GICD_TYPER` reads `0x03780007` (256 INTIDs) and `ICC_CTLR_EL1`
resets to `0x8C00` in the engine model.

Implemented coverage (all single-security-state Group 1):
- GICD: `CTLR`, `TYPER`, `IIDR`, `IGROUPR<n>`, `ISENABLER<n>`, `ICENABLER<n>`, `ISPENDR<n>`,
  `ICPENDR<n>`, `ISACTIVER<n>`, `ICACTIVER<n>`, `IPRIORITYR`, `ICFGR`, `IROUTER`.
- GICR: redistributor `CTLR`, `TYPER`, `WAKER`; SGI frame `IGROUPR0`, `ISENABLER0`, `ICENABLER0`,
  `ISPENDR0`, `ICPENDR0`, `ISACTIVER0`, `ICACTIVER0`, `IPRIORITYR0..7`, `ICFGR0/1`.
- ICC: `SRE`, `PMR`, `BPR1`, `CTLR`, `IGRPEN1`, `IAR1`, `EOIR1`, `HPPIR1`, `RPR`, `SGI1R`.
- Timer: `CNTFRQ_EL0=62.5 MHz`, `CNTVCT_EL0` from `CLOCK_MONOTONIC` (16 ns ticks), `CNTP/V_CTL`,
  `TVAL`, `CVAL`, `CNTKCTL_EL1`; PPI 30 (EL1 physical) and PPI 27 (virtual), ISTATUS in CTL bit 2.
  This is a deliberate deviation from the PLAN's `QEMU_CLOCK_VIRTUAL` wording: the engine is also
  usable outside QEMU and the oracle matches TCG exactly with the host clock. P2.4 should decide
  whether deterministic replay needs a virtual-clock injection point.
- IRQ entry at `VBAR_EL1 + 0x280`, EL1h, DAIF masked; `ICC_IAR1` acknowledges, `ICC_EOIR1` drops
  the active state and recomputes `RPR`. DAIF.I, PMR and `ICC_IGRPEN1` gate delivery; a pending
  interrupt is also visible in `ICC_HPPIR1`.

The GICR_WAKER quirk is QEMU 8.2.2-specific: `ProcessorSleep` is bit 1 (reset `0x6`); the fixture
writes zero and polls `ChildrenAsleep` bit 2. GICR MMIO is intercepted before the machine callback.

### Device IRQ input

The C ABI exposes `xlt_engine_set_irq(engine, intid, level)` (`xlt/src/libxlt_c.h:55`), implemented
by `P2Engine::set_irq()` (`xlt/src/p2.cpp:1507`) which sets/clears the distributor or redistributor
pending bit. The machine wires PL011's level IRQ to it: `xltm_irq_handler()` at
`hw/arm/xltm.c:225` calls `xlt_engine_set_irq(..., 33, level)` at `:232` (PL011 is virt SPI 1).
Timer PPIs are asserted internally from the timer model. PL011 TX and RX share the same level line,
so both are wired through INTID 33; P2.4 must wire virtio-mmio SPI 48+i to the same callback. No
QEMU `TYPE_ARM_GICV3` device will exist.

### Fixture and oracle

`xlt/tests/fixtures/p2/irq/` is exp's t23 image (ELF SHA-256 `6c37156db61eba89035be2994f722ffe12aa9b958caeab0d8be61a16ab885e11`). TCG must run with `-M virt,gic-version=3`.
The exact 316-byte serial output (SHA-256 `f1c4aa2156c36d3da84d00f391a4a7a7ec17c5beed96e81e671c58fc53006893`) is:

```text
xlt-p2.3-start
cntfrq=0x0000000003b9aca0
gic: ok
timer: count=0x0000000000000001 istatus=0x0000000000000001
timer: count=0x0000000000000002 istatus=0x0000000000000001
timer: count=0x0000000000000003 istatus=0x0000000000000001
sgi: count=0x0000000000000001
hppir=0x00000000000003ff rpr=0x00000000000000ff
xlt-p2.3-ok
```

Both `xlt/qemu/p2/run.sh` (TCG `virt,gic-version=3` vs `-M xlt -accel xlt`) and `xlt run
xlt/build/fixtures/p2/irq.elf` reproduce it byte-for-byte. P2.1 (259 B), semihosting (19 B), and
P2.2 (419 B) stay identical.

### P2.4 follow-ups

- Wire virtio-mmio SPI 48+i and PL011 RX to `xlt_engine_set_irq`; add a device-IRQ fixture.
- The engine GIC is single-cluster and does not model SGI affinity routing beyond CPU0; SMP belongs
  to a later stage.
- No GICv2, no secure state, no LPIs/ITS; pflash/virtio/FDT remain out of scope for P2.3.

## P2.4 EDK2 bring-up notes

`xlt/qemu/p2/P2.4-STATUS.md` is the authoritative status.  The machine-side work
(pflash/DTB/fw_cfg/virtio-mmio/PL011/PSCI) and the engine-side fixes (A76 ID
registers, MPIDR, TPIDR, missing exception/FP sysregs, pre-MMU SVC funnel,
WFI/WFE yield, GICR_WAKER and HPPIR semantics) are in this commit.  EDK2 still
stops after its banner at `Synchronous Exception at 0x167F4`; this is a
translation fault (`far=0x48000000`, `esr=0x96000006`, `fsc=6`) and the boot gate
is explicitly not claimed.  `xlt/bench` and the P1/P2.1/P2.2/P2.3 oracles remain
green.  Reproduce the current stop with the recipe in `P2.4-STATUS.md`; use
`XLT_TRACE=1 XLT_TRACE_START=0x4600 XLT_TRACE_LIMIT=5000` for the engine
instruction stream.
