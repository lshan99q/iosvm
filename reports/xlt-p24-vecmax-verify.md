# t183 — vecimm and three-same min/max verification (7G long run)

Independent verification of the two new instruction batches in the shared
worktree (code2 t182/t183 WIP, uncommitted), on a frozen snapshot. Report
written by exp; no source edits, no commit.

Snapshot: `/data2/xlt-work/t183/verify` (771 files, snapshot_at
2026-12-06T21:09:37+08:00, HEAD `82dd9fb`, 75 dirty paths).
xlt build: 15.20 s, binary 11,656,296 B sha256 `8872f682…`;
17/17 test binaries pass; 159 warnings, all LLVM headers, 0 from xlt.
Relinked QEMU `-M xlt`: 113,334,856 B sha256 `b28efb70…` (libxlt
`c009b08c…` built from the snapshot; t176 patched-tree template).

## vecimm (MOVI/MVNI expanded, vector logic immediates, FMOV imm)

Fixture `xlt/tests/fixtures/p2/vecimm`, ELF 67,080 B sha256
`41ccce6e…`. TCG reference (`-M virt,gic-version=3 -cpu cortex-a76
-smp 1 -accel tcg -m 256M`, output on stderr): 50 lines / 1,650 B
sha256 `9d091c3c0d86383157ee7591b84e8149921c4632d9f03c3e4bdc2babdbb9b371`.
`xlt run`, P2 (`XLT_P2_AFTER_PC=0x40080000`), and `-M xlt -accel xlt`
are all byte-identical to TCG (same sha256).

Independent semantic check: `/data2/xlt-work/t183/model_vecimm.py`
decodes the fixture's own instruction stream and re-implements the
AdvSIMD modified-immediate expansion per Arm ARM (`asimd_imm_const`):
MOVI/MVNI cmode 0–7 with LSL 8/16/24, MSL 8/16 (`imm32 =
(imm8<<shift)|(2^shift-1)`, MVNI negates after), the 64-bit MOVI/MVNI
forms (imm8 from bits 5–9 and 16–18, expanded bit-to-byte into each
64-bit lane; `v0.2d` fills both lanes, `d0` zeroes the upper 8 bytes),
ORR/BIC (vector, immediate), and FMOV (vector, immediate) for H/S/D.
Result: **50/50 lines match TCG**; the three initial model mismatches
(lines 17/19/21) were model bugs (wrong imm8 field width / missing
`v0.2d` lane case), not engine differences.

## vecmax (three-same max/min and pairwise max/min)

Fixture `xlt/tests/fixtures/p2/vecmax`, ELF 67,240 B sha256
`6a67eac7…`. TCG reference: 42 lines / 1,386 B sha256
`03d7047ec194a4a4c8216e177b15af3dfd42158caca8d272c942da5e7b7338cc`
(the fixture's `expected.txt` matches TCG byte-for-byte). `xlt run`,
P2, and `-M xlt` are all identical.

Coverage: three-same `smax/umax/smin/umin` for 16B/8B/8H/4H/4S/2S plus
pairwise `smaxp/umaxp/sminp/uminp` for 16B/8B/8H/4H/4S/2S, including
boundary vectors `0x80` vs `0x7f` (signed vs unsigned) and the 64-bit
Q=0 destination cases.

Independent semantic check: `/data2/xlt-work/t183/model_check.py`
re-implements the operations in Python and compares the 42 output
lines. Initial mismatches at lines 29/30/32/34/36/38 exposed a model
error — for Q=0 pairwise max/min the 64-bit result takes pairs from
**both** Vn and Vm lower halves (first half of the result from Vn,
second half from Vm), not only Vn. After fixing, **42/42 lines match
TCG**, confirming the fixture and both engines at ISA level and not
merely expected.txt equality.

## 7G long run (2700 s cap)

Attempt 1 launched 2026-12-06 21:11:14 with the snapshot QEMU
(`b28efb70…`), `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`,
DEBUG 64M pflash pair, fresh copy of the t169 varstore
(`c9d410dd…`), vvfat ESP, payload at 0xF0000000, timeout 2700 s.

Result: rc=70 at 1,511.4 s; serial 29,761 B
sha256 `06f4e5dc4e42ddfa74ef34c9b29eda987cddc42b9d3d60962e0c92fd08109958`.
The deterministic 26,628 B prefix is byte-identical
(`cf8a777b…`); XNULOADER at 25,318, `jumping to f745d4a8` at
26,607 / 21:24:38. The kernel then passes the t177/t178 stops and
reaches **Darwin Kernel Version** (26,628), **pmap_startup** (26,768),
**vm_page_bootstrap** (26,870), OSLog/firehose/long-log configuration
(29,457-29,760), and stops on the first unsupported instruction after
that: `xlt: unsupported P2 instruction 0e0c0401 at fffffff00733386c`
= **`dup v1.2s, v0.s[1]`** (Advanced SIMD DUP element; kernel offset
0x32F86C). No engine trap occurs before pmap_startup; the DUP gap is a
new, later blocker (t183 result is still PASS for the two instruction
batches, and the long run reaches the required pmap milestone).

## Gates

- `python3 tools/provenance-check.py --root .` → clean (724 tracked files)
- `python3 tools/check-links.py` → 57 problems over 418 references,
  identical to the pre-existing main baseline (none caused by this report)

## Reproducible commands

```
# snapshot + build (from /data2/xlt-work/t183/verify)
make -C xlt clean && make -C xlt -j16
make -C xlt test

# TCG oracle for the two fixtures
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg \
  -m 256M -kernel vecimm.elf -semihosting-config enable=on,target=native \
  -display none -monitor none -no-reboot 2>vecimm-tcg.err
xlt run vecimm.elf
XLT_P2_AFTER_PC=0x40080000 xlt run vecimm.elf

# 7G long run
python3 run_7g_t183.py --smp 1 --tag t183-7g-r1 --mem 7G --timeout 2700 \
  --logdir /data3/xlt-logs/t183
```

## Artifacts

- /data2/xlt-work/t183/{snapshot.txt, worktree.diff, fixtures/,
  qemu/, libxlt/}
- /data2/xlt-work/t183/model_check.py, model_vecimm.py
- /data3/xlt-logs/t183/serial-t183-7g-r1.log, timeline, err, rc
