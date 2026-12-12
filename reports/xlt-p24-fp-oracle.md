# xlt P2.4 — TCG bit-exact scalar FP/SIMD oracle

Task: t143. Purpose: give the implementer (t144) a byte-exact TCG ground truth for the
scalar floating-point instructions xlt currently lacks, including FPCR/FPSR dependencies.

Verdict: **oracle delivered and deterministic** (2/2 identical TCG runs). The fixture is
scratch-only (`/data2/xlt-work/t143/fp/`); no engine code or commit was made by exp.

## 1. Fixture and build

Sources (all SPDX MIT except the linker script, which has an SPDX comment):

| file | role |
| --- | --- |
| `fp_oracle.c` | all FP tests, semihosting output |
| `start.S` | EL1 entry, CPACR_EL1.FPEN=3, VBAR, BSS zero, semihosting SYS_EXIT |
| `link.ld` | load at 0x40080000, 64 KiB stack |
| `build.sh` | clang wrapper, output path argument |

Build:

```sh
cd /data2/xlt-work/t143/fp
bash build.sh fp_oracle.elf
```

Toolchain: Ubuntu clang 18.1.3 (`--target=aarch64-unknown-elf`, `-O2 -ffreestanding
-nostdlib -fno-pic -fno-stack-protector -fno-asynchronous-unwind-tables
-mno-outline-atomics -fuse-ld=lld -Wl,-T,link.ld -Wl,--build-id=none`). QEMU 8.2.2.

Artifacts:

| artifact | value |
| --- | --- |
| ELF | `fp_oracle.elf`, 79,064 B |
| ELF sha256 | `2ff7e0ef0c601f6cf9a63edc84d9e526f39577e22b0a4a47f602335405bd1258` |
| entry | `0x40080000` |
| oracle stream sha256 | `3cac1e8607d4b49d6fc99a28aac5722d1ace45bd039fed75a5ce36ca7c73f476` |
| oracle size | 5,387 B, 176 lines, ends `fp-oracle-end` |
| runs | 2/2 identical (`cmp` clean) |

## 2. Repro command (TCG)

```sh
QEMU=/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64
timeout 30 "$QEMU" -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg -m 512M \
  -kernel fp_oracle.elf -display none -monitor none -no-reboot \
  -semihosting-config enable=on,target=native >/dev/null 2>fp-run1.err
```

Semihosting `SYS_WRITE0` output goes to QEMU's **stderr** (`target=native`); stdout and
the serial chardev stay empty. QEMU exits 1 on `SYS_EXIT`; success is judged by the
stream hash/`fp-oracle-end`, not the exit code.

For xlt the same ELF is run as `xlt run fp_oracle.elf`; xlt writes semihosting output to
**stdout**, so the comparison for t144 is: TCG stderr stream vs xlt stdout stream.

## 3. Register/state baseline at entry

`fpcr.init=0x0000000000000000`, `fpsr.init=0x0000000000000000` — TCG resets FPCR to
FZ=0, DN=0, RMode=RN (0), AHP=0, FZ16=0 and FPSR to 0. The fixture explicitly restores
FPCR=0/FPSR=0 between groups, and the final values are 0/0 (`fpcr.final`, `fpsr.final`).

## 4. FMOV (GPR <-> FP register, bit moves)

| label | operation | result |
| --- | --- | --- |
| `fmov.d_xzr` | `fmov d0, xzr` | `0x0000000000000000` |
| `fmov.d_x` | `fmov d0, 0x0123456789abcdef` | `0x0123456789abcdef` |
| `fmov.x_d` | `fmov x0, d0` (bits from d_x test) | `0xdeadbeefcafebabe` |
| `fmov.s_w` | `fmov s0, 0xdeadbeef` (bits) | `0xdeadbeef` |
| `fmov.w_s` | `fmov w0, s0` after `fmov s0, 0x7fc00001` | `0x7fc00001` |
| `fmov.imm_1p0` | `fmov d0, #1.0` | `0x3ff0000000000000` |
| `fmov.imm_0p5` | `fmov d0, #0.5` | `0x3fe0000000000000` |
| `fmov.imm_m2p0` | `fmov d0, #-2.0` | `0xc000000000000000` |

Bit moves are exact: no NaN quieting, no canonicalization, sign bits preserved.

## 5. Integer <-> floating point conversions

### 5.1 SCVTF / UCVTF

| label | operation | result |
| --- | --- | --- |
| `scvtf.s.w_0` | `scvtf s0, w0=0` | `0x00000000` |
| `scvtf.s.w_1` | `scvtf s0, 1` | `0x3f800000` |
| `scvtf.s.w_m1` | `scvtf s0, -1` | `0xbf800000` |
| `scvtf.s.w_min` | `scvtf s0, INT32_MIN` | `0xcf000000` |
| `scvtf.s.w_max` | `scvtf s0, INT32_MAX` | `0x4f000000` |
| `scvtf.d.x_0` | `scvtf d0, x0=0` | `0x0000000000000000` |
| `scvtf.d.x_m1` | `scvtf d0, -1` | `0xbff0000000000000` |
| `scvtf.d.x_min` | `scvtf d0, INT64_MIN` | `0xc3e0000000000000` |
| `scvtf.d.x_max` | `scvtf d0, INT64_MAX` | `0x43e0000000000000` |
| `scvtf.d.x_1234567890123` | `scvtf d0, 1234567890123` | `0x4271f71fb04cb000` |
| `ucvtf.s.w_max` | `ucvtf s0, UINT32_MAX` | `0x4f800000` |
| `ucvtf.d.x_max` | `ucvtf d0, UINT64_MAX` | `0x43f0000000000000` |
| `ucvtf.d.x_1` | `ucvtf d0, 1` | `0x3ff0000000000000` |

Note INT64_MAX cannot be represented exactly; the value is the RN-rounded double
`2^63` (`0x43e0000000000000`). This is the value xlt must reproduce.

### 5.2 FCVTZS / FCVTZU (round toward zero, saturating)

| label | operation | result |
| --- | --- | --- |
| `fcvtzs.w.s_1p5` | `fcvtzs w0, s=1.5f` | `0x00000001` |
| `fcvtzs.w.s_m1p5` | `fcvtzs w0, -1.5f` | `0xffffffff` (-1) |
| `fcvtzs.w.s_2p5` | `fcvtzs w0, 2.5f` | `0x00000002` |
| `fcvtzs.w.s_m2p5` | `fcvtzs w0, -2.5f` | `0xfffffffe` (-2) |
| `fcvtzs.w.s_1e10` | `fcvtzs w0, 1e10f` | `0x7fffffff` (sat) |
| `fcvtzs.w.s_m1e10` | `fcvtzs w0, -1e10f` | `0x80000000` (sat) |
| `fcvtzs.w.s_qnan` | `fcvtzs w0, qNaN` | `0x00000000` |
| `fcvtzs.w.s_inf` | `fcvtzs w0, +inf` | `0x7fffffff` |
| `fcvtzs.w.s_minf` | `fcvtzs w0, -inf` | `0x80000000` |
| `fcvtzu.w.s_m1p5` | `fcvtzu w0, -1.5f` | `0x00000000` |
| `fcvtzu.w.s_m1e10` | `fcvtzu w0, -1e10f` | `0x00000000` |
| `fcvtzu.w.s_1e10` | `fcvtzu w0, 1e10f` | `0xffffffff` |
| `fcvtzu.w.s_neg0` | `fcvtzu w0, -0.0f` | `0x00000000` |
| `fcvtzs.x.d_1p5` | `fcvtzs x0, 1.5` | `0x0000000000000001` |
| `fcvtzs.x.d_m1p5` | `fcvtzs x0, -1.5` | `0xffffffffffffffff` |
| `fcvtzs.x.d_1e19` | `fcvtzs x0, 1e19` | `0x7fffffffffffffff` (sat) |
| `fcvtzs.x.d_m1e19` | `fcvtzs x0, -1e19` | `0x8000000000000000` |
| `fcvtzs.x.d_qnan` | `fcvtzs x0, qNaN` | `0x0000000000000000` |
| `fcvtzu.x.d_1p5` | `fcvtzu x0, 1.5` | `0x0000000000000001` |
| `fcvtzu.x.d_m1p5` | `fcvtzu x0, -1.5` | `0x0000000000000000` |
| `fcvtzu.x.d_2p64` | `fcvtzu x0, 2^64` | `0xffffffffffffffff` (sat) |

NaN→int is 0 (and sets FPSR.IOC, see §11); FCVTZ* always rounds toward zero regardless
of FPCR.RMode.

### 5.3 FCVT single <-> double (RMode dependent, see §10)

| label | operation | result |
| --- | --- | --- |
| `fcvt.s.d_1p5` | `fcvt s0, d=1.5` | `0x3fc00000` |
| `fcvt.s.d_qnan_payload` | `fcvt s0, d=0x7ff8000000000123` | `0x7fc00000` |
| `fcvt.s.d_snan_payload` | `fcvt s0, d=0x7ff0000000000123` | `0x7fc00000` |
| `fcvt.s.d_inf` | `fcvt s0, +inf` | `0x7f800000` |
| `fcvt.s.d_denorm` | `fcvt s0, d=0x0000000000000001` | `0x00000000` |
| `fcvt.s.d_neg0` | `fcvt s0, -0.0` | `0x80000000` |
| `fcvt.d.s_qnan_payload` | `fcvt d0, s=0x7fc00123` | `0x7ff8002460000000` |
| `fcvt.d.s_snan_payload` | `fcvt d0, s=0x7f800123` | `0x7ff8002460000000` |
| `fcvt.d.s_inf` | `fcvt d0, +inf` | `0x7ff0000000000000` |
| `fcvt.d.s_denorm` | `fcvt d0, s=0x00000001` | `0x36a0000000000000` |

Width conversion: quiet bit forced, payload truncated/shifted; a double sNaN whose low
payload bits fall off the 23-bit float mantissa converts to the default float NaN
`0x7fc00000`. These are the TCG-measured values (mark any spec reading as secondary).

## 6. Arithmetic

| label | operation | result |
| --- | --- | --- |
| `fadd.1_2` | `fadd d0, 1.0, 2.0` | `0x4008000000000000` (3.0) |
| `fadd.inf_minf` | `+inf + -inf` | `0x7ff8000000000000` (default NaN) |
| `fadd.qnan_1` | `qNaN + 1` | `0x7ff8000000000000` |
| `fadd.snan_1` | `sNaN(0x...001) + 1` | `0x7ff8000000000001` (quieted, payload kept) |
| `fadd.m0_m0` | `-0 + -0` | `0x8000000000000000` (-0) |
| `fsub.1_1` | `1 - 1` | `0x0000000000000000` (+0) |
| `fsub.m0_p0` | `-0 - +0` | `0x8000000000000000` (-0) |
| `fsub.inf_inf` | `inf - inf` | `0x7ff8000000000000` |
| `fmul.2_3` | `2 * 3` | `0x4018000000000000` (6.0) |
| `fmul.inf_0` | `inf * 0` | `0x7ff8000000000000` |
| `fmul.m0_m2` | `-0 * -2` | `0x0000000000000000` (+0) |
| `fdiv.1_3` | `1 / 3` | `0x3fd5555555555555` |
| `fdiv.1_0` | `1 / +0` | `0x7ff0000000000000` (+inf) |
| `fdiv.0_0` | `0 / 0` | `0x7ff8000000000000` |
| `fdiv.m1_0` | `-1 / +0` | `0xfff0000000000000` (-inf) |
| `fabs.m0` | `fabs(-0)` | `0x0000000000000000` |
| `fabs.mqnan` | `fabs(-qNaN)` | `0x7ff8000000000000` |
| `fneg.p0` | `fneg(+0)` | `0x8000000000000000` (-0) |
| `fneg.mqnan` | `fneg(-qNaN)` | `0xfff8000000000000` (sign flipped, quiet) |
| `fsqrt.4` | `fsqrt(4)` | `0x4000000000000000` |
| `fsqrt.m0` | `fsqrt(-0)` | `0x8000000000000000` |
| `fsqrt.m1` | `fsqrt(-1)` | `0x7ff8000000000000` |
| `fsqrt.inf` | `fsqrt(+inf)` | `0x7ff0000000000000` |
| `fadd.s.1_2` | `fadd s0, 1.0f, 2.0f` | `0x40400000` (3.0f) |
| `fmul.s.2_3` | `fmul s0, 2.0f, 3.0f` | `0x40c00000` (6.0f) |
| `fdiv.s.1_0` | `fdiv s0, 1.0f, +0.0f` | `0x7f800000` |

## 7. FCMP / FCMPE (NZCV snapshot)

| label | NZCV | meaning |
| --- | --- | --- |
| `fcmp.1_1` | `0x60000000` | Z=1,C=1 (equal) |
| `fcmp.1_2` | `0x80000000` | N=1 (less than) |
| `fcmp.2_1` | `0x20000000` | C=1 (greater than) |
| `fcmp.qnan_1` | `0x30000000` | C=1,V=1 (unordered) |
| `fcmp.1_qnan` | `0x30000000` | unordered |
| `fcmp.qnan_qnan` | `0x30000000` | unordered |
| `fcmp.p0_m0` | `0x60000000` | +0 == -0 |
| `fcmp.inf_inf` | `0x60000000` | equal |
| `fcmp.minf_inf` | `0x80000000` | less |
| `fcmpe.1_1` | `0x60000000` | equal |
| `fcmpe.qnan_1` | `0x30000000` | unordered (also raises FPSR.IOC) |

`mrs nzcv` returns the full PSTATE[31:28] field; only bits 31:28 are live. FCMP and
FCMPE set the same NZCV for these inputs; FCMPE differs only in the exception (IOC).

## 8. FMIN / FMAX (NaN propagation, signed zero)

| label | operation | result |
| --- | --- | --- |
| `fmin.qnan_1` | `fmin(qNaN, 1.0)` | `0x7ff8000000000000` (NaN propagated) |
| `fmin.1_qnan` | `fmin(1.0, qNaN)` | `0x7ff8000000000000` |
| `fmin.qnan_qnan` | `fmin(qNaN, qNaN)` | `0x7ff8000000000000` (default NaN) |
| `fmin.snan_1` | `fmin(sNaN, 1.0)` | `0x7ff8000000000001` (quieted, payload kept) |
| `fmax.qnan_1` | `fmax(qNaN, 1.0)` | `0x7ff8000000000000` |
| `fmax.1_qnan` | `fmax(1.0, qNaN)` | `0x7ff8000000000000` |
| `fmin.p0_m0` | `fmin(+0, -0)` | `0x8000000000000000` (-0) |
| `fmax.p0_m0` | `fmax(+0, -0)` | `0x0000000000000000` (+0) |
| `fmin.minf_inf` | `fmin(-inf, +inf)` | `0xfff0000000000000` |
| `fmax.minf_inf` | `fmax(-inf, +inf)` | `0x7ff0000000000000` |
| `fmin.s.p0_m0` | `fmin s0, +0.0f, -0.0f` | `0x80000000` |
| `fmax.s.p0_m0` | `fmax s0, +0.0f, -0.0f` | `0x00000000` |

Important for xlt: scalar FMIN/FMAX **propagate** NaN (TCG: a NaN operand yields a NaN,
quieted with payload); FMINNM/FMAXNM are the numeric-returning variants and are not in
this fixture. If the engine implements FMIN as FMINNM, `fmin.qnan_1` will differ (1.0 vs
NaN).

## 9. FRINT* (all modes; result is double)

Inputs `2.5`, `-2.5`, `1.5`, `2.7`, `-2.7`, `0.5`, `-0.5`, `+inf`; instruction selects
the mode independent of FPCR:

| instruction | 2.5 | -2.5 | notes |
| --- | --- | --- | --- |
| `frinta` | `0x4008000000000000` (3.0) | `0xc008000000000000` (-3.0) | ties away |
| `frintn` | `0x4000000000000000` (2.0) | `0xc000000000000000` (-2.0) | ties to even |
| `frintp` | `0x4008000000000000` (3.0) | `0xc000000000000000` (-2.0) | toward +inf |
| `frintm` | `0x4000000000000000` (2.0) | `0xc008000000000000` (-3.0) | toward -inf |
| `frintz` | `0x4000000000000000` (2.0) | `0xc000000000000000` (-2.0) | toward zero |
| `frintx` | `0x4000000000000000` (2.0) | `0xc000000000000000` (-2.0) | uses FPCR.RMode; RN here |

Additional: `frintn.1p5 = 0x4000000000000000` (2.0, ties-to-even), `frintn.2p7 =
0x4008000000000000` (3.0), `frintn.m2p7 = 0xc008000000000000` (-3.0),
`frintz.m0p5 = 0x8000000000000000` (-0), `frintn.inf = 0x7ff0000000000000`.

## 10. FPCR.RMode effects (FCVT and FRINTX)

FPCR.RMode is written as `(mode << 22)`: 0=RN, 1=RP, 2=RM, 3=RZ.

| FPCR | `fcvt.s.d` half_pos = 1+2^-24 | half_neg = -(1+2^-24) | odd_pos = 1+3*2^-24 | `frintx(2.5)` | `frintx(-2.5)` | `frintn(2.5)` |
| --- | --- | --- | --- | --- | --- | --- |
| `0x000000` (RN) | `0x3f800000` | `0xbf800000` | `0x3f800002` | `0x4000000000000000` | `0xc000000000000000` | `0x4000000000000000` |
| `0x400000` (RP) | `0x3f800001` | `0xbf800000` | `0x3f800002` | `0x4008000000000000` | `0xc000000000000000` | `0x4000000000000000` |
| `0x800000` (RM) | `0x3f800000` | `0xbf800001` | `0x3f800001` | `0x4000000000000000` | `0xc008000000000000` | `0x4000000000000000` |
| `0xc00000` (RZ) | `0x3f800000` | `0xbf800000` | `0x3f800001` | `0x4000000000000000` | `0xc000000000000000` | `0x4000000000000000` |

`frintn` is mode-fixed (ties-to-even) and ignores FPCR.RMode; `frintx` is the only
FRINT that follows RMode. `fcvtzs/fcvtzu` always round toward zero.

## 11. FPCR.FZ (flush-to-zero) and FPCR.DN (default NaN)

FZ = FPCR bit 24; DN = FPCR bit 25; FZ16 (bit 19) was also set in the FZ test and did
not affect single/double results.

Input denormals: double `0x0000000000000001` (2^-1074), single `0x00000001` (2^-149);
smallest normal double `0x0010000000000000`; smallest normal single `0x00800000`.

| label | FZ=0 result | FZ=1 result (FPCR=`0x01080000`) |
| --- | --- | --- |
| `fadd d, denorm_d, +0` | `0x0000000000000001` | `0x0000000000000000` |
| `fmul d, denorm_d, 2` | `0x0000000000000002` | `0x0000000000000000` |
| `fdiv d, denorm_d, 2` | `0x0000000000000000` (already 0) | `0x0000000000000000` |
| `fmul d, norm_d, 0.5` | `0x0008000000000000` (subnormal) | `0x0000000000000000` |
| `fadd s, denorm_s, +0` | `0x00000001` | `0x00000000` |
| `fmul s, denorm_s, 2` | `0x00000002` | `0x00000000` |
| `fmul s, norm_s, 0.5` | `0x00400000` (subnormal) | `0x00000000` |

So with FZ=1 TCG flushes both denormal **inputs** and denormal **results** to zero.
(FCVT under FZ was not exercised; mark it unverified.)

DN effect on NaN generation:

| label | DN=0 (FPCR=0) | DN=1 (FPCR=`0x02000000`) |
| --- | --- | --- |
| `fadd d, sNaN(0x...001), 1` | `0x7ff8000000000001` (quieted payload) | `0x7ff8000000000000` (default NaN) |
| `fadd s, sNaN, 1` | `0x7fc00001` | `0x7fc00000` |
| `fdiv 0/0` | `0x7ff8000000000000` | `0x7ff8000000000000` |

With DN=1 every generated NaN becomes the default NaN (positive sign, quiet bit only).
`fabs/fneg` are not affected by DN (they only clear/flip the sign bit, see §6).

## 12. FPSR side effects

| label | value | bits set |
| --- | --- | --- |
| `fpsr.after_fcvtzs_nan` | `0x0000000000000001` | IOC (0) — invalid operation from NaN→int |
| `fpsr.after_fcvt_denorm` | `0x0000000000000018` | IXC (3) + UFC (4) — inexact/underflow from the denormal FCVT |
| `fpsr.final` | `0x0000000000000000` | cleared |

xlt must at minimum model FPSR as a writable/readable register with these sticky bits
for the tests above; the fixture clears FPSR between groups.

## 13. TCG-vs-architecture notes ("TCG 实测为准" items)

1. `fcvt.s.d` of a double sNaN/qNaN whose payload sits in the low 29 bits yields the
   default float NaN `0x7fc00000` (payload truncated to zero). The fixture records the
   TCG value; do not compare against an x86 host conversion.
2. `fcvt.d.s` of a float NaN expands payload bits into 52-bit space
   (`0x7ff8002460000000` for payload 0x123) and quietens sNaN. This is the expected
   lossless widening.
3. FMIN/FMAX **propagate** NaN with the input payload quieted; FMINNM/FMAXNM (not
   covered here) return the numeric operand. `fmin.p0_m0` returns -0 and
   `fmax.p0_m0` returns +0.
4. FCVTZ* saturate (int min/max) for out-of-range and inf, return 0 for NaN, and always
   round toward zero regardless of FPCR.RMode.
5. FZ=1 flushes input denormals and produces zero for denormal results; FZ does not
   affect NaN handling (DN does).
6. `frintx` is RMode-sensitive; `frintn/p/m/z/a` are not. `frinta` ties away from zero,
   `frintn` ties to even.
7. FPCR reset value on TCG is 0 (RN, FZ=0, DN=0); FPCR.RMode write is `mode<<22`;
   FPSR sticky bits are IOC=bit0, IXC=bit3, UFC=bit4.

## 14. What xlt must match for t144

Minimum instruction set covered by this oracle (all scalar, no SIMD vector ops):

`fmov` (GPR<->D/S in both directions, immediate), `scvtf`, `ucvtf` (w/x -> s/d),
`fcvtzs`, `fcvtzu` (s/d -> w/x), `fcvt` (s<->d), `fadd`, `fsub`, `fmul`, `fdiv`,
`fabs`, `fneg`, `fsqrt`, `fcmp`, `fcmpe`, `fmin`, `fmax`, `frinta`, `frintn`, `frintp`,
`frintm`, `frintz`, `frintx`, plus FPCR (FZ, DN, RMode, full 64-bit read/write) and
FPSR (IOC/IXC/UFC sticky bits, full read/write).

The engine can self-check by running this ELF (`xlt run fp_oracle.elf`) and comparing
stdout to the TCG stderr stream byte-for-byte; the expected sha256 is
`3cac1e8607d4b49d6fc99a28aac5722d1ace45bd039fed75a5ce36ca7c73f476`.

## 15. Artifacts

| path | content |
| --- | --- |
| `/data2/xlt-work/t143/fp/fp_oracle.c` | fixture source |
| `/data2/xlt-work/t143/fp/{start.S,link.ld,build.sh}` | bare-metal build |
| `/data2/xlt-work/t143/fp/fp_oracle.elf` | built ELF (sha above) |
| `/data3/xlt-logs/t143/fp-run1.err`, `fp-run2.err` | two identical oracle streams |
| `/data3/xlt-logs/t143/fp-serial.log`, `fp-stdout.log` | empty (semihosting goes to stderr) |

The fixture tree is scratch-only for this task; a later task can move it into
`xlt/tests/fixtures/p2/fp/` together with the build script.
