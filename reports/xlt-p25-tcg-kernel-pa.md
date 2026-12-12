# TCG ground truth: kernel static-window PA for VA 0xfffffff00745e7f8 (t345)

Question (from t342/t340): is the kernel static window (`_loader_stub_slot`,
`_LowExceptionVectorBase`) addressed as **0xF0000000 + offset** or **0x70000000 +
offset**, and does TCG ever zero it? Answer: **0xF0000000 + (VA & 0x0FFFFFFF)**, and
TCG never zeroes it — the slot keeps `XNULDRST` and the loader-installed
`0xa1001100` stub pointer, stable from Darwin through `cpu_start()`.

## 1. Symbols

From `/data3/xlt-logs/t264/kernel.syms`:

| VA | symbol |
|---|---|
| `0xfffffff00745e7f0` | `_loader_stub_slot` (size 0) — slot base, `_LowExceptionVectorBase+0x810` |
| `0xfffffff00745e7e0` | `_LowExceptionVectorBase+0x7e0` |
| `0xfffffff0074620a4` | `_halt_all_cpus+0x3c` (static window asked in t345) |
| `0xfffffff00746000c` | `_start_cpu` |
| `0xfffffff007460018` | `start_cpu` |

Kernel image (`/data3/xlt-logs/t264/kernel.macho`, file offset `0x45a7f0` ↔ VA
`0xfffffff00745e7f0`) contains at the slot:

```
58 4e 55 4c 44 52 53 54 00 00 00 00 00 00 00 00   "XNULDRST" + 16 zero bytes
00 00 00 00 00 00 00 00 1f 20 03 d5 ...           zeros, then NOPs
```

So the image has the magic and **zero** stub words; the `0xa1001100` found at
runtime must be installed after image load (XNULOADER / early kernel).

## 2. TCG physical reads (QMP `xp`, guest stopped at markers)

Method: 7G `-smp 2` TCG (`-M virt,gic-version=3 -cpu cortex-a76 -accel
tcg,tb-size=1536`, efi64 + fresh vars, ESP XNULOADER + payload at 0xF0000000).
QMP `stop` was issued within 20 ms of each serial marker and `xp /8wx` read both
candidate PAs; guest then resumed. Samples at Darwin (guest ≈31 s), BSD root
(≈61 s) and `cpu_start() cpu: 0/1` (≈259 s):

| PA | Darwin | BSD root | cpu_start | bytes |
|---|---|---|---|---|
| `0xF745E7F0` | `4c554e58 54535244 a1001100 00000000` | identical | identical | "XNULDRST", 0xa1001100, 0 |
| `0xF745E800` | `00000000 00000000 f0000000 00000010` | identical | identical | +0x10: 0,0,0xf0000000,0x10 |
| `0x0745E7F0` | all zero | all zero | all zero | low-PA alias, not kernel RAM |
| `0xF7400000` | `910023e2 aa1303e0 aa1503e1 97fe937c` … | identical | identical | kernel code, stable |

`0xF745E7F8` (asked) is therefore `54535244 a1001100 00000000 00000000`;
`0xF745E810` falls in the `0xF745E800` row (`0`, `0xf0000000`, `0x10`).
The slot is byte-identical at t≈31/61/259 s → **no kernel write after Darwin**,
and no 4 KiB-step zeroing in TCG.

## 3. Mapping arithmetic and PSCI entry

- Kernel load log: `kernel loaded at pa f7454000..f82f8000`; VA low bits
  `0x0745e7f8` → PA `0xF745E7F8` = **`0xF0000000 + (VA & 0x0FFFFFFF)`**.
- `_LowResetVectorBase` VA `0xfffffff00745d000` → PA `0xF745D000`, exactly the
  t338-recorded PSCI CPU_ON `x2=0xf745d000` entry PA. So the AP entry and the
  static window live in the same `0xF0000000+offset` domain; nothing supports a
  `0x70000000` alias.
- t342's supplement already measured `translate(0xfffffff00745e7f8) =
  0xF745E7F8`; this matches the TCG physical truth here. The earlier
  `0x745e7f8` reads were missing the leading `f`, not an engine alias bug.

## 4. Page-table walk attempt (limitation, stated honestly)

Using the t338-recorded `TCR=0x22a51a251a` (4 KiB granule, T0SZ=T1SZ=26,
TG0/TG1=0) and `TTBR1=0x18fa19000`, with the QMP-stopped guest at Darwin:

- `L1[192]` (VA bits 37:30) at `0x18fa19600` = `0x8fa1a003` → next table
  `0x8fa1a000`;
- `L2[58]` at `0x8fa1a1d0` = `0x0` (invalid), so this snapshot's TTBR1 does not
  produce the VA→PA chain (the AP-MMU-on TTBR1 from t338 is not necessarily the
  BSP's Darwin TTBR1, and the L1 entry may be stale).
- Live TTBR/TCR readback was not possible: `gdb` 15.1 against QEMU 8.2.2's
  gdbstub fails with `Truncated register 37 in remote 'g' packet` and the XML
  target description is rejected, for every CPU model; HMP has no sysreg read.

The mapping conclusion above rests on direct physical content (`XNULDRST` at
`0xF745E7F0` at three guest stages) plus the kernel load log + PSCI entry PA, not
on the partial walk. A code5-side in-engine `translate()` remains the cleanest
confirmation path.

## 5. Consequence for the SMP gate

- Single-core numbers are valid: TCG keeps the static window as reserved kernel
  image; xlt zeroing `0xF745E7E0..0xF745E820` is corruption, not an alias-domain
  error, and no "4 KiB-step zeroing" exists in TCG.
- Per captain (m19355): the multi-core AP conclusion is now a documented open
  item — PSCI CPU_ON is not invoked on this boot path, so `-smp 4` runs 1 core;
  no further SMP investment in this task.
- `-smp 1` remains the gate configuration; `-smp 4/2` results are recorded as
  stop points only.

## 6. Artifacts

`/data3/xlt-logs/t345/`: `run7.py` + `snap-darwin/bsd/cpustart.txt` (QMP
stop-and-read), `run8.py` + `walk.json` (partial walk), `serial7.log`,
`serial8.log`, `qemu*.err`, `cmd.txt`; image at
`/data3/xlt-work/p2-fixtures/boot/images/`, kernel `/data3/xlt-logs/t264/kernel.{macho,syms}`.
