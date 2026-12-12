# GICv3 reset state and EL2 timer-register trap

SPDX-License-Identifier: MIT

## GIC reset state

The P2 GICv3 model now matches QEMU's `security_extn=false` reset:

| Register | Reset | Source |
|---|---:|---|
| GICD_CTLR | 0x50 (DS|ARE) | hw/intc/arm_gicv3_common.c:507 |
| GICD_TYPER | 0x037a0008 | QEMU GICv3, 256 INTIDs |
| GICR_WAKER | 0x6 | hw/intc/arm_gicv3_common.c:470 |
| GICR_CTLR | 0x2 | QEMU redistributor reset |
| GICR_IGROUPR0 | 0x0 | hw/intc/arm_gicv3_common.c:480-485 |
| ICC_BPR1_EL1 | 7 | GICv3 reset |

`GICD_IGROUPR0` (SGIs/PPIs) is RAZ/WI; SPI banks use the architectural
absolute INTID (`id / 32`), not `(id - 32) / 32`.

Verified by `xlt/tests/p2_irq_test.cpp` (41 checks) and the P2.3 GIC/timer
fixture, which remains byte-identical to TCG (316 bytes).

## EL2 timer sysregs from EL1

`xlt/src/p2.cpp` now checks the raw keys for `CNTHCTL_EL2` (0xe708),
`CNTHP_TVAL_EL2` (0xe710), `CNTHP_CTL_EL2` (0xe711), and
`CNTHP_CVAL_EL2` (0xe712) before normal MRS/MSR handling. From EL1/EL0
they take an exception at `VBAR_EL1 + 0x200` (current EL SPx); the faulting
instruction is not executed and the handler can advance ELR.

### Deviation from the task text: ESR EC is 0, not 0x18

The task text expected EC=0x18 (trapped MSR/MRS). I measured the actual
TCG machine (`qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76`,
no EL2 implemented): the exception syndrome is **0x02000000**, i.e.
EC=0 (uncategorized/undefined) with IL=1, not 0x18. Because the xlt
machine is also EL0/EL1-only, `take_exception(0x00, 0, ...)` matches TCG;
reporting EC=0x18 would not match the oracle. The vector still goes to
VBAR_EL1+0x200, and the trap is precise (ELR points at the MRS).

Fixture: `xlt/tests/fixtures/p2/el2trap/{start.S,main.c,link.ld,build.sh}`.
The handler saves all GPRs, prints the trap state, advances ELR by four,
ERETs, and prints `after-mrs`. TCG and xlt produce the exact same 4-line
output, sha256 `ebd94c9a5255c14152ac42ad70088fcf828d3dbe791f2e94f789a5cafdbcf84c`:

```
el2trap-start
trap esr=0x0000000002000000 elr=0x0000000040081494 spsr=0x00000000600003c5
after-mrs x1=0x123456789abcdef0
el2trap-ok
```

## Regression results

- `make -C xlt test`: PASS, 5/5 binaries (decode 654, exclusive 36,
  p2_idregs 66, p2_irq 41, vector smoke).
- `xlt/qemu/p2/run.sh --engine xlt --only p2`: PASS,
  259/19/419/316/26 bytes, all identical to TCG.
- `xlt/qemu/p1/run.sh`: PASS (parity, determinism, failure paths).
- Distro AAVMF 2G, 60 s: 78-byte banner unchanged.
- DEBUG AAVMF 2G with GIC reset 0: reaches 10,455 bytes and the ArmTimerDxe
  window (`Loading driver ... ArmTimerDxe.efi`), then hits
  `ASSERT [DxeCore] Pool.c(730): Tail->Signature == 'ptal'`. This is after
  the ArmTimer window and is the next root-cause item (t110); the GIC
  reset change itself reaches the expected window.

No commit was made; the t104 watch/stop debug instrumentation still in
`xlt/src/p2.cpp` is unrelated and left uncommitted.
