# xlt P2.4 kernel-entry diagnosis (t135)

## Outcome

`XNULOADER` reaches `jumping to f745d4a8` on `-M xlt` at 7 GiB, but the guest does not
produce a P2 instruction/exception trace at or after that address. The immediate
blocker was a **4 KiB TTBR1 translation bug**: `translate()` used `T0SZ` for both
TTBRs and masked every table index to 9 bits. With `T1SZ=26` the TTBR1 walk starts at
L1, where only 8 VA bits are valid. TCG uses index `(va >> 30) & 0xff`; xlt used
`& 0x1ff`, read entry `0x1c0` instead of `0xc0`, and raised a level-1 translation
fault. Captain's `xlt/tests/fixtures/p2/mmu16k` reproduces it exactly.

The engine fix is in `xlt/src/p2.cpp`:

* `va_bits_for(use_ttbr1)` selects `T1SZ` (bits 21:16) or `T0SZ` (bits 5:0).
* `start_level(va_bits)` is evaluated per TTBR.
* At the starting level, `index_bits = min(9, va_bits - shift)`; lower levels remain
  9 bits. The TTBR base mask remains `0x0000fffffffff000`.
* `SCTLR_EL1` reset is `0x30c50838` (cortex-a76), matching the TCG fixture's
  `mrs sctlr_el1` before the fixture sets M/C/I.

`xlt run /tmp/mmu16k.elf` now matches TCG byte-for-byte:

```
3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198
```

(ELF sha256 `67c4cbec6e0bd8e0ff794503dcb805de5bea7d79f7e6bde17e0d39dd9fe2d453`.)

## Evidence before the fix

* `XLT_TRACE` with a window at physical `0xf745d4a8` and `XLT_P2_EXC=1
  XLT_P2_FAULT=1` produced **zero P2 lines and zero P2 exception/fault lines**;
  serial stayed at the pre-jump 26,628 B. The loader has already disabled the MMU,
  and the kernel entry therefore runs on the JIT path, not the P2 interpreter.
* QEMU monitor `xp` at physical `0xf745d4a8` reads `0xd503201f14000aed`:
  `0x14000aed` is `b 0xf746005c`, followed by NOP.
* Kernel VA `0xfffffff00745d4a8` maps to PA `0xf745d4a8` inside 7 GiB RAM.
* Captain/t136 TCG oracle: `tcr_el1=0x22a51a251a` (TTBR0 4K/T0SZ=26,
  TTBR1 4K/T1SZ=26), `ttbr0=0xf71b2000`, `ttbr1=0xf71b3000`,
  `mair=0xc08044f00bb44ff`, `vbar=0xfffffff007459000`, `sctlr=0x3454593d`,
  first high-VA fetch `0xfffffff0074529d4`. The 16 KiB hypothesis was wrong:
  `TG1=2` is 4 KiB in TCR encoding.
* A temporary 16 KiB walker was reverted; it was not needed and broke the release
  boot.

## Verification

* `make -C xlt -j8` clean; `make -C xlt test` 5/5 (decode 654, exclusive 36,
  p2_idregs 66, p2_irq 79, vector smoke).
* `p1/run.sh` PASS; `p2/run.sh` PASS 259/19/419/316/26 B.
* `mmu16k` TCG/xlt identical sha `3e5b9b54...` rc0.
* DEBUG AAVMF 2 GiB still reaches DxeIpl as expected; no P1/P2 regression.

## Full-chain status after the fix

t139 re-ran the clean DEBUG recipe after this fix:

* 7G DEBUG+ESP+payload, no trace/force: serial **26,628 B**, sha256
  `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`;
  `BdsBooting`, `== XNULOADER v3 ==` and `jumping to f745d4a8` are present.
  This is identical to t132's DEBUG `dbg7g` result, so the TTBR1 fix does not
  regress the 7G ladder.
* After the jump the kernel executes under P2 and stops at an unimplemented
  `stnp x8,x9,[x3]` (`0xa8002468`) at VA `fffffff007afe188`, PA `f7afe188`,
  kernel offset `+0x6a0ce0`. That is the next engine instruction gap.
* The separate **distro**-firmware 7G path still produces 78 B and
  `scvtf 0x1e620020 at 0x1ff7e0d48`. The same 78 B/sha `b143e9d5...` and the
  same `scvtf` were present in t132's `7g` run before this fix, so they are
  pre-existing and not a regression. `0x1ff7e0d48` is above the 7 GiB RAM end
  (`0x1c0000000`) and is not a genuine kernel FP site.
* Physical `f745d4a8` and high-VA trace windows produced no `XLTTRACE` lines
  before the STNP stop; a dispatch-level `XLT_KIND` trace would be needed to
  list the first 20 post-jump instructions.

## Files

Committed for t140: `xlt/src/p2.cpp`,
`xlt/tests/fixtures/p2/mmu16k/` (5 files), and the two kernel-entry/mmu16k
reports.
