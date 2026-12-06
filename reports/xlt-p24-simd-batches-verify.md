# P2.4 verification: SIMD batches 1-3 (vec2/vec3/vec4) on a frozen worktree snapshot

**Verdict: PASS** for the SIMD batches present in the worktree on
2026-12-06 11:49:01 +08:00. All four byte-level vector fixtures (vec2, vec3,
vec4, mmu16k) and an independent semantics probe produce **byte-identical
output on TCG, the JIT (`xlt run`), `-M xlt -accel xlt` QEMU, and the P2
interpreter** (`XLT_P2_AFTER_PC=0x40080000`); the P1/P2 parity, distro, FP and
`make test` regressions are unchanged.

One process caveat up front: the batches are **not committed** (t164 is the
commit task), so `git archive HEAD` cannot contain them. This verification
therefore uses a frozen `rsync` snapshot of the worktree and records its
identity below; the tree did not change while the verification ran.

## Snapshot identity

| item | value |
| --- | --- |
| snapshot | `/data2/xlt-work/t163v2/verify` (706 files) |
| snapshot_at | 2026-12-06T11:49:01+08:00 |
| HEAD | `8aaefe867ce48e11012b7b54583543a3bc70a5bb` (docs commit; batches uncommitted) |
| worktree status | 58 entries (t158/t159 WIP + docs/report untracked) |
| `git diff` sha256 | `e0a051d9747119c0f7c685a8720297c6da534649bb2604b38739e219d4f1e278` |
| `xlt/src/vec.cpp` | `f49fc2d638f3de2e4c0a47ad8add7dea0961448fd5b2f8883d087fe9deb061ae` |
| `xlt/src/vec.h` | `7decb7936e23fb4239aa95ef5f4597168408dff3547185432e906f9b5da6ce24` |
| `xlt/src/decode.cpp` | `0ec00cd55990862b604744123900654eecf1a25efbe0cdb81e5e155ca121b204` |
| `xlt/src/lift.cpp` | `e8ac98dc4f95505f745bc3483ff6d3410fa002b9c8a7976fb20d2b9a4fcbc6b1` |
| `xlt/src/p2.cpp` | `35327cf3fbd0c3ea53154342bca99f41cfc26867cc2e963b5990c3d7a79840fe` |
| `xlt/src/jit.cpp` | `7c3bd1a73732a2f370ddf640e11c7c6db52355c8bc3b5ed28b62d23285f9a816` |
| `xlt/src/xlt_insn.h` | `2858d90a8d8de1627586af23e34d558371009de79ada378f2b20464022e5e74a` |
| fixture `vec4/start.S` | `a3481d90d076ab74f43d8b52787bd9ca72cc12a422c93842d2e56fe28cc1cdc0` |
| fixture `vec3/start.S` | `736e831861ad489f99fec9aa31ce2d51fb07757d4e2bfa03c4749788cc8108cf` |
| fixture `vec2/start.S` | `ccbd9bfd966e5612b52299233520dd1e7a92f7175c968876a2816fac7cd7e90d` |

## Build

- `make -C xlt clean && make -C xlt -j16`: rc 0, wall 17.41 s.
- `xlt/build/xlt`: 11,407,176 B, sha256
  `e9da8c05e3bd615fb7006b5c87e334c7ab4ff453e156326accf7a0e019d7db7e`.
  (code2 reported `609bea03…`; binary hashes are not comparable across build
  directories because absolute paths land in the binary, and the source snapshot
  hashes above are the identity anchor.)
- Warnings: 164 total; 159 from `/usr/lib/llvm-18` headers, **5 from xlt
  sources**, all `-Wsign-compare` (`xlt/src/p2.cpp:2617,2626,2641`;
  `xlt/src/lift.cpp:1652,1677`). Non-blocking, but they are new relative to the
  clean-LLVM-only builds and should be cleaned before the t164 commit if cheap.
- `make -C xlt test`: 7/7 pass — decode **816**, exclusive 36, p2_idregs 66,
  p2_irq 79, `vec3_engine_test`, `vec4_engine_test`, `vec_engine_test`.
- QEMU: patched 8.2.2 tree relinked against a libxlt.a rebuilt from the snapshot,
  binary 113,020,808 B sha256
  `c902bf9f32295d43f4f36b1d0c0ddd13ca6e1ac40fa21b5b940194ec28c0b897`
  (`-M help` shows `xlt  xlt AArch64-to-x86-64 translator (P2.4)`; `-accel help`
  lists `xlt`). libxlt.a sha256
  `ecd6ed575e072fc09eaedfe23abdf810c404aaee353c091819c0b2694f6521f7`.
  In-tree `build-xlt.sh` from-scratch configure still cannot fetch the dtc
  subproject on this host (network); the relink workaround is the same
  environmental path used in t155/t156 and is not a commit defect.

## Three-engine vector matrix

Engine commands:
- TCG: `qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg -m 256M -kernel <elf> -semihosting-config enable=on,target=native` (semihosting text on stderr; UART fixtures with `-serial file:`).
- JIT: `xlt run <elf>` (stdout).
- QEMU xlt: `qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 256M -kernel <elf> -serial file:<out>` — **`-serial file:` is required for SYS_WRITE0**.
- P2 (extra engine): `XLT_P2_AFTER_PC=0x40080000 xlt run <elf>`.

| fixture | ELF sha256 | lines / bytes | TCG | JIT | QEMU `-M xlt` | P2 | result |
| --- | --- | --- | --- | --- | --- | --- | --- |
| vec2 (t154) | `27ea4fe40e7adaf3…` | 8 / 264 | `b14835f3…` | `b14835f3…` | `b14835f3…` | `b14835f3…` | identical |
| vec3 (t158) | `e2f654ae941bd2e1…` | 27 / 891 | `a35465be…` | `a35465be…` | `a35465be…` | `a35465be…` | identical |
| vec4 (t159) | `aca9041a8dd93eb2…` | 111 / 3,663 | `af9a3cd7…` | `af9a3cd7…` | `af9a3cd7…` | `af9a3cd7…` | identical |
| mmu16k | `67c4cbec6e0bd8e0…` | 8 / 470 | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` | `3e5b9b54…` | identical |

Full sha256 values: vec2 `b14835f31f2ff0cfad7a27a536fa1780dc735f24d2253d3e27e4c60cca87c5e4`;
vec3 `a35465be11028e75bb37913cd3fe657007ffdaf328c8517799c63d7e0ef079cc`;
vec4 `af9a3cd79608665611812a4ad618a920ffff63c8edbbc763f1c4800a46b6ccb9`;
mmu16k `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
This reproduces code2's vec4 hash `af9a3cd7…` and ELF `aca9041a…` exactly. The
JIT `xlt_vec_zip` SIGSEGV seen in the earlier 11:20 snapshot is **not present**
in this snapshot: JIT output is now byte-identical.

## Independent semantics probe (not just length)

`/data2/xlt-work/t163v2/sem/semantics.S` (ELF sha256
`0ba8842ff88d608f9d0e0126b61018885e7143b9c2e7ac12a7b7104c9b898aff`) computes
each value from scratch and prints raw words; a Python checker compared the
output against instruction-level expectations (63/63 checks pass). All four
engines produced byte-identical output: 77 lines, sha256
`a04f857f1d341b18d26219d19ca81e3bc951edb08ab80e2ec0a07b6726bf2e91`.

| check | expected (architectural) | observed |
| --- | --- | --- |
| `umull x24,w19,w27` (0x1234×0x5678) | 0x06260060 | 0x06260060 |
| `smull x24,w19(-2),w27(3)` | 0xFFFFFFFFFFFFFFFA | 0xFFFFFFFFFFFFFFFA |
| `sshll v0.8h,v1.8b,#0` (0x81) | sign-extend 0xFF81 ×8 | 0xFF81FF81 words |
| `sshll v0.8h,v1.8b,#7` | 0xC080 (sign) ×8 | 0xC080C080 words |
| `ushll v0.8h,v1.8b,#0` | 0x0081 ×8 | 0x00810081 words |
| `ushll v0.8h,v1.8b,#7` | 0x4080 ×8 | 0x40804080 words |
| `xtn v0.8b,v1.8h` (0x01FF) | 0xFF | 0xFF (low 64 bits) |
| `sqxtn` of 0x0180 | saturate to 0x7F | 0x7F |
| `sqxtn` of 0xFE80 (-384) | saturate to 0x80 | 0x80 |
| `sqxtun` of 0x0180 | 0xFF | 0xFF |
| `sqxtun` of 0xFF80 (-128) | 0x00 | 0x00 |
| `tbl` idx 0 / 15 / 16 / 255, table 0x10..0x1F | 0x10 / 0x1f / 0 / 0 | 0x10 / 0x1f / 0 / 0 |
| `ld1` byte order of 0..15 | 03020100 07060504 0b0a0908 0f0e0d0c | same |
| `ld1 {v0.16b},[x],#16` writeback | x += 16 | x += 0x10 |
| `ld2` interleave (0..31) | v0 evens 06040200…, v1 odds 07050301… | same |
| `ld4` interleave (0..63) | v0 0,4,8,12 / v1 1,5,9,13 / v2 2,6,10,14 / v3 3,7,11,15 | same |

Narrowing instructions write only 64 bits; the destination's upper 64 bits are
preserved (all engines agree). The scalar long-multiply forms take the scalar
path, not the vector path — this also matches the t158 UMULL regression fix.

## Regressions

| gate | result |
| --- | --- |
| P2 parity (TCG vs snapshot QEMU) | PASS — 259 / 19 / 419 / 316 / 26 B |
| P1 parity (snapshot QEMU) | PASS — 3 images twice + 4 failure paths |
| distro AAVMF 60 s | unchanged, 78 B sha `b143e9d5…` (rc 124) |
| FP oracle (`fp_oracle.elf`) | 176 lines / 5,387 B sha `3cac1e86…` |
| mmu16k | sha `3e5b9b54…` (470 B) on all engines |
| `make -C xlt test` | 7/7 (decode 816) |
| provenance-check | clean (652 tracked) |
| check-links | 57 pre-existing problems over 416 refs (main baseline) |

## Findings / recommendations

1. **PASS** for vec2/vec3/vec4 and the independent semantics probe; no
   byte-level or value-level divergence on TCG/JIT/QEMU-xlt/P2.
2. The batches are still uncommitted. t164 should commit them; after the
   commit, re-run this matrix from `git archive <t164>` to confirm the archive
   (not only the worktree) is identical — the worktree snapshot here is a
   faithful anchor (tracked-diff sha recorded).
3. Five `-Wsign-compare` warnings from `xlt/src/p2.cpp:2617,2626,2641` and
   `xlt/src/lift.cpp:1652,1677` are new in the batch; fix before commit if
   cheap, otherwise document them (they do not affect behaviour here).
4. `-M xlt` semihosting requires `-serial file:`; document this in fixture
   READMEs to avoid "empty output" confusion.
5. The earlier 11:20-snapshot vec4 JIT crash (`xlt_vec_zip` ABI, then
   P2 permute diffs) is fixed in the 11:49 tree; this snapshot's evidence
   supersedes that preliminary report.

## Artifacts

- `/data2/xlt-work/t163v2/snapshot.txt` — snapshot identity and source hashes.
- `/data2/xlt-work/t163v2/fix/{vec2,vec3,vec4,mmu16k}.elf`, `/data2/xlt-work/t163v2/sem/semantics.elf`.
- `/data2/xlt-work/t163v2/out/<fixture>/{tcg.txt,jit.txt,p2.txt,qx.txt,*.rc}`.
- `/data3/xlt-logs/t163/` — build/test/QEMU logs, `p1-parity.log`,
  `p2-parity.log`, `distro.serial`, `fp-oracle.out`, `semantics` outputs.
