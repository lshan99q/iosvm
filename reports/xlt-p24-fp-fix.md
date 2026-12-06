# t144 scalar FP tier-1, FPSR, and SIMD element ops

Status: implementation and oracle parity complete; 7G payload gate stopped at the
old kernel entry without a new unsupported instruction. No commit.

## Oracle (t143)

- ELF `/data2/xlt-work/t143/fp/fp_oracle.elf`, 79,064 B.
- TCG stderr: 5,387 B / 176 lines, sha256
  `3cac1e8607d4b49d6fc99a28aac5722d1ace45bd039fed75a5ce36ca7c73f476`.
- xlt JIT and xlt P2 (`XLT_P2_AFTER_PC=0x40080000`) both produce exactly 5,387 B
  and the same sha256, ending `fp-oracle-end`, rc 0.

Implemented: FMOV GPR<->S/D and immediate; SCVTF/UCVTF/FCVTZS/FCVTZU/FCVT;
FADD/FSUB/FMUL/FDIV; FABS/FNEG/FSQRT; FMIN/FMAX/FMINNM/FMAXNM;
FRINTA/N/P/M/Z/X; FCMP/FCMPE with A64 NZCV; FPCR.FZ/DN/RMode; sticky FPSR
(IOC/IXC/UFC); NaN canonicalization/propagation, signed zero, conversion
saturation and NaN->0.

## Exp B1-B8 closure

- B1 `xlt/qemu/build-xlt.sh` now includes `fp.cpp` in the libxlt archive.
- B2 NaN->integer returns 0 for both signed and unsigned.
- B3 generated NaN is canonical positive qNaN.
- B4 FPCR.FZ flushes denormal inputs and results.
- B5 FPCR.DN returns default NaN.
- B6 FCVT uses FPCR.RMode for double<->float.
- B7 FPSR is sticky through `xlt_fp_take_flags` and `xlt_fpsr_or`; P2 exposes
  `fpsr` (0xda21) and NZCV (0xda10) sysregs.
- B8 FMIN/FMAX/FMINNM/FMAXNM and FRINT* implemented in JIT and P2.

## SIMD element ops

INS/UMOV/SMOV implemented (vector lane insert/extract, GPR<->vector, sign
extension). This covers `mov v0.d[1], v2.d[0]` (`6e180440`) and the surrounding
kernel code that stopped at `fffffff00744f8c0`.

## Regressions

- `make -C xlt test`: PASS 5/5 — decode 727, exclusive 36, p2_idregs 66,
  p2_irq 79, vector smoke.
- `xlt/qemu/p2/run.sh --engine xlt`: PASS; TCG/xlt identical 259/19/419/316/26 B.
- P1 runner: PASS.
- mmu16k TCG/xlt identical sha256 `3e5b9b54...`.
- distro AAVMF 60 s: 78 B banner unchanged.
- `QEMU_WORK_DIR=/data2/xlt-work/t144 bash xlt/qemu/build-xlt.sh`: rc0,
  including `fp.cpp`; validates B1 from a clean pristine tree.

## 7G DEBUG payload ladder

- `xlt/qemu/p2/boot.sh --machine xlt --mem 7G --efi edk2-debug/QEMU_EFI_64M.fd
  --vars ... --allow-single-cpu --vars-fresh`, timeout 800 s.
- Serial 26,628 B, sha256
  `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`,
  ending `jumping to f745d4a8`; BdsDxe and XNULOADER markers unchanged.
- After the jump, no `unsupported`/`bad PC`/`Synchronous Exception`/Darwin or
  panic output appeared within the 800 s budget; the run ended by script
  timeout. The previous stops (`stnp` at kernel+0x6a0ce0 and `fmov d0,xzr` /
  `ins` at 0x44f8c0) are gone, so the guest is past them.
- A non-file-backed `-m 7G` variant reached only 25,061 B and hit
  `Pool.c(484): Offset == MaxOffset`; the file-backed boot.sh run is the
  authoritative payload path (matches t132 behavior).

## Open item

The gate asks for a new stop or Darwin output after the jump. There is no new
stop within 800 s and no serial output after `jumping`; this likely means the
kernel is executing valid code slowly or is stuck without a diagnostic. Next
step is trace/sampling after `XLT_P2_AFTER_PC=0xf745d4a8` (or add a bounded
kernel-entry watchdog) to distinguish slow progress from an infinite loop.

## Files (uncommitted)

`xlt/src/fp.h`, `xlt/src/fp.cpp`, `xlt/src/xlt_insn.h`, `xlt/src/decode.cpp`,
`xlt/src/lift.cpp`, `xlt/src/p2.cpp`, `xlt/src/p2.h`, `xlt/src/jit.cpp`,
`xlt/src/libxlt.cpp`, `xlt/src/libxlt.h`, `xlt/tests/decode_test.cpp`,
`xlt/qemu/build-xlt.sh`.
