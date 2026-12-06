# xlt P2.4 — SIMD&FP PC-relative literal loads (vec5)

Status: implemented and locally verified in the worktree; **not committed**
(a later commit task owns commit/push). Baseline: `def9d24` (SIMD batches
t164) plus the uncommitted t167 work. Author for any later commit: `lshan99q`.

Task: t167. The 7G kernel stopped at `ffffff f007465748` (kernel `+0x4615F8` for
the t159 image) on `9cfff7c1` = `ldr q1, <literal>`: a SIMD&FP PC-relative
literal load, the only unsupported instruction class between the t159 build and
the next kernel instruction. This batch implements that class and the adjacent
PC-relative literal forms.

## Scope

Implemented in `xlt/src/{xlt_insn.h,decode.cpp,lift.cpp,p2.cpp}` and covered by
`xlt/tests/decode_test.cpp`, `xlt/tests/fixtures/p2/vec5/` and
`xlt/tests/vec5_engine_test`:

| Family | Forms |
|---|---|
| SIMD&FP literal | `ldr q0-q31, <label>` (128-bit), `ldr d0-d31, <label>`, `ldr s0-s31, <label>` |
| scalar literal | `ldr wt, <label>`, `ldr xt, <label>`, `ldrsw xt, <label>` — already supported, retained and now fixture-covered |
| unsupported | `prfm <label>` keeps its explicit trap (no consumed value, not on the kernel path) |

New opcode `kVecLdrLit`. `Insn.access_width` is the transfer size (`16` for Q,
`8` for D, `4` for S); operand 0 is the vector destination and operand 1 is a
`kImm` holding the resolved target address.

### Semantics notes

- **Address.** `target = instruction_address + sign_extend(imm19) * 4`, decoded
  from the raw word by capstone as an absolute address (capstone is driven with
  the real guest PC, so the immediate already includes the PC-relative base).
  The load is a normal aligned *check-free* data access: A64 permits unaligned
  literal loads, and the fixture covers a 16-byte load at a 4-mod-16 address and
  a `d` load at a 4-mod-8 address.
- **Access path.** The JIT lowers the load to one or two `emitLoad` calls (two
  8-byte halves for Q, one access for D/S) and the P2 interpreter uses
  `read_data` (two 8-byte reads for Q). Both therefore inherit the existing
  RAM/MMIO split, MMU translation, and async-abort / bad-memory delivery of ordinary
  loads: a faulting literal target takes the same path as a faulting `ldr`.
- **No writeback / no base register.** Literal forms have no addressing-mode
  side effects; `writeback` stays false and no GPR is touched.
- **Unchanged scalar path.** Scalar `ldr`/`ldrsw` literals already used the
  `kImm` target fallback in the shared load case; they were not modified, and
  vec5 re-verifies them.

## Fixture (vec5)

`xlt/tests/fixtures/p2/vec5/{start.S,link.ld,build.sh}`: 11 output lines.

1. `ldr q0, lit_q0` — 16-byte-aligned pool entry.
2. `ldr q0, lit_q1` — target at `+0x…014` (4-mod-16), unaligned 16-byte access.
3. `ldr d0, lit_d0` — target at 4-mod-8.
4. `ldr s0, lit_s0` — 32-bit transfer, upper 96 bits zeroed.
5. `ldr q0, lit_page` — target at `0x…2ffc`, the 16-byte load crosses a
   4 KiB page boundary (both pages mapped, so no fault; exercises chunked access).
6. `ldr q0, lit_back` — constant pool placed before `_start`, negative `imm19`.
7. `ldr x6, lit_x` / `ldr w7, lit_w` — scalar literal loads, printed via `fmov d0`.
8. `ldr q31, lit_q0` — literal into a high register.
9. two consecutive `ldr q0` — second literal overwrites the first value.
10. literal value consumed by `add v0.16b, v3.16b, v3.16b`.
11. exit through semihosting `SYS_EXIT`.

`xlt/tests/vec5_engine_test` builds the fixture and requires the JIT and P2
outputs to match the TCG-derived digest.

## Verification

| Engine | Result |
|---|---|
| TCG (`-M virt,gic-version=3 -cpu cortex-a76 -semihosting`) | 11 lines / 253 B, sha256 `286f409ac89173f0e6e14dd03b8fd9419009f7339c3905359f0065116ff89be9` |
| xlt JIT (`xlt run`) | identical digest |
| xlt P2 (`XLT_P2_AFTER_PC=0x40080020 xlt run`) | identical digest |
| `-M xlt` (`-accel xlt`, 256M, `-serial file:`) | identical digest |

- `xlt/build/xlt` sha256 `7e939fb5cd5c77ca23f43d6721d824be3725334d1af5b691fa3e5a41019e7da3` (11,412,288 B).
- `xlt/build/fixtures/p2/vec5.elf` sha256 `fa7a29c6eb019ee1f1e14dff8218483ea3674db43195fe46a7e767e2112e27d2` (79,064 B).
- `-M xlt` QEMU rebuilt in-tree from the same sources: sha256
  `c06178b1bd76bcff31ae56758a6e0e5309372afae8479afa8099104fb619d427`.
- `make -C xlt test`: 8/8 PASS (decode 828 checks incl. new literal test,
  exclusive 36, p2_idregs 66, p2_irq 79, vec3, vec4, vec5 JIT+P2, vector smoke).
- P1 parity PASS; P2 parity PASS with 259/19/419/316/26 B (all five fixtures
  byte-identical to TCG).
- mmu16k: TCG and `-M xlt` both `3e5b9b54…` (470 B) — unchanged.
- Distro AAVMF 60 s: serial 78 B `b143e9d5…` (rc 124 from timeout) — unchanged.

## Kernel reach (7G)

The 7G boot (1500 s, `-M xlt -accel xlt`, 7G, payload at 0xF0000000) is the
gating experiment: the t159 build reached the payload jump and stopped inside
the kernel on `ldr q1, <literal>`; this build must get past that instruction.

### 7G run (new QEMU, 1500 s)

Command: the standard DEBUG 7G boot (`-M xlt -accel xlt -cpu cortex-a76 -smp 1
-m 7G -net none`, `QEMU_EFI_64M.fd` pflash, ESP `fat:rw:/data2/xlt-work/t133/esp`,
payload loader at `0xF0000000`, `timeout 1500`, `-serial file:…`), QEMU
`c06178b1…` and xlt `7e939fb5…` from this batch.

| item | value |
|---|---|
| varstore | `/data2/xlt-work/t145/vars-t145-7g.fd` sha256 `b5d61568…` (known-good; **do not** copy a varstore from a live QEMU) |
| serial | 26,628 B, sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8` (identical to the t132/t139 baseline) |
| payload jump | `jumping to f745d4a8` at 12:27:34, ≈840 s after launch |
| literal load | **passed** — the t159 stop `ldr q1, <literal>` (`0x9cfff7c1`, kernel `+0x461748`) no longer traps; the kernel keeps running for another 531 s |
| next stop | `xlt: xlt: unsupported LSE atomic at 0xfffffff0072e3e34` (12:36:25) |

Next stop decoded from the image (kernel file offset = Mach-O-header offset
`0x20` + `VA − 0xfffffff007004000`): kernel `+0x2DFE34`, word `0xb8280028` =
**`ldadd w8, w8, [x1]`** (32-bit LSE atomic add, no ordering suffix), after
`mov w8, #1` and before `ldr w8, [x0, #4]`. So the next class on the kernel
path is LSE atomics, not scalar FP.

### First 7G attempt and the DxeCore assert (triage)

The first rerun used a varstore copied from the still-running t159 QEMU
process. That copy was torn: the boot was byte-identical up to 24,947 B and
then asserted at 25,061 B with
`ASSERT [DxeCore] MdeModulePkg/Core/Dxe/Mem/Pool.c(484): Offset == MaxOffset`
instead of `[Bds]Booting UEFI Misc Device`. Re-running the *same* literal build
with the known-good t145 varstore boots through BDS/XNULOADER and into the
kernel, so the assert was a varstore artifact and **not** a firmware regression
from the literal support. Consequence: 7G harnesses must copy the varstore
while no QEMU is writing it.

## Known gaps / next

- `prfm <label>` and other literal `prfm` forms remain explicit traps; the
  kernel path does not execute them so far.
- Literal loads that fault are handled by the shared memory path; no dedicated
  fixture case exercises a faulting literal target (a flat 256M RAM fixture
  cannot place a 16-byte literal outside RAM within the ±1 MiB `imm19` window),
  so fault delivery is verified only by construction/review.
- Next kernel stop is an LSE atomic (`ldadd`, kernel `+0x2DFE34`); LSE
  atomics are the next batch on this path. t165 (FMINNM/FMAXNM + JIT
  `movz/movk`+`subs` root cause) remains queued behind it.
- 7G reruns need a clean (non-live-copied) varstore; the t145 varstore
  (`b5d61568…`) is the known-good image.
