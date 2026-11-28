# M2/P2 report — stage-1 MMU, exceptions and GICv3/timer interrupts

SPDX-License-Identifier: MIT

Status: **PASS** for the P2.1/P2.2/P2.3 fixture oracles, P1/P2 regressions and the M1 suite on
the P2.3 working tree. The P2.3 commit is the task deliverable; this file records the evidence that
does not fit in `xlt/qemu/p2/NOTES.md`.

## Delivered

- P2.1 (`601930d`): 4 KiB-granule EL1 stage-1 walk, 2 MiB/1 GiB blocks, 512-entry software TLB,
  synchronous instruction/data aborts, EL1 vector, `eret`, HLT semihosting.
- P2.2 (`01523b6`): EL0/EL1 PSTATE and SP banks, both vector classes, `svc`, lower-EL data abort,
  illegal-ERET `PSTATE.IL` and EC 0x0e.
- P2.3: engine-owned GICv3 distributor/redistributor + CPU interface, generic timer PPIs 30/27,
  IRQ vector `VBAR_EL1 + 0x280`, DAIF/PMR/IGRPEN1 gating, IAR/EOI/HPPIR/RPR/SGI, and
  `xlt_engine_set_irq(engine, intid, level)` for device models. QEMU's PL011 qemu_irq is wired to
  INTID 33; timer PPIs are asserted by the engine.

## Why the GIC is in the engine

QEMU's `TYPE_ARM_GICV3` CPU interface is tied to a real `CPUARMState`:
`hw/intc/arm_gicv3_common.c:395` calls `qemu_get_cpu(i)` and `:401` calls
`gicv3_set_gicv3state()`; `hw/intc/arm_gicv3.c:403` calls `gicv3_init_cpuif()`, which takes
`ARM_CPU(qemu_get_cpu(i))` at `hw/intc/arm_gicv3_cpuif.c:2807`. The xlt machine deliberately has no
vCPU, so instantiating that device would require a fake ARMCPU or invasive QEMU changes. The
fallback is documented in `xlt/qemu/p2/NOTES.md` and `xlt/qemu/p2/MACHINE-SPEC.md`; P2.4 must not create a GIC
device. GICD/GICR stay at 0x08000000/64 KiB and 0x080A0000/128 KiB; accesses outside those windows
are not RAM and go to the host MMIO path, which fails cleanly.

## Register coverage

GICD: CTLR, TYPER (`0x03780007`), IIDR, IGROUPR, ISENABLER, ICENABLER, ISPENDR, ICPENDR,
ISACTIVER, ICACTIVER, IPRIORITYR, ICFGR, IROUTER.

GICR: RD CTLR/TYPER/WAKER and SGI-frame IGROUPR0, ISENABLER0, ICENABLER0, ISPENDR0, ICPENDR0,
ISACTIVER0, ICACTIVER0, IPRIORITYR0..7, ICFGR0/1.

ICC: SRE, PMR, BPR1, CTLR (`0x8C00` reset), IGRPEN1, IAR1, EOIR1, HPPIR1, RPR, SGI1R.

Timer: CNTFRQ=62.5 MHz, CNTVCT from host `CLOCK_MONOTONIC`/16 ns, CNTP/V CTL/TVAL/CVAL,
CNTKCTL_EL1; PPIs 30/27, ISTATUS in CTL bit 2. The host-clock choice is an explicit deviation from
the PLAN's QEMU virtual-clock wording; P2.3 output is byte-identical to TCG.

Device IRQ: `xlt_engine_set_irq()` is implemented by `P2Engine::set_irq()` and takes the
architectural INTID directly. `xltm_irq_handler()` (`hw/arm/xltm.c:225`) wires PL011's level line
to INTID 33 at `:232` (TX and RX share that line). P2.4 must connect virtio-mmio slot *i* to
INTID 48+i; the ABI is already ready.

## Oracles

| Fixture | bytes | sha256 | result |
| --- | ---: | --- | --- |
| P2.1 MMU | 259 | `53c45c140060a81b5806de54686cef69827c04d4aec8711f306b09d684e9d4c6` | identical TCG/xlt, rc 0 |
| P2.1 semihost | 19 | `xlt-p2-semihost-ok` text | identical TCG/xlt, rc 0 |
| P2.2 exc | 419 | `b9eef31443d4fb3e2ef5e9b9cd0ac422ae72bcf369b7687f2124650bf42b6e62` (TCG) | identical TCG/xlt, rc 0 |
| P2.3 irq | 316 | `f1c4aa2156c36d3da84d00f391a4a7a7ec17c5beed96e81e671c58fc53006893` | identical TCG `virt,gic-version=3`/xlt, rc 0 |

Both `xlt/qemu/p2/run.sh` and `xlt run <elf>` reproduce these. P1 (`xlt/qemu/p1/run.sh`) and the
M1 suite (481 decode checks plus the 26-check GIC unit test) still pass; the benchmark keeps all
five checksums with the usual host variance (9.46-10.04x across P2.3 runs).

## Patch hashes

- `xlt/qemu/patches/0001-accel-add-xlt-accelerator.patch`: 4,788 B, sha256
  `7f1600df6e51ad34e9be2fcaf469fe29f98ff9aa50dfb604548e8a171b6950e9`.
- `xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch`: 10,130 B, sha256
  `f6cc522177a45fd77ba47118bb38822e9d9875e1266ce301ad126b76ffe32eb0`.
Both apply to pristine QEMU 8.2.2 with `git apply --check --directory=qemu-8.2.2` and reproduce the
patched tree byte-for-byte; `build-xlt.sh` rebuilt the passing binary from them.

## Caveat

The QEMU patches are text patches over QEMU 8.2.2; `xlt/qemu/build-xlt.sh` rsyncs the pristine tree,
applies them (using `patch -p1` because a parent git repo can silently skip `git apply` paths),
builds the PIC `libxlt.a` and rebuilds `qemu-system-aarch64`. P2.3 does not touch the QEMU GIC or
its device tree; the only QEMU delta is the PL011 IRQ callback wiring.
