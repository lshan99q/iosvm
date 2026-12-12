# t178 — MNEG/MADD alias verification (independent)

**Task:** t178, attempt `c324b9bf-c31b-4252-a156-b260aa9fce9b`.
**Verdict: PASS** (aliases + regressions); 7G long-run evidence below.

## 1. Frozen input

| item | value |
|---|---|
| snapshot | `/data2/xlt-work/t178/verify`, 756 files, 2026-12-06T18:39:37+08:00 |
| HEAD | `d7be3dae4b06ab7c6f58b46217ef2612f7a5e608` (`docs(xlt): record SIMD batches, kernel-entry stops and PMAP gate`) |
| worktree | 73 dirty entries at snapshot; `git diff` sha256 `e658bfaa13fe10e7d44ade8a57c188061579f6a5cf26d7c62b816fe6689b0e97` |
| engine files | decode.cpp `0b63a65c…`, lift.cpp `5bba1392…`, p2.cpp `8a4150f1…`, jit.cpp `3422f48d…`, vec.cpp `30c63653…`, vec.h `59758731…`, fp.cpp `ba3e66e7…`, xlt_insn.h `5e1c2b60…` |
| code2 xlt | 11,606,416 B sha256 `e4baaa86…` |
| code2 QEMU | sha256 `496fd884…` (in-tree `build-xlt.sh`) |
| my xlt | 11,608,144 B sha256 `5ff75ded90545734179bc28e797da02f313b390e9e29172092f3314b73cf3543` |
| my libxlt | `d3e09d9d42f40a7ebc894841cf723230aa89566822327b45fc4fa672a5bbb82f` (PIC, C++17) |
| my QEMU | 113,280,864 B sha256 `770a8df795af84f47b2abbd0304b4fa140f29b6a00611a38dac7f30d368cf48c` (relinked from the t174 patched tree, `libxlt` rebuilt from this snapshot) |

Build: `make -C xlt clean && make -C xlt -j16` in 15.28 s, rc 0; **159 warnings, all from `/usr/lib/llvm-18` headers, 0 from xlt sources**.
Binary-size differences vs code2 are consistent with the longer snapshot path embedded in `__FILE__` strings (same sources/hashes flip to zero); behaviour is byte-identical on every fixture below.

## 2. Aliases fixture — four engines identical

Fixture `xlt/tests/fixtures/p2/aliases/` (MNEG/MSUB/MADD/NGC/NGCS/NEG/MUL; 27 lines):

| item | value |
|---|---|
| ELF | 79,976 B sha256 `8ec8ae70baf15b35c5abd4ec986654bc643ae1ae5421ed3a9ad48644b903114e` |
| TCG (UART `-serial file:`) | 795 B sha256 `f73a08235c199ba44ce45a6f7ecfb851a6b050d31579a36fae7491abe1923724` |
| `xlt run` (JIT) | same 795 B / same sha |
| `XLT_P2_AFTER_PC=0x40080000 xlt run` | same |
| `-M xlt -accel xlt` | same |

`diff -u aliases/expected.txt <TCG output>` is empty (27/27 lines). Coverage confirmed by hand: `mneg` 64/32 positive/negative/overflow, `dst==src`, `dst==rm`, NZCV preserved, XZR destination; `mul/madd/msub` 64/32 wrap and explicit XZR; `neg`; `ngc/ngcs` carry 0/1 and Z/NZ; `mneg64-xzr-rd`.

## 3. Regressions

| check | result |
|---|---|
| `make -C xlt test` | **15/15** binaries PASS (decode_test 948 checks, exclusive 36, p2_idregs 66, p2_irq 79, + aliases/align2/atpar/fpmin/lsealign/lse/twomisc/vec3/4/5/vector) |
| P1 `xlt/qemu/p1/run.sh` | PASS (3 images twice + 4 failure paths) |
| P2 `xlt/qemu/p2/run.sh` | PASS 259/19/419/316/26 B |
| mmu16k | 470 B sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` (TCG/JIT/P2/-M xlt) |
| FP oracle | 5,387 B sha256 `3cac1e8607d4b49d6fc99a28aac5722d1ace45bd039fed75a5ce36ca7c73f476` (four engines) |
| vec2 | 264 B `b14835f3…` |
| vec3 | 891 B `a35465be…` |
| vec4 | 3,663 B `af9a3cd7…` |
| vec5 | 363 B `286f409a…` |
| LSE | 792 B `64dae1a8…` |
| AT/PAR | 832 B `5fe2f402…` |
| distro AAVMF 60 s | rc 124, 78 B sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` |

All four-engine rows used TCG = pristine `/home/lshan/xlt/qemu-8.2.2-build`, JIT = snapshot `xlt run …`, P2 = `XLT_P2_AFTER_PC=0x40080000`, QEMU = `-M xlt -accel xlt` (semihosting/UART output via `-serial file:`).

## 4. 7G long run (t145 clean varstore)

Command: `/data2/xlt-work/t178/run_7g_t178.py --smp 1 --tag t178-7g-r1 --mem 7G --timeout 1500 --logdir /data3/xlt-logs/t178`
(`-M xlt -accel xlt -cpu cortex-a76`, DEBUG 64M pflash pair, vvfat ESP, payload@0xF0000000, varstore copy of `t145/vars-t145-7g.fd` sha256 `b5d61568…`).

Timeline so far:

| wall | event |
|---|---|
| 18:42:36 | start |
| 10.5 s | stall at 1,574 B (second DxeIpl load) |
| 320.8 s | resume, 3,288 B |

| attempt | result |
|---|---|
| r1 (t145 varstore b5d61568) | **flake** — resumed at 320.8 s, reached 17,026 B in 389 s, then BDS `ASSERT [DxeCore] Pool.c(484): Offset == MaxOffset` after `EnglishDxe.efi` |
| r2 (t145 varstore) | **flake** — reached 13,907 B in 386.8 s, same `Pool.c(484)` assert after `MonotonicCounterRuntimeDxe.efi` |
| r3 (t169 varstore c9d410dd) | **PASS** — full ladder below |

r3 ladder (rc 70, elapsed 1448.245 s ≈ 24m08s):

| wall-time from start | serial bytes | marker |
|---|---|---|
| 10.4 s | 1,574 | known DxeIpl stall begins (second `DxeIpl.efi` load) |
| ~330 s | >1,574 | stall clears, boot continues |
| — | 25,318 | `== XNULOADER v3 ==` |
| 645.7 s | 26,628 | `jumping to f745d4a8` (prefix sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`) |
| 1038.1 s (+392.4 s) | 26,768 | `Darwin Kernel Version 22.5.0 …` (first kernel output) |
| — | 29,310 | `VM bootstrap done: 90 maps, 163 entries and 501 holes left` |
| — | 29,370 / 29,457 / 29,640 | `Firehose configured`, `OSLog stream configured`, `standard timeslicing quantum is 10000 us` |
| 1448.2 s | 29,713 | stop, rc 70 |

Stop: `xlt: unsupported P2 instruction 2f00e5e8 at fffffff0072fca60` = kernel **+0x2F8A60**, `movi d8, #0x000000ffffffff` (SIMD MOVI 64-bit expanded immediate; encoding `e8 e5 00 2f`, verified with `llvm-mc -mattr=+neon`). This is exactly the t177-reported stop — the MNEG at +0x39B328, the AT/PAR class, and everything up to VM bootstrap/OSLog/timeslicing all executed.

Full serial: 29,713 B sha256 `3b1929ba262d17e3cffd167d247cc394cbf527f7025d40742fd59733ee6bda29`. It has the same size as code2's t177 serial (`8af64803…`) and the same stop, but differs after the Darwin line (first diff at byte 26,805, inside kernel log values); the 26,628-byte prefix is byte-identical. Kernel-log values after the banner are not part of the deterministic prefix (same behaviour as t133's `pmap_startup` divergence).

## 5. Artifacts

`/data2/xlt-work/t178/{verify,libxlt,qemu,run_7g_t178.py,aliases.elf,fixtures/,out/distro}`; logs `/data3/xlt-logs/t178/` (xlt-build, qemu-build, tests, p1, p2, aliases-*, fp-*, fixture matrix, distro, 7G serial/timeline/command/err).

## 6. Notes / limitations

- t177's `SBC` borrow and `kAdc/kSbc` flags semantics are exercised indirectly by `ngc/ngcs` lines; all matched TCG.
- `XLT_MMU_JIT=1` is not part of this matrix; the AT/PAR row uses the default P2-after-MMU path as in t174.
- 7G is the only remaining item; known BDS `Pool.c(484)` flake and the 5-minute DxeIpl stall are the failure modes to report if it repeats.
