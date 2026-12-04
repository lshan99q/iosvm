# xlt P2.4 IRQ/GIC/CNTPCT verification on 274136f

Independent verification of the CNTPCT_EL0 fix (t97) plus the EL0 SVC / IRQ-ERET /
GICv3 path at commit `274136fd022250de121027225087f954acb6099f`.  No engine or
machine changes were made; this report is the only repository change.

## 1. Snapshot and build

- Snapshot: `git archive 274136f` -> `/home/lshan/xlt/t98-verify` (610 files).
- Patches in snapshot: accelerator 5,289 B sha256 `8494ec14dc6f410dee3fdb36878bcebeb39ca0be17e8319ac66c7cfdc6811ab8`,
  machine 22,747 B sha256 `82f760b54a6fe08ddcd399650e33e263317c19ab2d68dd001e49dc14c01f95c1`.
- xlt: `make -C xlt clean && make -C xlt -j16` rc 0, `xlt/build/xlt` 10,672,648 B;
  159 warning lines, all from the LLVM 18 headers, 0 from `xlt/src` or `xlt/tests`.
- Tests rc 0, five binaries: decode 654, exclusive 36, p2_idregs 66, p2_irq 35,
  vector load/store smoke.
- From-scratch accelerator: `QEMU_WORK_DIR=/home/lshan/xlt/t98-qemu xlt/qemu/build-xlt.sh`
  rc 0, 1971/1971 targets, binary `/home/lshan/xlt/t98-qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  112,278,744 B sha256 `300a4b2bd13a74f2a2f64b07c3098f773cef8324538390cadb3047c358a23069`;
  `nm` shows `xlt_excl_active` present.
- P2 parity (`xlt/qemu/p2/run.sh` with the t9 TCG build): PASS — mmu 259 B, semihost 19 B,
  exc 419 B, irq 316 B, exc-off 26 B identical.
- P1 parity (`xlt/qemu/p1/run.sh`): PASS — three images twice plus four failure paths rc 1.
- Distro firmware (`efi64.fd` + ESP + payload, `-M xlt -m 7G`, 70 s): serial 78 B
  (AAVMF banner only), rc 124 — unchanged baseline.

## 2. Counter semantics (probe fixture)

`/home/lshan/xlt/t98/probe/probe.elf` sha256
`4c9eea785281002adffdf87d849074b3a00eaf647e9b4b7fc2ecb3bff583dfca`
(MMU off, PL011 console, sync vector for the trap probe).

TCG: `-M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 256M -net none`.

| Item | TCG | xlt CLI | `-M xlt` |
| --- | --- | --- | --- |
| CNTFRQ_EL0 | 0x3b9aca0 | 0x3b9aca0 | 0x3b9aca0 |
| CNTPCT delta | 0x1298e | 0x3453751 | 0x3359ec1 |
| CNTVCT delta | 0x12947 | 0x3453750 | 0x3359ec2 |
| CNTPCT–CNTVCT delta | 0x47 (sequential reads) | 1 | 1 |
| CNTP_CTL enable read | 0x5 | 0x1 (then 0x5) | 0x1 (then 0x5) |
| CNTP_CTL after 0.1 ms | 0x5 | 0x5 | 0x5 |
| CNTP_CTL after disable | 0 | 0 | 0 |
| CNTV_CTL after 0.1 ms | 0x5 | 0x5 | 0x5 |

CNTPCT now advances and tracks CNTVCT within one tick; at 62.5 MHz the observed deltas
are in the expected millisecond-scale range.  CNTP_CTL / CNTP_TVAL / CNTP_CVAL and the
virtual counterparts behave as on TCG (ISTATUS asserted, CVAL consistent, disable clears).

**Finding F2 (medium): unsupported EL2 sysreg is silently zero, not trapped.**
Reading `cnthctl_el2` at EL1: TCG takes an undefined-instruction exception
(`trap=1`, ESR 0x02000000), xlt returns `trap=0`, value 0 (both CLI and `-M xlt`).  The
engine's unknown-sysreg default therefore violates the check "unsupported timer sysregs
must trap rather than return 0" for this register (and by construction for any other
unknown key).

## 3. GICv3 reset readbacks

Probe reads before any GICD/GICR write, then after waking the redistributor.

| Register | TCG | xlt CLI | `-M xlt` |
| --- | --- | --- | --- |
| GICD_CTLR | 0x50 | 0x50 | 0x50 |
| GICD_IGROUPR0 | 0 | 0 | 0 |
| GICR_CTLR | 0x2 | 0x2 | 0x2 |
| GICR_WAKER | 0x6 | 0x6 | 0x6 |
| GICR_IGROUPR0 | **0** | **0xffffffff** | **0xffffffff** |
| GICR_ISENABLER0 | 0 | 0 | 0 |
| GICR_ISPENDR0 | 0 | 0 (0x48000000 after timer tests) | same |

**Finding F1 (medium): GICR_IGROUPR0 reset value differs.**
TCG resets it to 0 because the virt machine's GICv3 has `security_extn=false`, so
`irq_reset_nonsecure` stays false (`hw/intc/arm_gicv3_common.c:480-484`, property set only
in the `arm_gic_common_linux_init()` secure-boot path at line 557).  xlt implements the
"no-security reset" all-ones value.  The captain's stated expectation (all ones) therefore
matches xlt but **not** the TCG oracle; t101's all-ones observation was taken later at Bds,
after firmware writes it.  Boot-visible behaviour may still converge (firmware overwrites
the register), but strict reset equivalence fails.  Code should decide which value is
intended; this report records the mismatch rather than a pass.

## 4. PPI27 gating and DAIF

`/home/lshan/xlt/t98/ppi27/irqel1.elf` sha256
`9deec62947119d0e577b6e2ae679c24ba3c2250a2898cad138c60b4c5ad19f24`
(GICv3 init, PPI27 priority 0x80, CNTV ~10 ms, stack/canary loop).

TCG and xlt produce byte-identical stdout:

```
masked_count=0x0000000000000000     # timer expired while DAIF.I=1: no handler
masked_ctl=0x0000000000000001       # enabled, ISTATUS not yet visible at this read
remask_count=0x0000000000000003     # another expiry while masked: still 3
final_count=0x0000000000000004      # unmask: fourth IRQ delivered
daif=0x0000000000000340             # D/A/F masked, I clear after restore
count=4 canary_ok=1 bad_spsr=0 sp_el0=0x400ff000 sp_ok=1
rec0..2 spsr=0x80000345             # EL1h, IRQ unmasked at entry
irqel1-ok
```

Interpretation: masked IRQs are deferred (no handler), unmask delivers them, EL1 IRQs
keep SP_EL1 (no bank switch), SP_EL0 is preserved, and the handler restores DAIF.
This covers the I=0/I=1 gating and DAIF-restore requirement.  PASS.

## 5. DEBUG P2.4 boot: ladder and 10,406-byte prefix

Command: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 12G -net none`,
`QEMU_EFI_64M.fd` + vars copy, vvfat ESP containing `EFI/BOOT/BOOTAA64.EFI`
(sha256 `90635665281d979de65cc178bb20b409a54ab395d1a0ac0f6d533090b489643a`) and
`startup.nsh`, payload 19,969,368 B sha256
`74a987b8e6f9f3aec34129f2801463669c287683e4c565403736ad9f1198d9c6` at `0xF0000000`.

xlt serial: **10,550 B** sha256
`c5bac500be95cbb7d57179a29d4932a3b53831bdd3d67ac0c4f977b8983b9628`, run 900 s.

| Marker | TCG reference (t95, 12G+ESP) | xlt |
| --- | --- | --- |
| `Loading PEIM` | 563 | 563 |
| `Loading DXE CORE` | 1,800 / 1,860 | 1,800 / 1,860 |
| `DevicePathDxe.efi` | 3,474 / 3,551 | 3,531 / 3,608 |
| `ArmTimerDxe.efi` load | 10,212 region | 10,298 |
| clear #4 (`ESC[2J`) | 24,889 / 24,935 | absent |
| `[Bds]Booting` | 24,947 | absent |
| `BdsDxe:` banner | 24,978 / 25,118 | absent |
| `== XNULOADER v3 ==` | 25,318 | absent |
| `Darwin Kernel Version` | 26,628 | absent |
| serial end | 57,321 B | 10,550 B |

xlt stops at 10,512 with `ASSERT [DxeCore] /home/lshan/xlt/qemu-` (the message is
truncated mid-path in the serial stream; the guest then stops printing).  No
`Synchronous Exception` line appears.  The engine's own stderr is empty and QEMU is
killed by the 900 s timeout.

**10,406-byte prefix check.**  Literal byte comparison against the TCG serial has 169
differences beginning at offset 1,500; they are address digits (the xlt machine loads
modules at a different base, e.g. DxeCore 0x47FF0240 vs TCG 0x47FAD240, and the heap
layout differs).  After masking all `0x…` tokens the streams agree only to byte 8,681
(masked stream), i.e. xlt literal offset 9,448: there xlt prints
`remove-symbol-file /home/lshan/xlt/qemu-` followed by a long run of 0xAF bytes, whereas
TCG prints the full `remove-symbol-file …QemuRamfbDxe.dll` path, then
`add-symbol-file …ArmTimerDxe.dll 0x33FD2B000` and continues.  The corrupted symbol-file
path is the first semantic divergence, and it is followed by the DxeCore assertion.

**Gate status: FAIL.**  The P2.4 XNULOADER/kernel gate is not reached.  Next blocker:
corrupted debug symbol-file path (0xAF filler) after the QemuRamfbDxe start failure,
followed by `ASSERT [DxeCore]` at serial offset 10,512 — the same ArmTimerDxe load window
where t105 found the protocol-database/handle corruption.  The captain's 10,406-byte
byte-identical prefix criterion is not met (divergence at 9,448; literal diffs at 1,500).

Note: a 2G+ESP run was not usable — the loader device address `0xF0000000` lies outside
a 2G RAM window, and that run stalls at 1,574 B in DxeIpl.

## 6. Verdict summary

| Check | Result |
| --- | --- |
| Clean snapshot build, tests, P1/P2 parity, distro 78 B | PASS |
| CNTPCT monotonic at 62.5 MHz, matches CNTVCT | PASS |
| CNTP_CTL/CVAL/TVAL and CNTV equivalents | PASS |
| Unsupported timer sysreg traps instead of returning 0 | **FAIL (F2)** |
| `-M xlt` GICD_CTLR 0x50, GICR_WAKER 0x6, GICD_IGROUPR0 0 | PASS |
| `-M xlt` GICR_IGROUPR0 all-ones | **MISMATCH (F1, TCG = 0)** |
| PPI27 I=0 entry / I=1 deferral / DAIF restore | PASS |
| DEBUG 10,406-byte prefix identical to TCG | **FAIL (F3, diverges at 9,448)** |
| P2.4 gate (BdsDxe/XNULOADER/Darwin) | **FAIL, DxeCore ASSERT at 10,512** |

Findings for code: F1 GICR_IGROUPR0 reset value; F2 default-zero for unknown sysregs;
F3 corrupted debug symbol-file path -> DxeCore assert (next gate blocker, same
ArmTimerDxe window as t105).

## 7. Reproduction and artifacts

- Snapshot/build: `/home/lshan/xlt/t98-verify`, accelerator `/home/lshan/xlt/t98-qemu`.
- Probe: `/home/lshan/xlt/t98/probe`; outputs `/tmp/t98/probe-{tcg,xlt-cli,xltq}.out`.
- PPI27 gating: `/home/lshan/xlt/t98/ppi27`; outputs `/tmp/t98/ppi-{tcg,xlt}.out`.
- DEBUG: `/home/lshan/xlt/t98/debug/serial.log`, TCG reference from t95
  `/home/lshan/xlt/t95/tcg-handoff.serial` (12G+ESP, 57,321 B).
- Distro: `/home/lshan/xlt/t98/distro/serial.log` (78 B).
- Logs: `/tmp/t98/p2run.log`, `/tmp/t98/p1run.log`, `/tmp/t98-tests.log`,
  `/tmp/t98-xlt-build.log`, `/tmp/t98-qemu-build.log`.
