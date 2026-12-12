# P2.4 CASP pair atomics

## Scope

The 7G ladder stopped at kernel `+0x2FA918` on `casp x0, x1, x0, x1, [x8]`
(word `0x48207d00`).  This batch implements the ARMv8.1 128-bit pair
compare-and-swap family on both execution engines:

| Instruction | Encoding class | Notes |
| --- | --- | --- |
| `casp`  `Cs,Ct,Cn,Cm,[Xn]` | 001000, bit23=0, size=0 | 32-bit pair, 8-byte aligned |
| `casp x..` | same, size=1 | 64-bit pair, 16-byte aligned |
| `caspa` / `caspl` / `caspal` | A=bit22 / L=bit15 / both | acquire/release ordering |

Semantics: load the memory pair (low 64/32 bits = first register of each pair),
compare with `Cs:Ct`; if equal, store `Cn:Cm`; the old value is written back to
`Cs:Ct` in every case.  The store pair registers are unchanged.  The instruction
is single-instruction atomic and does not consult the ExclusiveMonitor; a
successful store invalidates any local exclusive reservation covering the
address range (same rule as the existing `cas` path).

## Encoding findings

- Capstone 4.0.2 (the library the engine links, /usr/lib) does **not** decode
  the CASP class at all; only the newer Python bindings do.  The decoder
  therefore parses the word directly in `decode_lse()`.
- Layout: `0 sz 001000 0 A 1 Rs 1 L 11111 Rn Rt`.
  bit30 selects the pair element size (0 = 32-bit, 1 = 64-bit); Rs (bits 20-16)
  starts the compare pair; Rt (bits 4-0) starts the store pair; Rn (bits 9-5)
  is the base.
- Architectural constraints: both pair starts are even and the two halves are
  consecutive.  QEMU's `trans_CASP` rejects odd pairs, so the engine marks them
  `unsupported + undefined_encoding` (P2 delivers EC 0x00; the JIT host-traps).
- Alignment is 2 * element size (8 bytes for the 32-bit pair, 16 for the 64-bit
  pair).  ARM ARM and QEMU `check_atomic_align()` agree.
- Reference-model quirk: TCG reports the CASP alignment abort with `WnR=0`
  (ESR `0x96000021`) because the compare read happens first; the P2 path passes
  `write=false` for CASP to match byte-for-byte.

## Implementation

| File | Change |
| --- | --- |
| `xlt/src/xlt_insn.h` | `Opcode::kLseCasP` |
| `xlt/src/decode.cpp` | raw-word CASP branch in `decode_lse()`, opcode names `casp`/`caspa`/`caspl`/`caspal` |
| `xlt/src/lift.cpp` | `kLseCasP`: 2*size align check (host trap), optional fences, two halves loaded/compared, conditional two-half store, old pair written back |
| `xlt/src/p2.cpp` | `kLseCasP`: `alignment_fault(addr, 2*size, false)`, two `read_data`/`write_data` halves, monitor invalidation on success, fences |
| `xlt/src/jit.cpp` | no new helper symbols (the case is emitted inline) |

The JIT's flat path has no guest exception model, so an unaligned CASP exits 70
with `xlt: alignment fault (exclusive or atomic access, ESR 0x96000021) at …`;
P2 delivers the architectural data abort.  This is the same documented split as
the exclusive-alignment (t175) and LSE (F1) work.

## Fixtures and evidence

`xlt/tests/fixtures/p2/casp/`

- `casp.elf` — 25 lines: 64-bit equal/unequal/boundary (0x7f/0x80), 32-bit
  equal/unequal/boundary, A/L/AL variants, `Rs==Rn` overlap equal/unequal, and
  a 16-byte pair at the last bytes of a 4 KiB page.
- `casp-align.elf` — 15 lines: unaligned 64-bit pair (+8), unaligned 32-bit
  pair (+4), unaligned page-tail pair (page_end-8), then a valid aligned CASP
  to prove the handler resumes correctly.  The EL1 sync handler prints
  ESR/FAR/ELR and advances ELR by 4.
- `helpers.S` — fixed even-register wrappers (`casp64`, `casp32`, `casa64`,
  `caspl64`, `caspal64`, `casp64_overlap`) so the C fixtures never depend on
  inline-asm pair allocation.
- `expected.txt` (25 lines, 1,287 B) is the TCG capture and is reproduced
  byte-for-byte by the JIT, P2 and `-M xlt`.
- `expected-align.txt` (15 lines) is the TCG capture; P2 matches it exactly and
  the JIT is asserted to host-trap.

Hashes:

| Artifact | SHA-256 |
| --- | --- |
| `casp.elf` | `1a35a27e713be3e3b11db97dd9a75a07bfdfaf45dbc3ae2bb0cc143ad8bd0c80` |
| `casp-align.elf` | `341ee42c8c5087104615df069c0facb620c25243ff49e1cb659fdb9c3e3a3531` |
| aligned output / `expected.txt` | `200b6404ee6ef957bb3ca73a0218bf0432fc1cdbd9b4781885187f4adec48dfc` |
| `expected-align.txt` | `6b7104dbc730c0c24a7b044c4c1dd7cd11952398a762ec2e6928d3f18c5c8b3f` |
| `xlt` binary | `c02bcffbf3a1b37d5dd6f1f553fde905ea7c0e004d88014875c4d3264333501a` (11,682,168 B) |
| QEMU binary | `e43a8a8c92904bf1355ff9f5fb7bce5e2cd8a44c140b0f8ab511c3f2882e0bda` |

## Regression gates

- `make -C xlt test`: 22/22 binaries pass (decode_test 1,450 checks,
  `casp_engine_test` new).
- P1 runner: PASS (parity, determinism, failure behaviour).
- P2 runner: PASS — 259 / 19 / 419 / 316 / 26 bytes.
- mmu16k: TCG and `-M xlt` both `3e5b9b54…` (470 B).
- AAVMF distro 60 s: 78 B `b143e9d5…`, rc 124 from the timeout.

## 7G ladder

2700 s run (QEMU `e43a8a8c…`, fresh copy of the t145 varstore
`b5d61568…`, serial `/data3/xlt-logs/t192/serial-7g.log`):

- payload prefix 26,628 B identical to the baseline
  `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`;
- `jumping to f745d4a8` at 02:29:53; Darwin 22.5.0 banner 02:37;
- the kernel executed the CASP site at `+0x2FA918` without trapping and went
  on to MAC framework / ktriage initialisation, i.e. well past the CASP rung;
- new stop 02:46:36: panic `Unexpected fault in kernel static region`
  (caller `0xfffffff007af7224` = kernel `+0xAF3224`) at
  `pc 0xfffffff0078582fc` = kernel `+0x8542FC`, instruction
  `str x1, [x10]`; serial 52,291 B, sha256
  `b132e3eb78f41dc750c1bb087d24abec39a97571209f874970609745f5a8e899`
  (contains `Debugger message: panic` and the stackshot).

So CASP is passed; the next class is whatever produced the bad static-region
store at `+0x8542FC` (a data-abort/pointer issue rather than a missing
instruction).  That diagnosis belongs to the next task.
