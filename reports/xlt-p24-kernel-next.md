# P2.4 kernel entry — STNP/LDNP, bad-PC validation and next stop

Status: implementation/verification complete; report only, no commit.
Date: 2026-12-05.

## Changes

- `xlt/src/decode.cpp`: map Capstone `LDNP`/`STNP` to the existing pair
  opcodes (`kLdp`/`kStp`). The pair load/store path already uses the neutral
  `kVecLd`/`kVecSt` conversion for q operands, so integer and q forms share
  the same translation/store path. STNP/LDNP have no writeback; Capstone
  reports `writeback=0`, so the pair address/writeback logic is unchanged.
- `stgp` remains unsupported and is never silently treated as a normal pair.
  Capstone 4.0.2 cannot decode `0x69000440` (`stgp x0,x1,[x2]`), so the
  decoder marks it unsupported and reports the PC/word.
- `xlt/src/libxlt.cpp`: before translating a JIT block, reject a PC outside
  the executable windows: pflash `0x0..0x04000000` or guest RAM
  `[ram_base, ram_base+ram_size)`. The error is `xlt: bad PC 0x...`.
- `XLT_P2_AFTER_PC=<pc>`: optional one-shot switch that activates the P2
  interpreter when the dispatcher first reaches `<pc>`; default off.
  `xlt/src/p2.cpp`/`p2.h` gained a one-shot `P2Engine::activate()` latch.
- `xlt/tests/decode_test.cpp`: STNP/LDNP integer and q pair forms, no
  writeback, access width/count; STGP unsupported regression.

## Verification

Clean build:

```
make -C xlt clean && make -C xlt -j8   # rc 0
```

Warnings: 159, all from `/usr/lib/llvm-18/include`; no xlt-source warning.

Tests:

```
make -C xlt test
# decode 695, exclusive 36, p2_idregs 66, p2_irq 79, vector smoke: PASS
```

P1/P2 parity with the rebuilt QEMU binary:

```
QEMU=/data2/xlt-work/t132/qemu-8.2.2-xlt-build/qemu-system-aarch64
bash xlt/qemu/p1/run.sh                 # PASS
bash xlt/qemu/p2/run.sh --engine xlt    # 259/19/419/316/26 B PASS
```

Fixture checks:

- STNP/LDNP engine smoke (`stnp x8,x9,[x0]` then `ldnp`): JIT rc 0.
  Under `XLT_P2_AFTER_PC=0x40080000` the same fixture is executed by P2 and
  also rc 0, covering the pair semantics in both engines.
- Bad-PC fixture (`br 0xffffffff`): rc 1, stderr exactly
  `xlt: bad PC 0x00000000ffffffff`.
- mmu16k: TCG and xlt stdout sha256 unchanged
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
- Distro AAVMF 60 s: 78 B, sha256
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`
  unchanged.

## DEBUG 7G payload chain

Command equivalent to `xlt/qemu/p2/boot.sh --machine xlt --mem 7G --smp 1
--vars-fresh --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd
--vars /home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd`.

Serial: **26,628 B**, sha256
`cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`
(exactly the t132/t139 baseline). It still reaches:

- `[Bds]Booting`
- `== XNULOADER v3 ==`
- kernel VA/PA and `jumping to f745d4a8`
- no stderr before the new stop.

After the jump, STNP at `0xfffffff007afe188` (`0xa8002468`, kernel entry
offset `+0x6a0ce0`) is no longer the stop. The next unsupported instruction is:

```
PC:   0xfffffff00744f884
Word: 0x9e6703e0
Insn: fmov d0, xzr
```

Module offsets (kernel image base `0xfffffff007004000`, entry
`0xfffffff00745d4a8`):

- image offset: `0x44b884`
- relative to entry: `-0xdc24`

QEMU stderr tail:

```
xlt: unsupported P2 instruction 9e6703e0 at fffffff00744f884
```

No Darwin/panic serial output was produced after the jump; the serial stays
at 26,628 B.

## Notes / next step

- The earlier 78 B `scvtf` stop is the separate distro firmware path and is
  unchanged; it is not this DEBUG payload run.
- Next kernel blocker is scalar FP/SIMD (`fmov d0, xzr`) at image offset
  `0x44b884`; this is outside t141's STNP scope.
- Files changed (uncommitted): `xlt/src/decode.cpp`, `xlt/src/libxlt.cpp`,
  `xlt/src/p2.cpp`, `xlt/src/p2.h`, `xlt/tests/decode_test.cpp`.
