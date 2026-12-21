# t170 — Independent verification: literal loads (t167), LSE atomics (t169) and a 7G long run

Date: 2026-12-06
Branch: feat/xlt-translator (worktree frozen at HEAD `d7be3da`, uncommitted t167/t169 WIP)
Verifier: exp (t170, attempt `19d274ba-e444-456c-af22-56c25fca8f68`)

## Verdict

**FAIL** — the fixtures, the declared regression set, the four-engine equivalence for t167/t169 and the 7G long-run acceptance all pass, but one independent semantic probe finds a real JIT/P2 divergence:

- **F1 (blocker for the JIT path): an unaligned LSE `ldadd` is silently executed by the JIT (`xlt run`, `-M xlt -accel xlt`) instead of taking the architectural alignment fault.** TCG and the P2 interpreter both raise a synchronous data abort with `ESR = 0x96000021` (`EC=0x25`, `DFSC=0x21`, alignment fault), while the JIT completes the access and exits 0. Root cause: `xlt/src/lift.cpp:1488-1528` (`kLseAt`/`kLseCas`) emit plain `emitLoad`/`emitStore` without the alignment check that `xlt/src/p2.cpp:2500` implements for the interpreter. Reproducer and hashes below.

Everything else the task asked for passes; the 7G long run result is reported honestly below (attempt 1 hit the known BDS flake; attempt 2 result recorded at the end).

## Snapshot identity

| item | value |
|---|---|
| snapshot | `/data2/xlt-work/t170/verify` (717 files) |
| snapshot time | 2026-12-06T14:10:21+08:00 |
| HEAD | `d7be3da` (parent `def9d24`, the t164 SIMD-batch commit) |
| dirty paths | 50 (t167 literal + t169 LSE WIP, reports) |
| tracked-diff sha256 | `23528ffd242b53225ed50281dcfba23f91e3a7d1ee6f55faf46681ab962b20d9` |
| engine source hashes | decode `4e1b063d…`, lift `31793b68…`, p2 `4f4b9361…`, jit `f8fc620e…`, vec.cpp `75d54ee8…`, vec.h `8a54d7a6…`, xlt_insn `638cc590…`, libxlt.cpp `7f6179c0…`, fp.cpp `29ee99b2…` |
| fixture sources | vec5/start.S `050dfcdb…`, lse/start.S `69a0d7bb…` |

Note: the tree also contains the t171 initrd work (`xlt/qemu/qemu-8.2.2-xlt.patch`, `xlt/qemu/initrd/`), which is outside this task.

## Build and tests

- `make -C xlt clean && make -C xlt -j16`: rc 0 in 15.42 s.
- xlt binary 11,460,128 B, sha256 `0f0f533f2a33d9c82b7c1379d2d2e89ce6a1c431af72418ed69c8496f1d0e843` (code2 reported 11,460,120 B / `034df73a…`; the 8-byte/sha difference is the build path baked into the binary, same as previous rounds).
- Warnings: 159, all from `/usr/lib/llvm-18` headers, **0 from `xlt/src`/`xlt/tests`** (the 5 sign-compare warnings seen in t163 are gone).
- `make -C xlt test`: 9/9 — decode 867, exclusive 36, p2_idregs 66, p2_irq 79, lse engine test, vec3, vec4, vec5, vector smoke.
- QEMU: copied the patched t163 tree, rebuilt libxlt from the frozen snapshot (`0b2d29fc…`), relinked → 113,060,216 B sha256 `2400d931e8785ae8dee9dcf2098250fdf75bdb62afac1136d360fb42b6a8db66`.

## Fixture results (four engines, byte-identical)

Engines: TCG = pristine `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg -m 256M`; JIT = `xlt run`; P2 = `XLT_P2_AFTER_PC=0x40080000 xlt run`; QEMU = `-M xlt -accel xlt -serial file:`.

| fixture | ELF sha256 | output | sha256 |
|---|---|---|---|
| vec5 (literal) | `fa7a29c6eb019ee1f1e14dff8218483ea3674db43195fe46a7e767e2112e27d2` | 11 lines / 363 B | `286f409ac89173f0…` |
| lse | `82d26aab138aabca17273ace0c73bb4779d117ce9dbeee00de7831b174de8743` | 24 lines / 792 B | `64dae1a807323568399fde869e1b912350fd774de6efad3e2ad3cd12972290d7` |
| mmu16k (regression) | `67c4cbec…` | 8 lines / 470 B | `3e5b9b540138eb89…` |

The expected hashes from code2's reports (`286f409a…`, `64dae1a8…`) reproduce exactly. Note `-M xlt` needs `-serial file:` for semihosting output (same as t163).

## Literal-load semantics (independent hand-check)

vec5's 11 output lines were re-derived from the fixture's data section and checked by hand; all 11 match: q literal little-endian `887766554433221100ffeeddccbbaa99`; 4-mod-16 unaligned q `08070605040302011817161514131211`; d at 4-mod-8 `0df0fecaefbeadde` + zeroed upper; s `d4c3b2a1` + zeroed upper; 16-byte literal crossing a 4 KiB page `a7a6a5a4a3a2a1a0b7b6b5b4b3b2b1b0`; negative-offset pool `0df0fecaefbeaddeefcdab8967452301`; scalar ldr x6 and ldr w7 forms; high register q31; overwrite by a second literal; literal consumed by `add v0.16b,v3.16b,v3.16b` → `10eeccaa8866442200fedcba98765432`.

## LSE semantics (independent hand-check)

The 24 output pairs (old value, memory after) were checked against the fixture's documented expectations: **24/24 PASS**, including

- `ldadd` 32-bit old 5/new 8; 64-bit old 100/123; byte old 10/210; halfword 0x1234/0x2345;
- `ldclr` 0xff→0xf0; `ldeor` 0xff→0xaa; `ldset` 0x12→0x52;
- signed min/max: `ldsmax` −5→−1, `ldsmin` −5→−7; unsigned: `ldumax` 5→0x80000000, `ldumin` 5→1;
- `ldaddal`/`ldaddl` ordering variants; `stadd` with Rt=xzr leaves x6=0x55 and memory 4+6=10; `stclr` 0xff→0xf0;
- `swp` 0x1111→0x2222; `swpa` 0x1122334455→0x66778899aa;
- `cas` success 5→9 and mismatch (memory unchanged 9); `casa` 0x10→0x20; `casalb` 3→4; `casb` mismatch unchanged;
- page-end 8-byte `ldadd`/`ldaddal` at the last 8 bytes of a 4 KiB page.

## F1 — unaligned LSE: JIT does not take the alignment fault

Independent probe `/data2/xlt-work/t170/sem/unaligned.S` (SPDX, pure asm; ELF sha256 `1b57fbc175b6bf571911f282d55f41c59a6e31aae86eb8dd500fbeec34859116`):

```asm
adr x1, dat
add x1, x1, #1          // deliberately misaligned
mov w8, #1
ldadd w8, w8, [x1]      // AArch64 requires an alignment fault here
```

| engine | output | rc |
|---|---|---|
| TCG (`-M virt -accel tcg`) | `unaligned-fault esr far elr:` + `96000021` / `4008c009` / `40080108` (nibble order as printed by the probe is low-nibble-first; values are ESR 0x96000021, FAR 0x4008C009, ELR 0x40080108) | 1 |
| xlt P2 (`XLT_P2_AFTER_PC=0x40080000 xlt run`) | identical fault output | 0 |
| **xlt JIT (`xlt run`)** | **`unaligned-nofault`** | **0** |
| **xlt QEMU (`-M xlt -accel xlt`)** | **`unaligned-nofault`** | **0** |

So TCG and P2 agree on the fault (`EC=0x25`, `DFSC=0x21`), while the JIT (default `xlt run` and the QEMU accelerator, which is the path used for the 7G kernel) silently performs the misaligned atomic. `xlt/src/p2.cpp:2500` has the check; `xlt/src/lift.cpp:1488-1528` has none. This matters for any guest that relies on alignment faults (and for QEMU/T CG parity), so it is filed as a blocker for the JIT path; the P2 interpreter is correct.

## Regressions

- P1 runner PASS; P2 runner PASS 259/19/419/316/26 B.
- mmu16k 470 B `3e5b9b54…` (all four engines).
- FP oracle: 176 lines / 5,387 B sha `3cac1e8607d4b49d…` (unchanged).
- AAVMF distro 60 s: serial 78 B sha `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (unchanged).
- Tests 9/9; provenance clean (667 tracked); check-links 57/416 baseline.

## 7G long run (7 GiB, DEBUG firmware + ESP + payload, `-M xlt -accel xlt`, 1500 s)

Setup: `/data2/xlt-work/t170/run_7g_t170.py --smp 1 --mem 7G --timeout 1500`; QEMU `2400d931…`; fresh copy of the known-good varstore `/data2/xlt-work/t145/vars-t145-7g.fd` (sha256 `b5d61568e03128e06e2abaccec16f99be01caf835f1f78c6dc5f6a1d0ef468db`); ESP `/data2/xlt-work/t133/esp`; payload `0xF0000000`; host load recorded per run.

- **Attempt 1 (`t170-7g-r1`)**: rc 124 (timeout) at 1500.032 s, serial **13,315 B**, stuck after `Loading driver … VariableRuntimeDxe.efi` with
  `ASSERT [DxeCore] …/MdePkg/Library/BaseLib? (Mem/Pool.c(484)): Offset == MaxOffset` and no `XNULOADER`/jump. This is the boot flakiness already documented in t169 (4/5 earlier attempts failed inside BDS with different asserts); the run is not evidence about the LSE site.
- **Attempt 2 (`t170-7g-r2`)**: **PASS on the task's acceptance.** rc **70** (not timeout) at **1008.457 s**, serial **26,628 B** sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8` — byte-identical to the TCG baseline prefix; `== XNULOADER v3 ==` at line 217, `jumping to f745d4a8` at line 246; the LSE site at kernel `+0x2DFE34` executed with **no LSE trap**; the kernel continued and stopped at `ffffff f007306384` (kernel offset **+0x302384**) on `0x0e205800` = **`cnt v0.8b, v0.8b`** (ASIMD two-register miscellaneous, next class), exactly reproducing code2's t169 result. No `pmap_startup`/Darwin/panic was reached; the post-`cnt` work is the next blocker. Attempt 1's Pool.c(484) assert did not recur with the same varstore, confirming boot flakiness rather than an LSE defect. Host load at launch 3.3; run window 14:39:13–14:56:02.

The task's acceptance is the 26,628 B prefix `cf8a777b…` plus the post-`+0x2DFE34` behaviour. Code2's own t169 run reached it (`jumping to f745d4a8` at 14:01:48, LSE site passed, stop at `+0x302384` `cnt v0.8b,v0.8b` after 6 min 02 s); this independent run **confirms that result exactly** (same serial hash, same jump target, same next stop and encoding, rc 70).

## Artifacts

`/data2/xlt-work/t170/`: `snapshot.txt`, `run_7g_t170.py`, `fix/` (vec5/lse/mmu16k ELFs), `sem/` (unaligned probe), `out/{lse,vec5,mmu16k,unaligned}/`, `qemu/`.
`/data3/xlt-logs/t170/`: serial/timeline/err/rc for `t170-7g-r1` and `-r2`, `provenance.log`, `check-links.log`, parity logs.

## Recommendations

1. Fix F1: add the natural-alignment check to the JIT LSE lowering (`xlt/src/lift.cpp:1488-1528`, mirror `xlt/src/p2.cpp:2500`) and add a JIT-side test so `xlt run unaligned-ldadd` raises `ESR 0x96000021` like TCG/P2; re-verify with the probe in this report.
2. Before t171's initrd work, consider re-running the 7G ladder with the JIT alignment fix to see whether any boot flakiness is alignment-related (the BDS asserts are more likely pool/heap, but the LSE path is now reachable in the kernel).
3. Keep the known-good varstore rule: copy `vars-t145-7g.fd` from a stopped QEMU only; never copy a live varstore (t167's torn varstore produced a false DxeCore CRC assert).

## Addendum — attempt 2 re-check of F1 (2026-12-11, code5)

The original verification stands. The one blocker it filed, **F1 (JIT silently executing an
unaligned LSE atomic)**, has since been fixed in the engine; this addendum records the
independent re-check of that blocker on the current tree.

- Code: `xlt/src/lift.cpp:1380-1381` documents and implements "LSE atomics and exclusive
  accesses require natural alignment; under `XLT_JIT_MMU=1` record a pending alignment fault
  (DFSC 0x21) and exit through `finalizeRegion` so P2 delivers it".
- Probe: the same `/data2/xlt-work/t170/sem/unaligned.elf` (6,9584 B, pure asm, misaligned
  `ldadd w8,w8,[x1]` at 0x4008001c).
- Result on the current build (`make -C xlt -j16`, xlt 16,571,656 B sha256 `d3ae8f85e451df63…`):

| engine | output | rc |
|---|---|---|
| `xlt run` (JIT) | `xlt: alignment fault (exclusive or atomic access, ESR 0x96000021) at 0x40080018 addr=0x40080c09 size=4` | 70 |
| `XLT_P2_AFTER_PC=0x40080000 xlt run` (P2) | `FIRST-EXC cpu=0 ec=25 iss=21 elr=40080018 … far=40080c09` + `unaligned-fault esr far elr:` | 0 |

So the JIT now raises the same architectural fault as TCG/P2 (`EC=0x25`, `DFSC=0x21`,
FAR 0x40080C09) instead of the previous `unaligned-nofault`; **F1 is resolved**. A JIT-side
regression for it now exists in `xlt/tests/jit_mmu_test.cpp` (`enc_ldadd64` fault case).

Recommendation 1 of this report is therefore satisfied and can be closed. Recommendations 2–3
(7G ladder after the fix; never copy a live varstore) remain as process rules.
