# XNULOADER flush-loop oracle on TCG (t150)

Report-only; no repo code changes. Scratch `/data2/xlt-work/t150/`; logs `/data3/xlt-logs/t150/`.

## 1. Summary

XNULOADER's cache-flush loop at `0xA1005510` (BOOTAA64.EFI .text+0x4510, file 0x4910) is a **`dc civac` loop over 0xF4000040..0x18FA18000 in 64-byte steps**:

- strides: `x8=0x40`; cursor `x9` starts `0xF4000040`, ends exactly `0x18FA18000`; end bound `x17=0x18FA18000`.
- **iterations N = (0x18FA18000 − 0xF4000040) / 0x40 = 40,797,695** (exact, no remainder); guest instructions in the loop body = 4N = **163,190,780** (~163.19 M).
- TCG wall times (run 2, host load 2.27): first loop hit 6.146 s (serial 26,516 B = end of `jumping to f745d4a8`), loop exit 10.358 s → **flush ≈4.213 s**; `br x9`/kernel entry (`0xF745D4A8`) at 10.687 s → **jump-print→entry ≈4.54 s**. Run 1 cross-check: 6.951 s → 10.358 s loop, entry 10.687 s (host contention; same exit register state).
- `dc civac` is a **TCG no-op** (QEMU `target/arm/helper.c:5455-5461` `ARM_CP_NOP`, “Cache ops: all NOPs since we don't emulate caches”); single-step shows `x9` and `CPSR` unchanged across it.
- The task assumption “TCG loop should be < tens of thousands” is **wrong**: TCG really executes ~40.8 M iterations. Therefore a 668 M-instruction xlt sample “still looping” is ≈4.09× the expected loop instruction count; if that count is retired guest instructions, xlt is **not exiting** the loop (progress/branch bug), not merely slow. See §7.

## 2. Image mapping

`BOOTAA64.EFI` sha256 `90635665281d979de65cc178bb20b409a54ab395d1a0ac0f6d533090b489643a` (70,656 B, PE32+ AArch64, ImageBase `0xA1000000`, AddressOfEntryPoint 0x2148).

| item | value |
|---|---|
| .text VA / RVA | 0xA1001000 / 0x1000 |
| .text raw file offset | 0x400 |
| target VA | 0xA1005510 |
| RVA | 0x5510 |
| .text-relative (task “+0x4510”) | 0x4510 |
| file offset | 0x4910 |

## 3. Disassembly around the loop

```
a10054c0: 540000a2  b.hs   0xa10054d4          ; first dc cvac loop check
a10054c4: d50b7a2a  dc     cvac, x10
a10054c8: 8b08014a  add    x10, x10, x8
a10054cc: eb09015f  cmp    x10, x9
a10054d0: 54ffffa3  b.lo   0xa10054c4
a10054d4: d5033f9f  dsb    sy
a10054d8: d53b0028  mrs    x8, CTR_EL0
a10054dc: 52800089  mov    w9, #0x4
a10054e0: d3504d08  ubfx   x8, x8, #16, #4
a10054e4: f94013ea  ldr    x10, [sp, #0x20]
a10054e8: f94047eb  ldr    x11, [sp, #0x88]
a10054ec: 9ac82128  lsl    x8, x9, x8
a10054f0: cb0803e9  neg    x9, x8
a10054f4: 8a090149  and    x9, x10, x9
a10054f8: f9403fea  ldr    x10, [sp, #0x78]
a10054fc: eb11013f  cmp    x9, x17
a1005500: 540000a2  b.hs   0xa1005514
a1005504: d50b7e29  dc     civac, x9           ; loop body (target)
a1005508: 8b080129  add    x9, x9, x8           ; stride 0x40
a100550c: eb11013f  cmp    x9, x17
a1005510: 54ffffa3  b.lo   0xa1005504           ; branch target
a1005514: f10f9d5f  cmp    x10, #0x3e7
a1005518: d5033f9f  dsb    sy
a100551c: 540028a0  b.eq   0xa1005a30
```

The function first runs a `dc cvac` loop (`0x54c4`) over a range bounded by `x9`, then recomputes the aligned start with `CTR_EL0`/page shift and runs the `dc civac` loop (`0x5504`) over `[aligned start, x17)`. There is no XNULOADER source/symbol in the ESP image; the routine is identified by the `mrs CTR_EL0`, `dc cvac`, `dc civac`, `dsb sy` sequence (cache maintenance flush). NEAREST facts: no exports; all addresses are PE RVA + ImageBase 0xA1000000.

## 4. Runtime capture (TCG 7G + ESP + payload, gdbstub)

Command: same 7G set as t148/t133, plus `-S -gdb tcp:127.0.0.1:12690`; breakpoints `Z0` at `0xA1005510` (first loop hit) and `0xA1005514` (exit), then `0xF745D4A8` (kernel entry). JSON: `flush-exit.json`, `flush-gdb.json`.

| item | capture |
|---|---|
| first loop hit | PC 0xA1005510, wall 6.1456 s, serial 26,516 B (= exactly after `jumping to f745d4a8`) |
| x8 (stride) | 0x40 (64 B) |
| x9 (cursor init) | **0xF4000040** |
| x17 (end) | **0x18FA18000** |
| x0 / x1 at loop | 0 / 0 (not used by the loop) |
| loop body | 0xA1005504 `dc civac,x9`; 0xA1005508 `add x9,x9,x8`; 0xA100550C `cmp x9,x17`; 0xA1005510 `b.lo 0xA1005504` |
| exit hit | PC 0xA1005514, wall 10.3583 s, serial 26,516 B, **x9 = x17 = 0x18FA18000**, CPSR 0x60000205 (Z=1,C=1 from `cmp`), x30 0xA10053E8 |
| exit condition | `b.lo` not taken when `x9 >= x17`; exact equality reached (buffer length divisible by 64) |
| kernel entry | PC 0xF745D4A8, wall 10.6867 s, serial still 26,516 B |
| implied rate | 40,797,695 iter / 4.213 s ≈ **9.68 M iterations/s**, 38.7 M guest insns/s in this loop |

Single-step trace across the body (see `flush-gdb.json`): `0x5504 → 0x5508 → 0x550C → 0x5510 → 0x5504`; `x9` increments 0xF4000040 → 0xF4000080 → 0xF40000C0 …; `x9` and CPSR are unchanged by the `dc civac` instruction itself.

## 5. Expected iteration count / time

```
N = (0x18FA18000 - 0xF4000040) / 0x40 = 40797695
body instructions = 4 * N = 163190780
TCG measured flush time ≈ 4.213 s (run 2; run 1 ≈ 3.21 s under different host load)
```

`0x18FA18000 − 0xF4000040 = 0x9BA17FC0`, divisible by 64 exactly (0x9BA17FC0 / 0x40 = 40797695) — so the final `cmp` sees equality (`x9 == x17`) and exits after exactly 40797695 body iterations.

The range is ~2.68 GB (payload/kernel/boot-args region plus slack), which is why the count is millions, not the “< tens of thousands” assumed in the task.

## 6. `dc civac` on TCG

- QEMU 8.2.2 `target/arm/helper.c:5455-5461`: `DC_CIVAC` cpreg entry has `.type = ARM_CP_NOP`; the comment at the cache-op block says “Cache ops: all NOPs since we don't emulate caches”.
- Therefore `dc civac,x9` does not read memory, does not fault, does not become a helper call at execution time, and does not modify `x9` or `NZCV`; it only ends the current TB. The single-step evidence matches: after `s` at 0xA1005504 the PC is 0xA1005508 and `x9`/`CPSR` are unchanged.
- Consequence for xlt: the instruction can be lifted as a NOP (no memory effects, no flag effects, no exception); xlt must **not** treat it as a load/store or as a syscall that clears/aliases registers.

## 7. Implication for the xlt 668 M-insn sample

- Correct TCG loop cost: **163,190,780 guest instructions** (4 per iteration) plus a handful outside the loop.
- xlt sample 668,000,000 instructions / 163,190,780 = **4.09×**. If that sample counts retired **guest** instructions, xlt has executed about four full loop traversals but is still at 0xA1005510 → it is not exiting the loop: a progress/condition bug, not merely “slow”.
- Candidate xlt bugs to check, in order: (a) `x9` not advancing by `x8` (stride/zero-register decode); (b) `cmp x9,x17`/`b.lo` flag or branch-target error (loop taken forever); (c) `x17` end value wrong (e.g., using a different RAM/flush bound); (d) `dc civac` decoded/lifted as something that clobbers `x9`; (e) `x9`/`x17` not initialized identically because the earlier `dc cvac` loop or `mrs CTR_EL0` path differs.
- If the 668 M figure instead includes engine instrumentation/translation steps (not retired guest instructions), the conclusion is weaker; the oracle value to compare is **N = 40797695` iterations** and the exit state `x9 == x17 == 0x18FA18000`.

## 8. First 20 PC sequence (as requested if TCG barely hit the loop)

TCG does hit the loop heavily, so this is the entry sequence into the loop, not an “almost no hit” path:

```
0xA10054D8 mrs  x8, CTR_EL0
0xA10054DC mov  w9, #4
0xA10054E0 ubfx x8, x8, #16, #4
0xA10054E4 ldr  x10, [sp, #0x20]
0xA10054E8 ldr  x11, [sp, #0x88]
0xA10054EC lsl  x8, x9, x8
0xA10054F0 neg  x9, x8
0xA10054F4 and  x9, x10, x9
0xA10054F8 ldr  x10, [sp, #0x78]
0xA10054FC cmp  x9, x17
0xA1005500 b.hs 0xA1005514        (not taken)
0xA1005504 dc   civac, x9
0xA1005508 add  x9, x9, x8
0xA100550C cmp  x9, x17
0xA1005510 b.lo 0xA1005504        (taken 40,797,694 times; final pass not taken)
0xA1005514 cmp  x10, #0x3E7
0xA1005518 dsb  sy
0xA100551C b.eq 0xA1005A30
```

## 9. Artifacts

| artifact | size | sha256 |
|---|---|---|
| `/data2/xlt-work/t150/BOOTAA64.EFI` | 70,656 | `90635665281d979de65cc178bb20b409a54ab395d1a0ac0f6d533090b489643a` |
| `/data3/xlt-logs/t150/serial-gdb-flush.log` | 26,516 | `4201845bf0948c390dbbb2e6802927c047213517c28fcfeb507c35198baa54ea` |
| `/data3/xlt-logs/t150/serial-gdb-exit.log` | 26,516 | `4201845bf0948c390dbbb2e6802927c047213517c28fcfeb507c35198baa54ea` |
| `/data3/xlt-logs/t150/flush-gdb.json` | 1,459 | `b99cfaf970c2319a638a76ef6e52da58882f055ac9a7d81ccbf8176367e2b50c` |
| `/data3/xlt-logs/t150/flush-exit.json` | 399 | `62b09c81732b07e9b4b7a14f0768464a50f0ddc1c2b0e4c579e4447de18ea4c4` |

Host load at analysis time: 2.27 / 1.68 / 1.22. Both runs used `-M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 7G -net none`, DEBUG 64M pflash + fresh vars, vvfat ESP, payload at 0xF0000000, `-serial file:`, `-display none -monitor none -no-reboot`.
