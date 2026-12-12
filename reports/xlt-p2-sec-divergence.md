# P2.4 SEC divergence — `stp q0,q1,[sp]` scatters a `va_list` (first differing block + instruction)

Status: root-caused with ground truth from upstream TCG and the xlt blocklog.
Target commit: `e1169c6` (xlt engine as built at 2026-12-04 18:26; DEBUG
ArmVirtQemu firmware built locally from the same `edk2` tree). Scratch only;
no engine changes in this report.

## 1. Method

* Firmware: locally built `ArmVirtPkg/ArmVirtQemu.dsc` DEBUG (GCC5,
  `-D DEBUG_PRINT_ERROR_LEVEL=0x80000004`), padded to two 64 MiB pflash
  images (`QEMU_EFI_64M.fd`, `QEMU_VARS_64M.fd`; sha256 in
  `reports/xlt-p2-edk2-debug.md`). The xlt machine receives its own FDT
  (`-M xlt` builds it); TCG uses `/tmp/t61/xlt.dtb` so the firmware image
  base is the same on both sides.
* TCG: `/home/lshan/xlt/qemu-8.2.2-t56-build/qemu-system-aarch64
  -M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 7G`
  with the two pflash drives, the xlt FDT and `-S -gdb`; breakpoints are
  planted with a minimal RSP client (`/tmp/t69/tcgbp2.py`,
  `/tmp/t71/tcgdump2.py`), full GPRs are read with `g`.
* xlt: `qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`
  with the same 64 MiB FD pair and `XLT_BLOCKLOG_PATH`/`XLT_BLOCKLOG=all`
  (code's `t70` instrumented build), plus host-gdb at the fatal
  `xlt_host_read` to read guest RAM through `current_machine`.
* All VAs below are module-relative: xlt = TCG + `0x43000`.

## 2. Block path and first difference

The DEBUG `DebugPrint`/`VPrint` path executed by both engines before the
fault is:

```
0x4a0c  (VPrint preamble; spills args, builds va_list)
0x4a60  bl 0x3d18   (formatter)
0x3d18  prologue; reads the va_list at [x3]; ... 0x42d0 ... final wild read
```

TCG and xlt entry state per block (TCG from `tcgbp2.py`, xlt from
`/home/lshan/xlt/t70-sec/xlt-blocklog.txt`):

| block | TCG x0 | TCG x3 | TCG x19 | TCG x22 | TCG x24 | xlt x19 | xlt x22 | xlt x24 | sp (both) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0x4a0c | 0x4007fe30 | 0x7148 | – | – | – | – | – | – | 0x4007fd80 |
| 0x4a60 (call) | 0x4007feb0 | 0x4007fd80 | 0x5800 | 0x16258 | 0 | 0x5800 | 0x16258 | 0 | 0x4007fd80 |
| 0x3d18 | 0x4007fe30 | 0x4007fd80 | 0x5800 | 0x16258 | 0 | 0x5800 | 0x16258 | 0 | 0x4007fd80 |
| 0x2034 | 0x6bf8 | 0x4007fd80 | 0x4007feb0 | 0xffffffd8 | 0x4007feb0 | 0 | 0 | 0 | 0x4007fc80 |
| 0x47e0 | 0x4007ff50 | – | 0x4007feb0 | 0xffffffd8 | 0x4007feb0 | 0 | 0 | 0 | 0x4007fc80 |
| 0x4818 | 0x4007ff50 | – | 0x4007feb0 | 0xffffffd8 | 0x4007feb0 | 0 | 0 | 0 | 0x4007fc80 |
| 0x42d0 | 0x40fc | 0x80000000 | 0x4007feb0 | 0xffffffd8 | 0x4007feb0 | 0 | 0 | 0 | 0x4007fc80 |

* Block `0x3d18` has identical entry registers on both engines (`x3 =
  0x4007fd80 = sp`, the va_list pointer), so the divergence happens
  *inside the call that sets up* the call at `0x4a60`, not in the formatter
  loads themselves.
* At `0x3d18+0x3c` (0x3d54) both execute `ldr w22,[x3,#0x18]`, and at
  `0x3d58` `ldp x19,x24,[x3]`; TCG reads
  `[0x4007fd80] = 0x4007feb0`, `[0x4007feb0]`, `[...fe80]`, and
  `[0x4007fd98] = 0xffffffd8`; xlt reads zeros.

## 3. First differing instruction: `stp q0,q1,[sp]`

Disassembly of the caller block (FD file offset = VA, XIP):

```
0x4a4c: ad 04 04 60   ldp  q0, q1, [x3]      ; x3 = sp + 0x28, the va_list
0x4a50: 91 01 23 e3   add  x3, sp, #0x48
0x4a54: ad 00 04 60   stp  q0, q1, [x3]      ; q-copy #1 (sp + 0x48)
0x4a58: 91 00 03 e3   mov  x3, sp
0x4a5c: ad 00 07 e0   stp  q0, q1, [sp]      ; q-copy #2 (sp + 0x00)  <-- lost
0x4a60: 97 ff fc ae   bl   0x3d18
```

The scalar `va_list` was built correctly at `[sp+0x28]..[sp+0x44]`
(`add x3,sp,#0x130; stp x3,x3,[sp,#0x28]; add x3,sp,#0x100;
str x3,[sp,#0x38]; mov w3,#-0x28; str w3,[sp,#0x40]; mov w3,#-0x80;
str w3,[sp,#0x44]`). Then the firmware **copies the same 32 bytes with
`ldp q0,q1` / `stp q0,q1`** twice (the AAPCS64 SIMD argument-save area), and
passes `x3 = sp` to the formatter. The first q copy (0x4a54) and the second
(0x4a5c) are the only writers of `[sp]`.

Guest RAM observed at the crash (host gdb at `xlt_host_read`, and TCG at the
`0x3d18` breakpoint):

| address | TCG | xlt |
| --- | --- | --- |
| `0x4007fd80 + 0x00` | `0x4007feb0` | `0x0` |
| `0x4007fd80 + 0x08` | `0x4007feb0` | `0x0` |
| `0x4007fd80 + 0x10` | `0x4007fe80` | `0x0` |
| `0x4007fd80 + 0x18` | `0xffffffff80ffffffd8` | `0x0` |
| `0x4007fd80 + 0x28` | `0x4007feb0` | `0x4007feb0` (scalar va_list, intact) |
| `0x4007fd80 + 0x30` | `0x4007feb0` | `0x4007feb0` |
| `0x4007fd80 + 0x38` | `0x4007fe80` | `0x4007fe80` |
| `0x4007fd80 + 0x40` | `0xffffffff80ffffffd8` | `0xffffffff80ffffffd8` |

So xlt has the right bytes at `sp+0x28`, but the q-copy destinations
`[sp]` (and `[sp+0x48]`) are zero — the formatter reads a zeroed `va_list`,
sets `x19 = x24 = 0`, later dereferences it (`0x42e4 ldr x7,[x0]` with
`x19=0` reads the reset vector word `0xffffffff14000400`), and dies with the
wild MMIO read / `Synchronous Exception`.

## 4. Root cause

Commit `e1169c6` added a "vector zero store" shortcut: in
`xlt/src/decode.cpp:866-914` every `stur qN`, `stp qN,qM` and `str qN`
memory form is rewritten to `Opcode::kStzero`, and `kStzero` zero-fills the
destination (`xlt/src/p2.cpp:2468-2486`; JIT path
`xlt/src/lift.cpp:1392-1401`). The rewrite is unconditional: it does not
check that the source SIMD register is zero. Firmware uses `stp q0,q1` here
as a **general 32-byte copy**, so the shortcut destroys the `va_list` that
the scalar stores had just built.

This is the first *persistent* state divergence: all three later blocks see
zero `x19/x22/x24` in xlt and non-zero values in TCG, which is why the
final wild read happens at the same relative instruction.

## 5. Fix target

Not a decoder/lifter bug in isolation — it is the `kStzero` semantic
shortcut. Required:

1. `xlt/src/decode.cpp:866-914` — do not map `stp/str/stur qN` to
   `kStzero` unless the source SIMD register is provably zero. Either keep
   general vector stores (`kStp`/`kStr` with a vector operand kind and
   16-byte width) or, as a stopgap, make the P2 interpreter implement
   `stp q0,q1` as a 32-byte store of the current q contents.
2. Add the AArch64 SIMD register file (v0..v31, 128-bit) to the engine
   state, and decode/lift `ldp qN,qM` (32 bytes) and `stp qN,qM`
   correspondingly; `xlt/src/xlt_insn.h`/`CpuRegs` need a `v[32][16]` area
   (or 32×`__uint128_t`).
3. Keep a zero-store fast path only for genuinely zeroing idioms
   (`stp q0,q0` after a known-zero load would still be wrong in general;
   safest is to drop the shortcut and implement vector stores properly).
4. Regression tests: decode tests for `ldp/stp/str q` forms, and a tiny
   bare-metal test that writes a known 32-byte pattern with
   `stp q0,q1,[x]` and reads it back (TCG oracle vs P2/JIT).

## 6. Reproduction

```
# xlt (dies in SEC, serial 0 bytes, stderr wild MMIO read)
timeout 120 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/tmp/t71/vars-x.fd \
  -display none -serial file:/tmp/t71/xlt-dump.log -monitor none -no-reboot
# TCG (reaches Shell) uses the same FD pair plus -dtb /tmp/t61/xlt.dtb.

# xlt guest RAM at the fatal read (host gdb):
#   break xlt_host_read if addr==0xffffffff14000400; run
#   p ((XltMachineState*)current_machine)->ram_ptr
#   x/8gx ((char*)((XltMachineState*)current_machine)->ram_ptr)+0x7fd80
# TCG TCG at 0x3d18: /tmp/t71/tcgdump2.py (RSP Z0 + QMP pmemsave, file
#   /tmp/t71/tcg-stack.bin).
```

Artifacts: `/tmp/t71/{tcg-stack.bin,xlt-*/vars-x.fd}`, blocklog
`/home/lshan/xlt/t70-sec/xlt-blocklog.txt`, RSP clients
`/tmp/t69/tcgbp2.py`, `/tmp/t71/tcgdump2.py`, EDK2 artifacts under
`/home/lshan/xlt/edk2-debug/`.

## 7. Verdict

`0x479219D4` (and the DEBUG-firmware wild MMIO read at `0xffffffff14000400`)
are downstream of the unconditional vector-zero-store shortcut. The first
differing instruction is `stp q0,q1,[sp]` at TCG `0x4a5c` / xlt `0x47924a5c`
(block `0x47924a0c`), which zeroes the `va_list` at `sp`; the formatter then
loads `x19=x24=0` and dereferences the reset-vector word. Fix the vector
store semantics in `decode.cpp`/`p2.cpp` (plus `lift.cpp` for the JIT path),
then re-run both the blocklog diff and the DEBUG firmware boot.
