# xlt P2.4 — AT address translation and PAR_EL1 (t173)

Task t173 (attempt e58fb546-73f8-4720-a3c5-338a5a4fb989). Implements the A64 `AT` family
that the DEBUG EDK2 kernel reaches after the two-register-miscellaneous batch, with the
translation result reported through `PAR_EL1`. No commit was made; the work is in the
worktree on top of the t171 tree.

## Scope

The 7G ladder stop was `at s1e1r, x0` (word `0xd5087800`) at kernel VA
`0xfffffff007464cb8` (kernel +0x460CB8).

| group | instructions | state |
| --- | --- | --- |
| stage-1 EL1 | `at s1e1r`, `at s1e1w` | implemented |
| stage-1 EL0 | `at s1e0r`, `at s1e0w` | implemented |
| stage-1+2 EL1 | `at s12e1r`, `at s12e1w` | treated as S1E1* (no stage 2 modelled) |
| EL2 / stage-2-only | `at s1e2r/w`, `at s12e0r/w` | explicit trap |
| PAN variants | `at s1e1rp`, `at s1e1wp` | explicit trap (not decoded) |
| result register | `mrs/msr par_el1` | readable and writable |

`AT` never raises an exception for the guest: a fault is reported only as `PAR_EL1.F = 1`
with the FST field, and GPRs are unchanged.

## Encoding notes

All forms are SYS encodings with `CRn = 7`, `CRm = 8`; `op1`/`op2` choose the regime, `Rt`
bits 4:0 select the GPR holding the VA (reads) — for writes the VA is the same Rt.

| mnemonic | word | op1 | op2 | selector |
| --- | --- | --- | --- | --- |
| `at s1e1r, x0` | `0xd5087800` | 0 | 0 | 0 |
| `at s1e1w, x0` | `0xd5087820` | 0 | 1 | 1 |
| `at s1e0r, x0` | `0xd5087840` | 0 | 2 | 2 |
| `at s1e0w, x0` | `0xd5087860` | 0 | 3 | 3 |
| `at s1e2r, x0` | `0xd50c7800` | 4 | 0 | 4 |
| `at s1e2w, x0` | `0xd50c7820` | 4 | 1 | 5 |
| `at s12e1r, x0` | `0xd50c7880` | 4 | 4 | 6 |
| `at s12e1w, x0` | `0xd50c78a0` | 4 | 5 | 7 |
| `at s12e0r, x0` | `0xd50c78c0` | 4 | 6 | 8 |
| `at s12e0w, x0` | `0xd50c78e0` | 4 | 7 | 9 |
| `mrs x0, par_el1` | `0xd5387401` | | | sysreg `0xc3a0` |
| `msr par_el1, x0` | `0xd5187402` | | | sysreg `0xc3a0` |

Capstone 4.0.2 decodes `AT` as `ARM64_INS_AT`, but its SYS operand does not distinguish the
regime (`sys` is 0/1/6), so the selector is derived from the raw word.

## Implementation

- `xlt/src/xlt_insn.h`: new `Opcode::kAt`; `Insn::at_op` with selectors 0–9 as above.
- `xlt/src/decode.cpp`: `map_opcode` maps `ARM64_INS_AT`; the SYS operand branch accepts it;
  `at_selector(word)` validates `CRm == 8` and returns the regime; `S1E2*`/`S12E0*` are marked
  `unsupported` (no EL2 tables / stage-2 walker in this engine), unknown encodings stay traps.
- `xlt/src/p2.cpp`: `uint64_t par_el1` state; `MRS/MSR PAR_EL1` (0xc3a0) reads/writes it; the
  walker's `translate()` gained `WalkExtra { attrs, sh }` (MAIR byte selected by the descriptor
  `AttrIndx`, shareability bits) and an EL0 override; the `kAt` case performs the walk with the
  TLB bypassed, then writes:
  - success: `F = 0`, `PA[47:12]`, `NS = 1`, `SH` (forced to Outer Shareable for Device/Normal-NC),
    `ATTR = MAIR byte`;
  - fault: `F = 1`, `FST = DFSC` (translation 0x07, permission 0x0f at level 3, …).
- `xlt/src/lift.cpp` / `libxlt.cpp` / `jit.cpp`: the flat JIT has no guest exception model, so
  `kAt` traps on the host with `xlt: AT <name> at <pc> needs the P2 guest walker (the flat JIT
  has no exception model); run this code with the P2 engine` (exit 70) instead of silently
  inventing a translation. In the CLI the engine already switches to P2 when `SCTLR_EL1.M`
  is set, so normal guests use the P2 walker.

## PAR_EL1 bit notes

| field | bits |
| --- | --- |
| `F` (fault) | 0 |
| `FST` | 6:1 |
| `PTW` | 8 |
| `SH` | 8:7 |
| `NS` | 9 |
| `LPAE` (always 1) | 11 |
| `PA` | 47:12 |
| `ATTR` | 59:56 |

Observed TCG values confirm `SH` sits at 8:7 and `PTW` stays 0 for plain stage-1 faults
(QEMU sets `PTW` only for stage-2 walks). The earlier task-card wording "PTW = 1" applies to
S1PTW faults, not to first-stage translation faults; the engine follows TCG.

## Fixture and evidence

`xlt/tests/fixtures/p2/atpar/` (start.S, link.ld, build.sh, atpar.c, expected.txt): 4 KiB
granule, T0SZ 25, TTBR0 identity blocks, alias `0x80080000` page mapping `0x40200000` read-only
and `0x80081000` EL0 RW page, `0x90000000` invalid at L3. 15 lines:

```
par-reset par=0x0000000000000000
s1e1r-code par=0xff00000040080b80
s1e1r-rw par=0xff00000040200b80
s1e1w-rw par=0xff00000040200b80
s1e1r-ro-page par=0xff00000040200b80
s1e1w-ro-page par=0x000000000000081f
s1e0r-user-page par=0xff00000040300b80
s1e0r-ro-page par=0x000000000000081f
s1e1r-device par=0x0000000009000b00
s1e1r-unmapped par=0x000000000000080f
consecutive-a par=0xff00000040200b80
consecutive-b par=0xff00000040080b80
consecutive-a2 par=0xff00000040200b80
s1e1r-gpr par=0xff00000040200b80
par-write par=0x0000123456789abc
```

Each line also prints the GPR used (`reg=0x…`) to prove `AT` leaves it unchanged. TCG,
xlt P2 and `-M xlt` produce byte-identical output; `xlt/tests/atpar_engine_test` enforces it.

| artifact | sha256 |
| --- | --- |
| TCG reference (expected.txt, 832 B) | `5fe2f402afad1e5e52abde0f52a7b5c45e663b24ec2b8428dfd33d4b177b3898` |
| atpar.elf (sha printed by build) | `fa3485f0292a454f7420dba0ab5a3b5a5e63f5278c3696fc6021cae2f7c4893b` |
| xlt binary | `c2b59837b102f63905d99bed5da93f12486c422657715c4a87bfe21049b4a805` |
| QEMU `-M xlt` binary | `22bfcf8afdf67003839a72c67a937a97725661e3df5de33c0aab614895f690e3` |

## Regression gates

- `make -C xlt test`: 13 test binaries pass (decode_test 929 checks; exclusive 36; p2_idregs 66;
  p2_irq 79; lse; lsealign; fpmin; twomisc; vec3; vec4; vec5; atpar; vector smoke).
- P1 runner: PASS.
- P2 runner: PASS, 259/19/419/316/26 bytes.
- mmu16k: TCG, JIT/P2 and `-M xlt` all `3e5b9b54…` (470 bytes).
- AAVMF distro 60 s: 78-byte banner `b143e9d5…` (rc 124 from timeout), unchanged.

## 7G run

Command as in the previous reports (`-M xlt -accel xlt`, 7G, 1500 s, payload loader at
`0xF0000000`, ESP `fat:rw:/data2/xlt-work/t133/esp`), varstore default copy
`/data2/xlt-work/t173/vars-7g.fd` from known-good `/data2/xlt-work/t145/vars-t145-7g.fd`
(sha256 `b5d61568…`), serial `/data3/xlt-logs/t173/serial-7g.log`.

The boot is nondeterministic (known since t167/t169). Five of six runs failed in the
previously documented flaky ways before reaching the kernel:

| run | varstore | symptom |
| --- | --- | --- |
| a | `vars-7g.fd` | `ASSERT [DxeCore] …/Mem/Pool.c(484): Offset == MaxOffset` at 24,573 B |
| b | `vars-7g-b.fd` | same Pool.c assert at 19,721 B |
| e | `vars-7g-e.fd` (AT trace build) | wild PC, `xlt: unsupported P2 instruction 00000000 at 10af` |
| g | `vars-7g-g.fd` (final build) | same Pool.c assert at 25,061 B |
| h | `vars-7g-h.fd` (final build) | same Pool.c assert at 17,504 B |

None of the failures involves `AT`: the traced run (e) logged `ATEXEC` count 0 before its
wild jump, and all the asserts happen during DXE driver load, before the kernel is entered.
The AT work is therefore not the cause of the flaky failures.

All five failures show the previously documented flaky modes (four Pool.c asserts at
different driver-load points, one wild jump), i.e. the boot is timing/environment sensitive.
Runs g and h used the final trace-free `22bfcf8a…` binary; the successful run f used the same
engine with the dormant `XLT_AT_TRACE` print (it only writes when the environment variable is
set), so the engine behaviour is identical.

Run f (same engine plus the dormant `XLT_AT_TRACE` print, varstore `vars-7g-f.fd` copy) booted:
the 26,628-byte payload serial prefix is byte-identical to the t169/t171 baseline
(`cf8a777b…`), `jumping to f745d4a8` appears, the kernel prints
`Darwin Kernel Version 22.5.0 …` and the kmem/vm_compressor lines (serial 28,594 B, sha256
`bcfc9bc8c51e0d01afc5e45efd9a978f6cf12d3efa57ab18c9795f7e437e7ab0`), and after ~12 min the
kernel stops at `mneg x11, x1, x3` (word `0x9b03fc2b`, capstone alias `MNEG`, encoded as
`msub x11, x1, x3, xzr`) at kernel VA `0xfffffff00739f328` (kernel +0x39B328). The AT site at
kernel +0x460CB8 no longer traps (it either executes correctly or is not on this path; the
kernel reached user-visible boot output either way). New class for the next batch:
`mneg`/`madd` XZR aliases (`ARM64_INS_MNEG` is not mapped; capstone drops the XZR operand).

## Known gaps / next

- `at s1e2*`, `at s12e0*`, `at s1e1rp`, `at s1e1wp` are explicit traps (no EL2/stage-2
  model, no PAN-RWV decode).
- `S12E1*` is treated as `S1E1*` because `HCR_EL2.VM == 0` in this engine.
- The JIT host-trap is a diagnostic, not guest-visible behaviour: the JIT must not be used as
  a parity reference for `AT` faults.
- `PAR_EL1` software writes are accepted and returned by `MRS`; no other PAR fields are
  synthesized.
