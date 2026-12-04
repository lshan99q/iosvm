# EDK2 system-register oracle for the P2.4 boot

Status: complete. Verified against the P2.4 engine sources at HEAD `714adcd` plus code's
uncommitted `xlt/src/p2.cpp` as of 2026-11-29 08:01 (the engine changed during this task:
MPIDR_EL1 was added and the ID/cache constants were fixed while the task ran). This report adds no code;
it is the only file added to the repository.

Scope: every AArch64 system register EDK2 2024.02 reads (or writes) from the pflash firmware
images used by the P2.4 boot recipe, with the value a cortex-a76 reports under upstream QEMU
TCG, the first PC(s) where the instruction occurs, and the current xlt status. XNULOADER
(`BOOTAA64.EFI`) and the XNU payload image are included because they run next.

## 1. Method

1. **Static enumeration.** A capstone scan (`/home/lshan/xlt/p2-sysreg/scan_mrs.py`) over
   `efi64.fd` (64 MiB pflash bank 0), the ESP loader `BOOTAA64.EFI`, `payload.bin`, and a
   512 MiB RAM dump captured at the UEFI Shell. A word is a candidate when
   `(w & 0xFFF00000) == 0xD5300000`; the sysreg key is
   `((2+((w>>19)&1))<<14) | (((w>>16)&7)<<11) | (((w>>12)&0xF)<<7) | (((w>>8)&0xF)<<3) | ((w>>5)&7)`.
   Raw results: pflash 260 MRS/MSR / 122 keys (47 named), loader 117 / 32, payload 329 / 61,
   RAM 205 / 38. Most unnamed keys are data words that decode as `mrs`; they are excluded.
2. **Dynamic trace.** A QEMU gdbstub client (`/home/lshan/xlt/p2-sysreg/trace_sysregs.py`)
   single-stepped the same EDK2 boot under `-M virt,gic-version=3 -accel tcg -cpu cortex-a76`
   with the pflash pair and `/tmp/xlt.dtb`. The completed run (`dyn-full.jsonl`) recorded 617
   MRS executions at 24 distinct PCs (capped before Shell). It confirms the executed values and
   the first PC for the early-boot registers; static PCs are image offsets (pflash PC = image
   offset, loader/payload PC = image offset), RAM PCs are absolute (`0x40000000 + offset`).
3. **Canonical values.** A bare-metal probe (`/home/lshan/xlt/p2-sysreg/probe/`) reads 27
   registers on `-M virt,gic-version=3 -cpu cortex-a76` and prints them over PL011. The probe
   ELF is 75,544 B, sha256 `491f934da9dbff1fbc435bdaa2a02086b8aeb5aecfffdd6f9810918244a4846a`.
   GICv3 is mandatory (`-M virt` alone is GICv2: ID_AA64PFR0 changes to
   `0x1100000010110012` and the ICC_* reads trap).
4. **Engine status.** Extracted the `sysreg_read` switch from `xlt/src/p2.cpp` (50 keys) and
   compared constants with the probe values; state-dependent registers are marked
   "implemented (state)". "guest state" means the value depends on guest programming and is
   not a fixed model constant.

## 2. Oracle tables

Values are on cortex-a76 (QEMU 8.2.2, GICv3) and shown as 64-bit hex. Static counts are
occurrences in that image; "dyn" gives the first dynamic PC for registers actually executed
during the traced boot.

### Table A

| sysreg | key | TCG value (cortex-a76, GICv3) | occurrences (static image ×count; dynamic first pc) | xlt |
|---|---|---|---|---|
| id_aa64pfr0_el1 | `0xc020` | 0x1100000011110012 | efi64 ×1; payload ×1; dyn 0x51d4 | implemented ✓ |
| id_aa64pfr1_el1 | `0xc021` | 0x0000000000000010 | payload ×1 | implemented ✓ |
| id_aa64dfr0_el1 | `0xc028` | 0x0000000010305408 | payload ×1 | implemented ✓ |
| ID_AA64DFR1_EL1 | `0xc029` | 0x0000000000000000 | — | implemented ✓ |
| id_aa64isar0_el1 | `0xc030` | 0x0000100010211120 | payload ×1 | implemented ✓ |
| id_aa64isar1_el1 | `0xc031` | 0x0000000000100001 | payload ×2 | implemented ✓ |
| id_aa64mmfr0_el1 | `0xc038` | 0x0000000000101122 | efi64 ×3; loader ×1; payload ×2; dyn 0x521c | implemented ✓ |
| ID_AA64MMFR1_EL1 | `0xc039` | 0x0000000010212122 | — | implemented ✓ |
| id_aa64mmfr2_el1 | `0xc03a` | 0x0000000000001011 | payload ×1 | implemented ✓ |
| ID_AA64MMFR3_EL1 | `0xc03b` | 0x0000000000000000 | — | implemented ✓ |
| midr_el1 | `0xc000` | 0x00000000414fd0b1 | efi64 ×1; loader ×1; payload ×2; dyn 0x51dc | implemented ✓ |
| REVIDR_EL1 | `0xc006` | 0x0000000000000000 | — | implemented ✓ |
| ctr_el0 | `0xd801` | 0x000000008444c004 | efi64 ×4; loader ×27; ram ×4 | implemented ✓ |
| dczid_el0 | `0xd807` | 0x0000000000000004 | ram ×83 | implemented ✓ |
| clidr_el1 | `0xc801` | 0x0000000082000023 | payload ×10 | implemented ✓ |
| ccsidr_el1 | `0xc800` | 0x00000000701fe01a | payload ×11 | implemented ✓ |

### Table B

| sysreg | key | TCG value (cortex-a76, GICv3) | occurrences (static image ×count; dynamic first pc) | xlt |
|---|---|---|---|---|
| mpidr_el1 | `0xc005` | 0x0000000080000000 | efi64 ×1; loader ×1; payload ×9; ram ×1; dyn 0x51cc | implemented ✓ |
| sctlr_el1 | `0xc080` | 0x0000000030c50838 | efi64 ×14; loader ×5; payload ×10; ram ×3; dyn 0x5040 | implemented (state) |
| cpacr_el1 | `0xc082` | 0x0000000000000000 | efi64 ×1; loader ×1; dyn 0x5180 | **missing** |
| actlr_el1 | `0xc081` | unknown (not read on TCG path) | payload ×1 | **missing** |
| aidr_el1 | `0xc807` | unknown (not read on TCG path) | payload ×1 | **missing** |
| tcr_el1 | `0xc102` | 0x0000000280803518 | efi64 ×2; loader ×1; payload ×3; ram ×1; dyn 0x17ac8 | implemented (state) |
| ttbr0_el1 | `0xc100` | guest state | efi64 ×1; loader ×1; payload ×1; ram ×1 | implemented (state) |
| ttbr1_el1 | `0xc101` | guest state | payload ×1 | implemented (state) |
| mair_el1 | `0xc510` | guest state | loader ×1; payload ×1 | implemented (state) |
| vbar_el1 | `0xc600` | guest state | loader ×1; payload ×1 | implemented (state) |
| spsr_el1 | `0xc200` | guest state | payload ×1; ram ×3 | implemented (state) |
| elr_el1 | `0xc201` | guest state | efi64 ×16; loader ×1; payload ×3; ram ×3 | implemented (state) |
| esr_el1 | `0xc290` | guest state | loader ×1; payload ×8; ram ×3 | implemented (state) |
| far_el1 | `0xc300` | guest state | loader ×1; payload ×7; ram ×3 | implemented (state) |
| currentel | `0xc212` | 0x0000000000000004 | efi64 ×49; loader ×1; payload ×1; ram ×19; dyn 0x51f4 | implemented (state) |
| isr_el1 | `0xc608` | guest state | payload ×10 | **missing** |
| par_el1 | `0xc3a0` | guest state | payload ×3 | **missing** |
| pan | `0xc213` | guest state | payload ×14 | **missing** |
| fpcr | `0xda20` | guest state | loader ×1; payload ×13 | **missing** |
| fpsr | `0xda21` | guest state | efi64 ×1; loader ×1; payload ×2; ram ×3 | **missing** |
| tpidr_el1 | `0xc684` | guest state | loader ×1; payload ×129 | **missing** |
| tpidr_el0 | `0xde82` | 0x0000000000000000 | efi64 ×9; loader ×1; payload ×1; ram ×2; dyn 0x13298 | implemented (state) |
| tpidrro_el0 | `0xde83` | guest state | loader ×1; payload ×3 | **missing** |
| contextidr_el1 | `0xc681` | guest state | loader ×1 | **missing** |
| mdscr_el1 | `0x8012` | guest state | loader ×1; payload ×1 | implemented (state) |

### Table C

| sysreg | key | TCG value (cortex-a76, GICv3) | occurrences (static image ×count; dynamic first pc) | xlt |
|---|---|---|---|---|
| cntfrq_el0 | `0xdf00` | 0x0000000003b9aca0 | efi64 ×3; loader ×18; ram ×12 | implemented (state) |
| cntvct_el0 | `0xdf02` | guest state | efi64 ×3; loader ×36; payload ×5; ram ×12 | implemented (state) |
| cntv_tval_el0 | `0xdf18` | guest state | payload ×1 | implemented (state) |
| cntv_ctl_el0 | `0xdf19` | guest state | loader ×1; payload ×1; ram ×1 | implemented (state) |
| cntv_cval_el0 | `0xdf1a` | guest state | loader ×1; ram ×1 | implemented (state) |
| CNTP_TVAL_EL0 | `0xdf10` | guest state | — | implemented (state) |
| CNTP_CTL_EL0 | `0xdf11` | guest state | — | implemented (state) |
| CNTP_CVAL_EL0 | `0xdf12` | guest state | — | implemented (state) |
| cntkctl_el1 | `0xc708` | guest state | loader ×1; payload ×1 | implemented (state) |
| icc_pmr_el1 | `0xc230` | 0x0000000000000000 | loader ×1 | implemented (state) |
| ICC_RPR_EL1 | `0xc65b` | guest state | — | implemented (state) |
| icc_iar1_el1 | `0xc660` | guest state | payload ×2; ram ×1 | implemented (state) |
| icc_hppir1_el1 | `0xc662` | guest state | — | implemented (state) |
| icc_bpr1_el1 | `0xc663` | 0x0000000000000003 | loader ×1 | implemented, **init 0 vs TCG 3** |
| ICC_CTLR_EL1 | `0xc664` | 0x0000000000008c00 | — | implemented (state) |
| icc_sre_el1 | `0xc665` | 0x0000000000000007 | payload ×1; ram ×1 | implemented (state) |
| icc_igrpen1_el1 | `0xc667` | 0x0000000000000000 | loader ×2 | implemented (state) |
| daif | `0xda11` | 0x00000000000003c0 | efi64 ×2; loader ×2; payload ×35; ram ×3 | implemented (state) |

### Table D — EL2/EL3 keys present in the pflash image (not expected on the EL1 boot path)

| sysreg | key | TCG value | occurrences (efi64 ×count) | xlt |
|---|---|---|---|---|
| sctlr_el2 | `0xe080` | guest state | ×14 | **missing** |
| sctlr_el3 | `0xf080` | guest state | ×13 | **missing** |
| tcr_el2 | `0xe102` | guest state | ×2 | **missing** |
| tcr_el3 | `0xf102` | guest state | ×2 | **missing** |
| ttbr0_el2 | `0xe100` | guest state | ×2 | **missing** |
| elr_el2 | `0xe201` | guest state | ×16 | **missing** |
| hcr_el2 | `0xe088` | guest state | ×1 | **missing** |
| mdscr_el1 | `0x8012` | guest state | loader ×1 | implemented (state) |

The EL2/EL3 banked registers not listed here (SPSR/ESR/FAR_EL2/_EL3, ELR_EL3) were not found
in the pflash scan; all listed PC ranges are in the firmware's exception/EL-switch helpers.
The current P2.4 machine never enters EL2/EL3, so they are informative only; they would matter
if exception routing is extended beyond EL1.

## 3. Gaps in xlt (as of the engine sources read for this report)

Missing read keys (the engine currently returns 0 and ignores writes):

- `CPACR_EL1` 0xc082, `ACTLR_EL1` 0xc081, `AIDR_EL1` 0xc807;
- `ISR_EL1` 0xc608, `PAR_EL1` 0xc3a0;
- `PAN` 0xc213, `CONTEXTIDR_EL1` 0xc681;
- `TPIDR_EL1` 0xc684, `TPIDRRO_EL0` 0xde83;
- `FPCR` 0xda20, `FPSR` 0xda21;
- banked EL2/EL3 registers seen in the firmware (SCTLR/TCR/TTBR0/ELR/SPSR/ESR/FAR _EL2/_EL3,
  ICC_SRE_EL2/EL3). The current P2.4 machine runs EL1 only, so these are not expected to be
  read on the normal boot path; the RAM-dump exception handler image references them.

Implemented but with a wrong initial state: `ICC_BPR1_EL1` 0xc663 initialises to 0 while the
cortex-a76/GICv3 reset value is 3. EDK2 writes ICC_BPR1 during GIC init, so the impact is low,
but a probe before that write would differ.

Everything else in the table is implemented: all ID_AA64* registers, MIDR/REVIDR, CTR, DCZID,
CLIDR/CCSIDR, MPIDR (fixed during this task), and the GIC/timer/DAIF/TPIDR_EL0/SCTLR/TTBR/TCR
state registers.

## 4. Implementation order and the three most likely next blockers

1. **`CPACR_EL1` (0xc082)** — the firmware already reads it at pflash `0x5180` and writes
   FP/SIMD enable bits; xlt ignores the write and always reads 0. This is the highest-value
   missing register for the next stage: once the firmware enables FP/SIMD, any FP instruction
   will also hit the engine's unsupported-instruction path until FP is implemented.
2. **`TPIDR_EL1` (0xc684)** — `payload.bin` reads it 129 times; it carries the kernel's
   per-CPU base. The payload phase cannot proceed correctly while reads return 0 and writes
   are dropped.
3. **`FPSR`/`FPCR` (0xda21/0xda20)** — EDK2 saves/restores FP context during exception and
   context-switch code. Zero reads are benign until FP is executed, but the pair is part of
   the same FP-enable blocker as CPACR_EL1.

Next after those: `ISR_EL1`, `PAN`, `PAR_EL1` (payload kernel code), then `ACTLR_EL1`,
`AIDR_EL1`, `CONTEXTIDR_EL1`, `TPIDRRO_EL0`. The EL2/EL3 banked registers are only relevant if
exception routing into EL2/EL3 is added.

Note: the current `-M xlt` EDK2 failure (`Synchronous Exception at 0x167F4`, data abort
`far=0x48000000 fsc=6`) is a translation-fault path, not a missing sysreg; the ID-register
divergence found by t50 was the first divergence, and it is already fixed. This table is the
input for the sysreg side of the next iterations, not a diagnosis of that abort.

## 5. Verification

- Dynamic values match the probe: `ID_AA64PFR0_EL1` = `0x1100000011110012` at pflash PC
  `0x51d4`; `MIDR_EL1` = `0x414fd0b1` at `0x51dc`; `ID_AA64MMFR0_EL1` = `0x101122` at
  `0x521c`; `MPIDR_EL1` = `0x80000000` at `0x51cc`; `CPACR_EL1` reads `0x0` before EDK2's
  `0x300000` write at `0x5180`.
- The probe reproduces the task's reference values: `ID_AA64PFR0_EL1 = 0x1100000011110012`
  and `ID_AA64ISAR0_EL1 = 0x0000100010211120`.
- Engine unit test (code, t53) covers the same PFR0/ISAR0 constants; the engine constants for
  all ID/cache registers match the probe in the table above.

## 6. Reproduction

- Static scan: `python3 /home/lshan/xlt/p2-sysreg/scan_mrs.py <image> <out.csv>` (arguments in
  the script's argparse header).
- RAM dump: `python3 /home/lshan/xlt/p2-sysreg/boot_dump.py` boots EDK2 on TCG to the Shell
  prompt and issues QMP `pmemsave 0x40000000 0x20000000` (`ram-512m.bin`, 536,870,912 B).
- Dynamic trace: `/tmp/t50` and `/home/lshan/xlt/p2-sysreg/dyn-full.jsonl` contain the
  attempt-1 gdbstub runs; `trace_sysregs.py` is the client.
- Probe: `cd /home/lshan/xlt/p2-sysreg/probe && ./build.sh && <tcg qemu> -M virt,gic-version=3
  -cpu cortex-a76 -smp 1 -m 256M -accel tcg -kernel probe.elf -serial file:tcg3.out`.

Artifacts: `/home/lshan/xlt/p2-sysreg/` (scan_mrs.py, boot_dump.py, trace_sysregs.py, probe/,
mrs-*.csv, dyn-*.jsonl, oracle-table.tsv 86 rows, tableA/B/C.md). Nothing in the repository was
modified except this report.
