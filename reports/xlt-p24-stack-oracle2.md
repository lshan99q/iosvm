# P2.4 oracle 2: TCG SPSel/EL audit and CoreFreePoolI canary-check bytes

Task: t121 (attempt 40311fb3-338f-43f3-bd77-93cc0272ecc7), follow-up to t120.
Scope: scratch only; this report is the only repo file. No engine/QEMU source changes.

## Setup

- Firmware: t112 minimal M0 pflash pair, `/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd`
  sha256 `39143b63e52bf91ba2d9ad1235b4c61ac678d911468de3cc76b897ab513bd725`
  (+ `QEMU_VARS_64M.fd`).
- Emulator: pristine QEMU 8.2.2 `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`,
  `-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 2G -net none -nographic -monitor none`.
- Full exception stream: `-d int,guest_errors -D int-tcg.log`, serial to `serial-tcg.log`,
  90 s timeout; serial reached `Shell>` at 24,860 B.
- Register sampling: gdbstub `-S -gdb tcp:127.0.0.1:12645`; software breakpoints at the IRQ
  vector second instruction (`0xbfd35a84`) and at the CoreFreePoolI canary `b.eq`
  (`0x4786f084`); at each stop read the `g` packet plus `SPSR_EL1`/`ELR_EL1`/`SP_EL0`/`SP_EL1`
  via `p` packets. QEMU re-stops at a `Z0` breakpoint, so each stop was followed by a manual
  single-step over the breakpoint before continuing. 620 IRQ entries and 3 canary checks
  sampled; raw JSON `partAB.json`.

## Part A: SPSel/EL audit

Full `-d int` stream (all exceptions, not sampled):

| item | count | detail |
|---|---|---|
| exceptions | 8,953 | 100% `IRQ` |
| `from EL` | 8,953 | all `from EL1 to EL1` |
| handler `PSTATE` | 8,953 | all `0x3c5` = EL1h, SPSel=1, DAIF masked |
| returns | 8,953 | all `Exception return ... EL1 to EL1`, target PC == ELR |

The M0 boot produces no SVC/SMC/abort exceptions at all, so this stream is the complete
exception-entry population for the boot.

gdb-sampled 620 IRQ entries (spread from early PEI through Shell; 212 distinct interrupted PCs):

| field | observed |
|---|---|
| handler `PSTATE` (CPSR) | `0x3c5` in 620/620 (EL1h, SPSel=1) |
| `SPSR_EL1` M[3:0] | `0x5` (EL1h) in 620/620 |
| `SPSR_EL1` values | `0x20000205` x37, `0x60000205` x476, `0x80000205` x59, `0x00000205` x26, `0x40000205` x21, `0xa0000205` x1 |
| EL1t (M=4) entries | **0** |
| EL0t (M=0) entries | **0** |
| `SP_EL0` | constant `0xbfd3b180` in 620/620 |
| `SP_EL1` range | `0x4785e380` .. `0x4785ee20` |

Sample rows (first five entries plus the entry that interrupts CoreFreePoolI):

| # | ELR (interrupted PC) | SPSR_EL1 | SP_EL0 | SP_EL1 | handler PSTATE |
|---|---|---|---|---|---|
| 1 | `0xbfd14034` | `0x20000205` | `0xbfd3b180` | `0x4785ed90` | `0x3c5` |
| 2 | `0xbfd14644` | `0x60000205` | `0xbfd3b180` | `0x4785ed10` | `0x3c5` |
| 3 | `0x47873ee8` | `0x80000205` | `0xbfd3b180` | `0x4785e8f0` | `0x3c5` |
| 4 | `0x47860f2c` | `0x00000205` | `0xbfd3b180` | `0x4785e8e0` | `0x3c5` |
| 5 | `0x47869df0` | `0x60000205` | `0xbfd3b180` | `0x4785ed90` | `0x3c5` |
| 16 | `0x4786f0a4` (CoreFreePoolI+0xC0) | `0x40000205` | `0xbfd3b180` | `0x4785e790` | `0x3c5` |

**Answer:** TCG never enters the exception vector from, or returns to, EL1t during the M0
boot: every sampled exception has handler state EL1h and `SPSR_EL1` EL1h, and the full
8,953-entry log contains only EL1->EL1 transitions with handler PSTATE `0x3c5`. All
interrupted contexts are EL1h (never EL0 either). Sampling cannot prove that no
IRQs-masked EL1t stretch exists anywhere, but there is no observation of EL1t and EDK2
AArch64 has no reason to run EL1t. The xlt `eret` SPSel-bank bug therefore cannot explain
the CoreFreePoolI canary failure unless xlt itself deviates into EL1t; the bug is not
engaged by this path in TCG.

Note: the one TCG IRQ inside CoreFreePoolI happened at ELR `0x4786f0a4`, with
`SP_EL1=0x4785e790` and `SPSR_EL1=0x40000205` (EL1h). xlt's nested IRQ at
`0xbfd34f18` (t114) is in the vector stub, not inside CoreFreePoolI.

## Part B: exact canary-check bytes (runtime read from the loaded M0 image)

DxeCore is loaded at `0x4785f000` (add-symbol-file base `0x47860000`, VMA + 0x1000), so
VMA `0x10060..0x10090` maps to runtime `0x4786f060..0x4786f090`. The bytes below were read
from guest memory with gdb `m` (not from a possibly stale map), from the same firmware
sha256 `39143b63...` used by the xlt failing run. The 48-byte window has sha256
`fda648ffbee4e2b2a5992346fabe9812630adcfd47c50a6c1e3d5887e39a618c` and is byte-identical to
the build-tree `DxeCore.dll` (sha256 `1522dd6118b39b361889e7062f0878885367cb5b4e8f69ddb4a96635b5e745c6`)
at VMA `0x10060..0x10090`, i.e. the runtime image is that build.

```
4786f060: d28058c1  mov  x1, #0x2c6
4786f064: 97ffc4c4  bl   0x47860374          ; DebugAssert
4786f068: d2800040  mov  x0, #0x2
4786f06c: f2f00000  movk x0, #0x8000, lsl #48
4786f070: b00000c1  adrp x1, 0x47888000
4786f074: f9400fe3  ldr  x3, [sp, #0x18]        ; canary slot
4786f078: f942c822  ldr  x2, [x1, #0x590]       ; __stack_chk_guard at 0x47888590
4786f07c: eb020063  subs x3, x3, x2              ; flags-setting instruction
4786f080: d2800002  mov  x2, #0
4786f084: 540019a0  b.eq 0x4786f3b8              ; CoreFreePoolI+0x3d4 (pass target)
4786f088: 97ffca68  bl   0x47861a28             ; __stack_chk_fail
4786f08c: b9400aa0  ldr  w0, [x21, #0x8]         ; return address xlt printed: 0x4786f08c
```

Findings:

- Flags are set by `subs x3, x3, x2` at `0x4786f07c`; the only conditional branch in the
  region is `b.eq 0x4786f3b8` at `0x4786f084` (no `b.ne`). On the passing case
  `x3 == x2`, so **expected NZCV = 0b0110 (N=0, Z=1, C=1, V=0)** and the branch is taken.
- `b.eq` was hit 3/3 times with CPSR `0x600003c5` (NZCV = 0110, so Z=1,C=1) and
  `[sp+0x18] = 0x0000000000000aff`, `__stack_chk_guard` at `0x47888590` = `0x0000000000000aff`,
  so the compare passes. `x1 = 0x47888000` (adrp page base), `x2 = 0` and `x3 = 0` after
  `subs` (the `mov x2,#0` executes before `b.eq`). t120's 40/40 passing checks agree.
- Guard symbol value: `0x0AFF`; canary slot offset `[sp+0x18]` confirmed by the `ldr`.
- xlt printed `0x4796e08c` = DxeCore loaded `0x4795e000` + VMA `0x1008c`, which is the
  return address after `bl __stack_chk_fail` at `0x10088`. xlt therefore took the
  canary-mismatch path; TCG at the same site never does.

## Conclusion for t119

The canary-check instruction bytes are unambiguous and identical in the shipped M0 image
and the build tree. TCG always takes the equal branch and never runs EL1t. So if xlt hits
`__stack_chk_fail` here, either the CoreFreePoolI frame was actually corrupted (the nested
IRQ at the vector stub is the known candidate) or xlt's lifted semantics for
`ldr/ldr/subs/b.eq` in this sequence differ. To discriminate, capture on the xlt side:
`SP`, `[SP+0x18]`, `__stack_chk_guard` (`xlt DxeCore base + 0x29590`), `NZCV`, and the
interrupted `ELR` at `xlt DxeCore base+0x10074 / 0x1007c / 0x10084`, plus the same at the
IRQ that interrupts CoreFreePoolI (TCG's is ELR `0x4786f0a4`, `SP_EL1=0x4785e790`).

## Artifacts

All under `/data3/xlt-logs/t121/` (raw logs kept out of the repo):

| file | sha256 |
|---|---|
| `serial-tcg.log` (24,860 B, Shell>) | `18cecec5a271e7590666fc8b55cfa8be53c41d22d67f88483c737c684d27ba5f` |
| `int-tcg.log` (8,953 IRQ entries) | `7abede4911021286acd0157553c0dee9c51a4e93f62edd24f7dd86a6353431c1` |
| `serial-partAB.log` | `f71fa4501fafce728d57ed3bffbbeda7da3613953bf2afc338754ee43bb15807` |
| `partAB.json` (620 vector + 3 canary samples) | `c3499067d435f60c0f392fe7da6e39195f40993109b35da75a146cb50cea8e16` |
| gdbstub `target.xml` / `system-registers.xml` | `b57c5bf0...` / `b39c356a...` |

Scripts: `/data2/xlt-work/t121/partA_B.py` (RSP sampler), `probe_regs.py`,
`get_sysregs_xml.py`. Repo state: this report only; no commits, no engine changes.
