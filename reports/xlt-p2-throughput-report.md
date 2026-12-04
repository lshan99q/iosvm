# xlt P2 post-MMU throughput and the 0x47ff18xx hotspot

Baseline commit: 152149c ("feat(xlt): fix P2 firmware instruction and sysreg gaps").
Builds measured: `xlt/build/xlt` 10,473,072 B, `qemu-8.2.2-xlt-build/qemu-system-aarch64`
112,081,600 B (both 2026-11-29). TCG: pristine QEMU 8.2.2 plus a plugin-enabled build
(`/home/lshan/xlt/p2-throughput/qemu-tcg-plugins`, `tests/plugin/libinsn.so`).

## 1. TCG instruction count and wall time to the UEFI Shell

Inputs: `efi64.fd` pflash pair with a fresh `vars.fd`, `-M virt,gic-version=3 -accel tcg
-cpu cortex-a76 -smp 1 -m 12G -dtb /tmp/xlt.dtb`, serial file, clean quit over QMP after the
marker appears. Plugin output needs `-d plugin`; plain `-d exec` and a patched TB counter were
tried first and rejected (4.47M exec lines in 8 s; chained TBs are missed by the TB counters).

| Marker | Guest instructions | Wall time | Phase increment |
| --- | ---: | ---: | ---: |
| `UEFI firmware` banner | 83,514,119 | 0.11 s | SEC+PEI 83.5M |
| `BdsDxe:` | 462,751,792 | 6.79 s | DXE 379.2M |
| `Shell>` | 635,168,910 | 11.93 s | BDS 172.4M |

Average rate to the Shell is 53.2 MIPS; the banner phase is much faster per second because it
runs hot ROM loops. Sanity check: `libinsn` counts 2,247,651,062 instructions for
`bench.a64.elf`, matching the bench harness order of magnitude.

## 2. xlt guest MIPS by phase (scratch-instrumented engine)

The engine was copied to `/home/lshan/xlt/p2-throughput/src-prof` and instrumented scratch-only
(no repo edits): a 500 ms `XLTPROF` line (jit/p2 counters, delta, MIPS, PC, MMU flag, stall-window
hits, x2..x5) and a 1 s `XLTHIST` histogram over `[0x47ff0000,0x47ff4000)` with 256 buckets.
`jit` counts instructions handed to JIT-dispatched blocks; `p2` counts P2-interpreter instructions.

| Window | Guest rate | Notes |
| --- | ---: | --- |
| before MMU | n/a (<0.5 s) | first sample at 500 ms is already `mmu=1`; JIT-only, 48 JIT instructions total |
| 0.5-4 s | 0.58-0.81 MIPS | firmware early post-MMU code, PC 0x16480-0x47ff19e0 |
| 4-60 s steady | 0.78 MIPS mean (0.42-0.81 range) | PC samples stay in 0x47ff17a4-0x47ff2070 |

JIT vs interpreter attribution: 48 JIT instructions against 46.7M P2-interpreter instructions —
effectively 100% interpreter once the P2 engine is enabled. The 60 s bounded boot therefore
commits 46.7M guest instructions and never reaches a Shell-like steady state.

## 3. The 0x47ff18xx hotspot: advancing, not a single-PC spin

- 60 s PC samples stay between 0x47ff17a4 and 0x47ff2070; the histogram's nonzero buckets span
  0x47ff1240-0x47ff3b80 (~10 KiB of code) and account for 24.0M of the 46.7M P2 instructions.
  Top buckets: 0x47ff2040 (3.0M), 0x47ff18c0 (2.3M), 0x47ff1a40 (1.8M), 0x47ff1800 (1.6M),
  0x47ff1900 (1.5M).
- Registers move: x2 grows from 0x1 to 0x5a72b (~370k) over 60 s; x3 and x4 change between
  samples (x3 0x40000000 -> 0x4788798 -> 0x5ae742; x4 0x38 -> 0x2 -> 0x2755f310). This is
  progress through a data structure, not a fixed-PC infinite loop.
- `XLT_TRACE` over `[0x47ff1800,0x47ff1940)` for 12 s produced 208,189 lines and 79 distinct
  PCs. 16-instruction windows repeat (310 unique out of 13,011; top pattern seen 221 times) but
  256-instruction windows are all unique — a short repeating skeleton with data-dependent exits.
  First traced instruction: pc 0x47ff1800, `sub w8,w8,w4` (0x4b040108), x2=0x2a17a, x3=0x60030cd.

So the guest is advancing at ~0.78 MIPS inside a tight data-dependent loop, not spinning on one
PC. But that loop is not on TCG's path: see next section.

## 4. Shadowing attempt and its layout caveat

- TCG with the same pflash pair and `/tmp/xlt.dtb` boots to the Shell in 11.9 s and never hits a
  breakpoint at 0x47ff1800 (gdbstub breakpoint armed before reset; no hit by the time the Shell
  prompt appears).
- TCG with the **xlt machine's own FDT** (dumped via QMP from the running `-M xlt` guest:
  `pmemsave 0x40000000 131072 fdt.bin`, magic 0xd00dfeed, totalsize 0x1397 = 5,015 B, saved as
  `xlt.dtb`) also boots to `Shell>` (9-line serial log) and also never hits 0x47ff1800.
- The t55 TCG RAM dump (`/home/lshan/xlt/p2-sysreg/ram-512m.bin`) has zeros at the corresponding
  offset 0x7ff1800.

**Caveat:** this is not sufficient proof of a behavioural divergence. The xlt machine builds its
own FDT and reports a different memory map from the reference virt boot, so EDK2 loads/relocates
its DXE modules at different absolute addresses in the two runs. A breakpoint miss at one absolute
VA can therefore just mean "the same routine executes at a different base". What the run does show
is that the 10 KiB window is a large, legitimate-looking routine: at entry 0x47ff1800 the
arguments are x0=0x4401eae0 (buffer), x1=1, x2=0x2a17a, x3=0x60030cd, with x30=0x8a0d90; the
first entry into the enclosing 0x47ff1xxx module is a `bl` from 0x47ff4020 to 0x47ff31ec, i.e.
normal firmware call flow, not a corrupted branch. A 120 s run reached 94.4M P2 instructions and
was still inside the same window with x2=0x8aa6b, so the guest keeps advancing; whether the routine
is finite at that size needs one run to completion.

Correct shadowing for a suspected engine bug must compare **module-relative** streams: map the
firmware module bases in both runs (TCG `info registers`/`-d guest_errors` plus the PEI/DXE
load log; xlt from the FDT/memory map), then diff PCs as offsets from those bases. The t50
`gdbtrace.py` RSP client is the tool for the TCG side and matched xlt exactly through 0x51D4 at
the pre-fix commit.

## 5. Projection and recommendation

- At 0.78 MIPS, the 635.2M instructions TCG needs to reach the Shell would take ~814 s
  (~13.6 min) — the 700 s harness timeout is too short even if nothing is wrong.
- The measured wall is therefore a **throughput wall**, not a demonstrated divergence: 0.78 vs
  53.2 MIPS is ~68x, and 99.9999% of xlt's executed instructions go through the P2 interpreter
  (48 JIT instructions total). Recommendation, in order:
  1. Raise interpreter throughput (threaded dispatch, fewer per-instruction switches) and extend
     JIT region coverage beyond the current 48 instructions — JIT is the only route to
     TCG-class MIPS; the `enabled()` gate currently keeps almost the whole firmware in the
     interpreter.
  2. Let a run reach the end of the 0x47ff1xxx routine (or a 1800 s cap) to confirm it is finite;
     at 94.4M instructions in 120 s the rate is consistent with an ordinary, large firmware
     routine (hash/CRC-like arguments: buffer + length 0x2a17a).
  3. Only if the routine never exits, do module-relative PC shadowing (section 4) to find a
     genuine engine bug; if one is found, t56's SBFIZ report is the template.
- Do not raise the 700 s timeout as a substitute: even at the current rate the Shell is ~814 s
  away, so the timeout only masks the interpreter bottleneck.

## 6. Artifacts

Scratch: `/home/lshan/xlt/p2-throughput/` — `tcg/` plugin runs and serial logs, `src-prof/`
instrumented engine, `lib-prof/`, `qemu-prof-build/`, `xlt/` profile runs, trace-window log,
xlt FDT dump (`xlt/fdt.bin`, `xlt/xlt.dtb`), `/tmp/t58/tcg-*-47ff1800.jsonl`. No repo sources
were modified for this report.
