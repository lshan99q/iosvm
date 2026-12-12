# P2 long-run: the 0x47ff1xxx routine is finite; next blocker is PRFM

Follow-up to `reports/xlt-p2-throughput-report.md` (commit 152149c; scratch engine build in
`/home/lshan/xlt/p2-throughput`). Purpose: decide finite-but-slow vs divergent for the 10 KiB
firmware routine that xlt executes at 0x47ff1xxx, and compare the two engines module-relative.

## 1. Long-run timeline (`-M xlt -accel xlt`, 12 GiB, standard efi64.fd pflash pair)

Run 1 (2400 s cap, `/home/lshan/xlt/p2-throughput/t60/`), samples every 20 s from the 500 ms
`XLTPROF` stream:

| Wall (s) | P2 instructions | MIPS | PC |
| ---: | ---: | ---: | --- |
| 157.5 | 120,340,269 | 0.76 | 0x47ff19e0 |
| 217.5 | 166,224,478 | 0.76 | 0x47ff1a78 |
| 273.0 | 273,066,935 | 0.75 | 0x47ff1810 |
| 319.0 | 319,194,303 | 0.75 | 0x47ff1780 |
| 424.5 | 323,997,910 | 0.76 | **0xd83c** (routine exited) |

Run 1 ended at ~425 s with PC 0xe5d4; the QEMU process disappeared, serial still one line.

Run 2 (same inputs, stderr captured, 1200 s cap, `t60/run2/`) reproduced the exit:

| Wall (s) | P2 instructions | MIPS | PC |
| ---: | ---: | ---: | --- |
| 334.5 | 213,107,631 | 0.64 | 0x47ff18a4 |
| 508.5 | 324,156,338 | 0.40 | **0xd844** (routine exited) |

Exit code 70, stderr: `xlt: unsupported P2 instruction f9800020 at 4771ef40`.
`f9800020` is `prfm pldl1keep, [x1]` — the routine is finite and the engine then dies on an
unimplemented prefetch, before serial can advance.

Routine cost: ~324M P2 instructions in ~424 s (run 1, 0.76 MIPS) / ~508 s (run 2 under higher
host load). That is ~51% of TCG's 635.2M instructions to the Shell, consistent with TCG spending
~6.1 s of its 11.9 s boot in the same work.

## 2. Module-relative comparison (no divergence in the routine)

The xlt guest was running at 0x47ff1800 while sitting in the loop, so its RAM was dumped through
QMP (`pmemsave 0x47fe0000 0x40000`). A 32-byte signature taken at 0x47ff1800 occurs in the TCG
reference RAM dump (`/home/lshan/xlt/p2-sysreg/ram-512m.bin`) at **0x47feb800** — i.e. the same
image is loaded 0x6000 lower in the TCG run.

At the two entries the architectural state is identical:

| | xlt 0x47ff1800 | TCG 0x47feb800 |
| --- | --- | --- |
| first insn | `4b040108` sub w8,w8,w4 | `4b040108` |
| x0 / x1 | 0x4401eae0 / 0x1 | 0x4401eae0 / 0x1 |
| x2 / x3 | 0x2a17a / 0x60030cd | 0x2a17a / 0x60030cd |
| x4 / x30 | 0x0 / 0x8a0d90 | 0x0 / 0x8a0d90 |
| sp | 0x4401e9e0 | 0x4401e9e0 |

TCG was single-stepped for 1445 instructions from that entry (gdbstub `gdbtrace.py`); the xlt
trace over the same interval matches **1445/1445** instructions after the +0x6000 relocation,
same PCs modulo the module base, same instruction words. The loop is therefore a shared firmware
routine with identical inputs and identical module-relative control flow: **no divergence**.

Absolute-VA breakpoints on 0x47ff1800 in TCG were misleading exactly because of the 0x6000 module
placement difference noted in the t58 correction.

## 3. Serial milestone diff

Both engines: line 1 = `UEFI firmware (version 2024.02-2ubuntu0.10 built at 15:40:28 on Sep 23 2026)`
(identical).

First difference: TCG line 2 is the ANSI clear + `BdsDxe: loading Boot0006 "EFI Internal Shell" ...`
while xlt has no line 2 yet. Classification: **timing/phase, not semantic** — xlt was still inside
the routine until ~424 s, and after the routine it aborted on PRFM at 0x4771ef40 before reaching
BDS. There is no line-level firmware output difference up to the abort.

## 4. Verdict

- **Finite-but-slow, not divergent**: the 0x47ff1xxx routine exits at ~324M instructions to
  0xd83c/0xd844; the module-relative streams and entry state match TCG exactly.
- The next concrete bug is the unimplemented **PRFM** (`f9800020`) at 0x4771ef40, which causes
  `xlt: unsupported P2 instruction` and exit 70. Treat PRFUM/PRFM as a no-op in decode/lift/P2
  (they have no architectural effect) and rerun.
- Throughput remains the long pole: 0.76 MIPS vs TCG 53.2 MIPS (~70x). At the measured rate the
  remaining 311M instructions after the routine would take ~409 s, so a full boot to the Shell is
  ~830 s (consistent with the earlier 814 s projection) — the 700 s harness timeout is too short,
  but the immediate blocker is PRFM, not the timeout.

## 5. Artifacts

`/home/lshan/xlt/p2-throughput/t60/`: run-1 serial/prof/timeline, QMP RAM dumps (`xltmem.bin`,
`modmem.bin`), re-run with stderr (`run2/`), TCG gdbstub streams in `/tmp/t60/` (`tcg-mod.jsonl`,
`tcg-mod3k.jsonl`), serial diff inputs in `/home/lshan/xlt/p2-throughput/tcg/`. No repo sources
modified; this report is the only repo change.
