# t172 — Independent verification: JIT LSE alignment fix, NEON two-register misc, 7G long run

Date: 2026-12-06
Branch: feat/xlt-translator (frozen worktree, HEAD `d7be3da` + t171 WIP)
Verifier: exp (t172, attempt `8e870776-679b-48a3-994d-6cc9f373a4f6`)

## Verdict

**FAIL** — the F1 fix from t170 is genuinely fixed (unaligned LSE now faults in both the JIT and P2, matching TCG), the twomisc batch and every declared regression pass, and the 7G long run reproduces the expected prefix and new stop. But the extended alignment matrix requested here finds two remaining engine divergences:

- **F2 (medium, P2): `ldxr x8, [unaligned]` does not raise the alignment fault in the P2 interpreter.** TCG faults with ESR `0x96000021` (FAR `0x40081001`, ELR `0x40080081`); the JIT host-traps with the same ESR/address; P2 executes the load and prints `case-nofault`. The P2 exclusive group (`xlt/src/p2.cpp:2394-2440`) still lacks the natural-alignment check that P2's LSE path has (`p2.cpp:2500`), and that the JIT emits for exclusives (`xlt/src/lift.cpp:1391-1463`).
- **F3 (low, JIT): `stxr w2, w8, [unaligned]` host-traps in the JIT but does not fault in TCG/P2.** When the exclusive monitor is not claimed, QEMU TCG fails the store (status 1) without performing the memory access and without an alignment abort; the JIT's unconditional `emitAlignFaultCheck` before the helper turns this into a host trap. This is a JIT-vs-TCG divergence in the opposite direction (over-strict); it needs an Arm ARM check whether the alignment fault is required even for a failed exclusive store. Low severity for the boot path.

F1 was the t170 blocker and is verified fixed. Everything else in the task's list passes. Also note a correction to the t170 report: the guest ELR printed there as `0x40080108` was a nibble-order misread; the actual value is **`0x40080018`** (same as the JIT's reported faulting PC).

## Snapshot identity

| item | value |
|---|---|
| snapshot | `/data2/xlt-work/t172/verify` (735 files) |
| snapshot time | 2026-12-06T15:38:52+08:00 |
| HEAD | `d7be3da` (docs commit; parent `def9d24` t164 SIMD batches) |
| dirty paths | 63 (t167/t169/t171 WIP + reports) |
| tracked-diff sha256 | `a85bf985bcbcec65a9827f6253260d4798e41f59ca40dc5a8bc4532f87fe48a1` |
| engine hashes | decode `174a2dd4…`, lift `822264c4…`, p2 `1c7a5dd1…`, jit `6eeccdd1…`, vec.cpp `75d54ee8…`, vec.h `8a54d7a6…`, xlt_insn `638cc590…` |
| build diffstat | 12 files changed, +1220/−46 |

## Build and tests

- `make -C xlt clean && make -C xlt -j16`: rc 0, 15.11 s.
- xlt binary 11,589,216 B sha256 `34e384142a05d8735d7e673dc09f4c1b087f05512229d33c156d779fe16fc58f` (code2 reported 11,589,208 B / `72d25ac9…`; difference is the build path baked into the binary, as in previous rounds).
- Warnings 159, all from `/usr/lib/llvm-18` headers, **0 from `xlt/src`/`xlt/tests`**.
- `make -C xlt test`: **12/12** — decode 913, exclusive 36, p2_idregs 66, p2_irq 79, FMINNM/FMAXNM, lsealign, lse, twomisc, vec3, vec4, vec5, vector smoke.
- QEMU: rebuilt `libxlt.a` (`5ca929b8…`) from the frozen snapshot, relinked the patched QEMU tree → 112,516,176 B sha256 `1071a9f3c4cb0edcf2a1182f00e6dea2fc98b0adf8c291c218964d495d5f6dba`. Important build detail: the inherited `build.ninja` still pointed `-L` at the old t155/t170 libxlt dirs; after correcting it to `/data2/xlt-work/t172/libxlt` the binary contains `xlt_lse_align_fault` and the new messages (verified with `strings`/`nm`).

## F1 — unaligned LSE (the t170 blocker)

Probe `/data2/xlt-work/t172/sem/unaligned.S` (ELF sha256 `1b57fbc175b6bf571911f282d55f41c59a6e31aae86eb8dd500fbeec34859116`), `ldadd w8, w8, [x1]` with `x1 = dat+1`:

| engine | result |
|---|---|
| TCG | guest fault: ESR `0x96000021`, FAR `0x40080C09`, ELR `0x40080018` |
| xlt P2 | identical guest fault output |
| xlt JIT | `xlt: alignment fault (LSE atomic, ESR 0x96000021) at 0x0000000040080018 addr=0x0000000040080c09 size=4`, rc 70 |
| `-M xlt -accel xlt` | same host-trap message (through the accelerator), rc 70 |

No `unaligned-nofault` anywhere. The JIT/P2 behaviour matches TCG (the JIT reports the ESR and the access address; P2 reports the full guest FAR/ELR).

## Extended alignment matrix

One build per case (`sem/align2.S` + `-DCASE=n`, ELF sizes 78,848 B), run on TCG, P2, JIT and `-M xlt`:

| case | access | TCG | P2 | JIT |
|---|---|---|---|---|
| 1 | `ldadd w` at +2 | fault ESR 0x96000021, FAR 0x40081002, ELR 0x4008001c | identical | host trap, addr 0x40081002 size 4 |
| 2 | `ldadd x` at +1 | fault, FAR 0x40081001, ELR 0x4008001c | identical | host trap, addr 0x40081001 size 8 |
| 3 | `ldaddh w` at +1 | fault, FAR 0x40081001 | identical | host trap size 2 |
| 4 | `ldaddal w` at +3 | fault, FAR 0x40081003 | identical | host trap size 4 |
| 5 | `swp x` at +1 | fault, FAR 0x40081001 | identical | host trap size 8 |
| 6 | `cas x` at +1 | fault, FAR 0x40081001, ELR 0x40080020 | identical | host trap |
| 7 | **`ldxr x` at +1** | fault, FAR 0x40081001, ELR 0x40080081 | **case-nofault** | host trap |
| 8 | **`stxr w` at +1** | **case-nofault** (monitor not claimed) | case-nofault | **host trap** |
| 9 | `ldadd x` crossing page end | fault, FAR 0x40082FF5, ELR 0x400800c1 | identical | host trap |
| 10 | aligned `ldadd x` control | case-nofault | case-nofault | nofault (stats only) |

Cases 1–6 and 9 confirm the fix across widths (b/h/w/x), A/L ordering variants, swp/cas and page-boundary crossing. Case 10 is the negative control. F2/F3 come from the exclusive-access cases 7/8.

## NEON two-register miscellaneous batch (t171)

Fixture `xlt/tests/fixtures/p2/twomisc`, ELF 67,880 B sha256 `a09f18abdfec6e4fdaf10ed8b04a0383f84d6cfe68c2ed29c30157e36daa7e09`; output 37 lines / 1,221 B sha256 `2493e30df7f3b5fc…`, **TCG = JIT = P2 = `-M xlt` = `expected.txt`**. Independent hand-checks against the fixture data:

- `cnt v0.16b`: popcounts `00010203040506070108040404040404`; 8-byte form clears the upper half.
- `rbit v0.16b`: `0080c0e0f0f8fcfe01ffaa55f00fcc33` (e.g. 0x01→0x80, 0x03→0xc0, 0x80→0x01, 0xaa→0x55).
- `cmeq/cmgt/cmge/cmle/cmlt v0.4s, #0` on `{-5,-1,0,0x80000000}`: `0,0,0xffffffff,0` for cmeq/cmge, all-ones for cmle, `ff×2 / 0 / ff` for cmlt; cmtst `ffffffff ffffffff 0 0`.
- `sqabs/sqneg` saturation: 0x80000000 → 0x7fffffff, −128 → 127, 127 → −127, etc.
- `abs`/`neg` wrapping kept, `sabd` lane 4 = `0xffffffff` (no saturation), `uabd` byte lanes `{5,1,10,50,100,250,248,99,…}`.
- `addp` 4S `{3,7,11,15}`, 2D packed-word result `{4,6,12,14}` (64-bit lane addition of the packed words), 8H `{3,7,…,31}`, 16B `1..16`, 2S `{4,6,20,22}`, scalar `addp d0,v1.2d` = `0x0000000600000004`.
- `shll/shll2 #8`: byte→halfword `0x00→0x0000`, `0x01→0x0100`, `0x80→0x8000`, …; `sqshrn/uqshrn/sqrshrn #8` saturation/rounding checked (`-32768→-128`, `32767→127`, `0x12345678→0xffff`, `0xffff→0xff`, `0x10000→0x0100`, rounding `300→1`).

## Regressions (all PASS)

| item | result |
|---|---|
| tests | 12/12 |
| P1 runner | PASS |
| P2 runner | PASS 259/19/419/316/26 B |
| mmu16k | 4 engines identical, 470 B sha `3e5b9b54…` |
| FP oracle | 176 lines / 5,387 B sha `3cac1e86…` |
| vec2 | 264 B sha `b14835f3…` |
| vec3 | 891 B sha `a35465be…` |
| vec4 | 3,663 B sha `af9a3cd7…` |
| vec5 | 363 B sha `286f409a…` |
| lse | 792 B sha `64dae1a8…` |
| distro (AAVMF, 60 s) | 78 B sha `b143e9d5…`, rc 124 |
| gates | provenance clean 667; check-links 57/416 baseline |

## 7G long run

Setup: `/data2/xlt-work/t172/run_7g_t172.py`, QEMU `1071a9f3…`, known-good varstore copy `/data2/xlt-work/t145/vars-t145-7g.fd` (`b5d61568…`), ESP `/data2/xlt-work/t133/esp`, payload `0xF0000000`, `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, timeout 1500 s, launched 15:44.

Four attempts were needed because the BDS `Pool.c(484)` flake documented by t169/t170 is frequent on this host:

| attempt | result |
|---|---|
| r1 (15:44) | rc 124 timeout, serial 21,566 B, stopped at 406 s on `ASSERT [DxeCore] .../Mem/Pool.c(484): Offset == MaxOffset` after ScsiBus.efi |
| r2 (16:05) | stopped at 18,720 B on the same `Pool.c(484)` assert after VirtioSerialDxe.efi |
| r3 (16:14) | stopped at 18,380 B on a different flake, `DxeMain.c(567): !(((INTN)(RETURN_STATUS)(Status)) < 0)` (`Driver ... was discovered but not loaded!!`), after 15 s of driver loads |
| **r4 (16:23)** | **PASS** |

r4 used the identical command, QEMU `1071a9f3…`, and a fresh copy of the known-good t145 varstore (`b5d61568…`) — the only difference from r1–r3 is the (nondeterministic) boot path. No code or input change made it pass, which confirms the flake is in the guest/engine boot behaviour, not in this snapshot's inputs.

r4 evidence:

- serial **26,628 B** sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8` (byte-identical to the TCG/xlt reference prefix), 246 lines;
- `== XNULOADER v3 ==` at byte 25,318; `jumping to f745d4a8` at byte 26,607, line 246, end of serial at **672.0 s** (timeline last point `672.028 26628`);
- QEMU exit **rc 70**, elapsed **1060.1 s**; `XLTHB t=1050.001 pc=000000004793966c insns=724865202 kind=p2`; `XLTPCDUMP t=1059.973 total=730286967 samples=0`;
- final stop: `xlt: unsupported P2 instruction d5087800 at fffffff007464cb8` — `0xd5087800` is `at s1e1r, x0` (kernel offset **+0x460CB8**, image base 0xFFFFFFF007004000), i.e. it passed the NEON `cnt v0.8b` site at +0x302384 and ran ~7 min 42 s of kernel before the next unsupported class (AT/PAR_EL1). No `pmap_startup`, Darwin banner or panic was reached.

This reproduces code2's t171 result exactly (same prefix bytes, same stop PC/class), so the NEON two-register misc batch and the F1 fix did not regress the boot path. Raw artifacts: `/data3/xlt-logs/t172/serial-t172-7g-r4.log`, `timeline-t172-7g-r4.tsv`, `err-t172-7g-r4.log`, `rc-t172-7g-r4.txt`, `vars-r4.fd`; the three failed attempts are kept alongside with the same tag pattern.

## Artifacts

`/data2/xlt-work/t172/`: `snapshot.txt`, `run_7g_t172.py`, `libxlt/`, `qemu/`, `sem/{unaligned.S,align2.S,link.ld}`, `out/{align,align2,twomisc,vec2,vec3,vec4,vec5,lse,mmu16k,fp,distro}/`.
`/data3/xlt-logs/t172/`: 7G serial/timeline/err/rc, build/test/parity/gate logs.

## Recommendations

1. Fix F2: add the natural-alignment check to the P2 exclusive group (`xlt/src/p2.cpp:2394-2440`) for `ldxr/ldaxr/ldxp/ldaxp/stxr/stlxr/stxp/stlxp`, mirroring `p2.cpp:2500`; then extend the `align2` cases 7/8 coverage and re-run.
2. Clarify F3 against the Arm ARM: decide whether a failed `stxr` (monitor not claimed) must still raise an alignment fault; if TCG's no-fault is the intended reference, move the JIT's alignment check after the monitor claim, otherwise leave the JIT strict and document the QEMU deviation.
3. Correct the t170 report's ELR transcription (`0x40080108` → `0x40080018`).
4. Boot flakiness remains: the 7G run stalls at 1,574 B under load and the BDS Pool.c(484) assert appears intermittently; keep the known-good varstore rule and retry when the host is idle.

## Addendum — attempt 2 re-check of F2/F3 (2026-12-11, code5)

The original verification stands (F1 fixed, twomisc batch and all regressions PASS, 7G long run
reproducing the 26,628 B `cf8a777b…` prefix and the `at s1e1r` stop). This addendum re-checks the
two remaining divergences it filed, on the current tree.

| case | probe | then | now |
|---|---|---|---|
| **F2** | case7 `ldxr x8,[unaligned]`, P2 | `case-nofault` | `xlt: FIRST-EXC cpu=0 ec=25 iss=21 elr=40080018 spsr=3c5 far=40081001 …` — same architectural fault as TCG |
| **F3** | case8 `stxr w2,w8,[unaligned]`, monitor unclaimed, JIT | host trap (over-strict) | `case-nofault` (rc 0), matching TCG and P2 |

For F2 the JIT path also host-traps with `ESR 0x96000021 addr=0x40081001 size=8`, i.e. all four
engines now agree on the exclusive alignment semantics: unaligned `ldxr` faults, an unclaimed
`stxr` does not.

Also re-run on the current tree: `make -C xlt test` → **43/43 test binaries PASS** (includes
`twomisc_engine_test`, `lsealign_engine_test`, `lse`, `vec2–5`, decode, exclusive, p2_idregs,
p2_irq).

So F2 and F3 are resolved; the report's remaining recommendations (boot-flake handling, no live
varstore copies) stay as process rules.
