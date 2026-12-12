# xlt P2.4 — unallocated HINT encodings are NOP (t187)

Worktree state: committed as `6d185ef` (`fix(xlt): treat unallocated HINT
encodings as NOP`), pushed `df66190..6d185ef`.
Baseline: `df66190` (DUP/INS batch); 7G stop at `hint #0x45` (0xd50328bf,
kernel +0x2CC208).

## Scope

The Darwin kernel's next decoder gap is the HINT space: `hint #0x45` at kernel
+0x2CC208. All HINT encodings (`0xd503201f | imm7 << 5`) are architectural
no-ops — they affect performance/serialization only — so the engine must execute
them as NOP instead of trapping:

- already handled and unchanged: `nop` (#0), `yield` (#1), `wfe` (#2),
  `wfi` (#3), `sev` (#4), `sevl` (#5);
- WFET/WFIT (v8.7 timeout variants, imm 6/7) keep the existing WFE path;
- everything else, including `bti`, `esb`, `psb`, `tsb`, `csdb`, `pac*` and
  unallocated values (#7..#0x7f = #7..#127), is now NOP.

`dsb`/`dmb`/`isb` are outside the HINT space and unchanged.

## Root cause

capstone 4.0.2 decodes every HINT word as `hint` (ARM64_INS_HINT, one IMM
operand) when detail mode is on, but `map_opcode()` had no case for that id, so
the instruction became `unsupported` and the JIT/P2 trapped. The allocated low
values arrive with their own ids (`nop`/`yield`/`wfe`/`wfi`/`sev`/`sevl`).
A raw-word fallback was also added to the capstone-failure path (mask
`0xfffff01f == 0xd503201f`) for encodings capstone may not decode at all
(e.g. some bti/PAC forms).

## Implementation

- `xlt/src/decode.cpp`: `map_opcode(ARM64_INS_HINT) -> Opcode::kNop`; raw-word
  HINT fallback in the `cs_disasm_iter` failure path. WFET/WFIT special cases
  (`0xd50320ff`/`0xd50320df`) stay before capstone.
- No engine changes: `kNop` already executes as a no-op on both lift and P2.

## Fixture and evidence

`xlt/tests/fixtures/p2/hints/{start.S,link.ld,build.sh,expected.txt}`:
a scan of the whole imm7 space 0x00-0x7f. For each value the fixture issues
`sev` (so WFE/WFET have the event register set) then `hint #imm` then increments
a counter; the final counter is printed. WFI (#3) is skipped in the runtime scan
because it blocks until an interrupt and the fixture has no interrupt source
(TCG hangs on it too); `decode_test` covers #3 and every other value.

Result: 127 hints executed, counter `0x7f` printed as `7f00000000000000`, and
TCG / JIT / P2 / `-M xlt` all produce the identical 17-byte output:

```
1a918de4dd46fa1c9e835b4e1f5744b617416cdb2ef43dbbc3c3b9c91eafe71e
```

ELF sha256 `cdad27555bae6dc079861573550612c76eed943fa4b5e713814cc45fe439e2cc`
(68,160 B); `xlt/tests/hints_engine_test` compares JIT and P2 with
`expected.txt`; `test_hint()` in `xlt/tests/decode_test.cpp` checks all 128
values (kNop for #7..#127, dedicated opcodes below, WFET/WFIT keep WFE) and
the explicit bti/esb/csdb words (1,411 checks total).

Binaries: xlt `d05f87e01cd79992c793bd184db619a2b7f53660e3ec9413cf78f9639fc46ad1`
(11,673,168 B); QEMU rebuilt in-tree with `xlt/qemu/build-xlt.sh`
`ebb2505abb188650c24a07c0e5f9ebc9ae6972d50079fa0715520ef32b19d21e`.

## Regression gates

- `make -C xlt test`: 19/19 test binaries pass (decode 1411, exclusive 36,
  p2_idregs 66, p2_irq 79, lse, lsealign, fpmin, twomisc, vec3, vec4, vec5,
  vecimm, vecmax, vecdup, hints, aliases, atpar, align2, vector smoke).
- P1 runner PASS; P2 runner PASS 259/19/419/316/26 B.
- mmu16k TCG and `-M xlt`: 470 B,
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
- AAVMF distro 60 s: 78 B,
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124).

## Kernel reach (7G, 2700 s)

Run 22:06:55 (QEMU `ebb2505a…`, fresh t145 varstore copy, 2700 s): booted without
any DXE flake; payload prefix 26,628 B, `jumping to f745d4a8` at 22:22:5x, Darwin
Kernel Version 22.5.0, `vm_page_bootstrap: 110393 free pages, 159943 wired pages`,
`VM bootstrap done: 90 maps, 163 entries and 499 holes left`, timeslicing
10000/2500 us, then stopped at 22:31:55 with:

```
xlt: unsupported P2 instruction e7ffdeff at fffffff0072cf140
0xe7ffdeff at kernel +0x2CB140  (an intentional invalid-instruction "trap"
marker Apple emits; llvm-mc rejects it as unallocated)
```

This boot took yet another path (499 holes) and stopped 0x10C8 bytes *before*
the hint site (+0x2CC208), so it does not itself execute `hint #0x45` either;
the hints fixture covers that. Serial 29,761 B sha256
`6504abe27b7a5795bd5b56e7fd63db58bf7e67af516f09f2d1feb22a2fe8aecf`; stderr 61 B
sha256 `5210deee02752aa725a67237cedfdd511a04f958ecd2dd3382d4f99627eacc50`.
Next class: the Apple `0xe7ffdeff` trap encoding (undefined instruction), which
is a deliberate kernel trap rather than a HINT/decoder issue.

## Known gaps

- The 7G ladder is path-dependent: three consecutive boots with identical
  binaries stopped at three different places (HINT #0x45, the `dup` site earlier,
  and now the `e7ffdeff` trap), so each batch is proven by its fixture first and
  only opportunistically by a boot.
- WFI (#3) is architecturally a sleep hint; the engine still parks for up to
  1 ms in P2 and the flat JIT treats it as a no-op. The fixture cannot execute
  it without an interrupt source, so only decode coverage is provided.
- PAC/BTI are executed as NOP (pointer authentication and branch-target
  enforcement are not modelled); this matches QEMU's behaviour on this target
  when the features are disabled.
