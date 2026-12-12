# t188 — `0xe7ffdeff` at kernel +0x2CB140: guest-legal debugger trap, P2 undefined-instruction delivery

Task: t188 (attempt `822f0baf-a358-498a-a8e4-cf9002792bb3`), deps t187.
Base: `6d185ef1aacdb6e6e2245c66282f4b80f4aa93b6`. No commit for this batch.

## Answer

The word **is executed by the guest on purpose**: it sits at `_DebuggerTrapWithState + 0x84`
(kernel VA `0xfffffff0072cf140`) and is Apple's "enter the debugger/panic" trap. It is not a
runaway PC and not data interpreted as code. With TCG the instruction raises an architectural
Undefined Instruction exception (EC 0x00) and the kernel's own handler runs; therefore P2 must
deliver EC 0x00 to `VBAR_EL1 + 0x200`, not exit the host. That is now implemented and verified.

## Evidence

- Mach-O `payload.bin` (XNUP wrapper, header at file 0x20): `__TEXT_EXEC` vm `0xfffffff00728c000`,
  file 0x288000; kernel offset k ↔ file `0x20 + 0x288000 + (k − 0x28C000)`.
- `LC_SYMTAB` symbol lookup: closest symbol at or below `0xfffffff0072cf140` is
  `_DebuggerTrapWithState` = `0xfffffff0072cf0bc`, delta **0x84**. Following symbols:
  `_debug_is_current_cpu_in_panic_state`, `_Debugger`, `_DebuggerWithContext`,
  `_check_and_handle_nested_panic`, `_handle_debugger_trap`.
- Disassembly around the trap: prologue saves x19–x28; loads a per-CPU debugger block from
  `adrp 0x7b60000; ldr x27,[x27,#0x18]`; stores x25/x24, x23/x22, x21, w20 and finally
  `str x19,[x8]`; then `.word 0xe7ffdeff`. That is the "save state, then trap into debugger" shape.
- `0xe7ffdeff` occurs exactly once in the whole `__TEXT_EXEC` segment (and its sibling `0xe7ffdefe`
  once, after a `ret`, before `ret`): deliberate sentinels, not stray data.
- TCG oracle (fixture below): all three undefined words deliver
  `ESR = 0x02000000` (EC 0x00, IL 1, ISS 0), `ELR = faulting PC`, `SPSR = 0x600003c5`, no FAR;
  a handler that adds 4 to ELR and `eret`s resumes exactly like a normal exception.
- Consequence: the earlier 7G stop `xlt: unsupported P2 instruction e7ffdeff` was an engine
  limitation (P2 host-exited where the architecture requires an exception). Whether the kernel
  reaching `DebuggerTrapWithState` is itself a symptom of an earlier divergence is a separate
  question; this task only fixes the delivery semantics.

## Engine changes

- `xlt/src/xlt_insn.h`: `bool undefined_encoding = false` on `Insn` — true only for encodings that
  are architecturally undefined (not "valid but unimplemented").
- `xlt/src/decode.cpp`: when capstone cannot decode a word,
  `out.undefined_encoding = lse_class != 0x38000000u && lse_class != 0x08000000u`
  (`lse_class = word & 0x3f000000u`). This keeps reserved LSE space (CASP/LDAPR) as
  host-traps and classifies every other non-decodable word as an undefined instruction.
- `xlt/src/p2.cpp`: the unsupported branch now checks `insn.undefined_encoding`; if set,
  `take_exception(0x00, 0, cur_pc, 0, false)` — ESR EC 0x00 with IL=1, ELR = faulting
  instruction, SPSR/DAIF saved, PC = `VBAR_EL1 + 0x200` (current EL, SPx) — then continues.
  Otherwise the previous `xlt: unsupported P2 instruction …` host exit is unchanged.
- The flat JIT has no guest exception model (`xlt run`, and therefore `-M xlt`, which runs the
  JIT): it keeps the host trap `xlt: unsupported instruction at 0x…` and exit 71. `-M xlt` is
  **not** a reference for undefined-instruction semantics; P2 is.

## Fixture

`xlt/tests/fixtures/p2/undef/` — EL1 program, VBAR_EL1 vector table (current-EL SPx slot at
+0x200), three undefined words: `0xe7ffdeff`, `udf #0x1234`, `0xdeadbeef`. The handler prints
`undef esr=… elr=… spsr=…`, advances ELR by 4, `eret`s, then the program prints `after-undef`
and exits through semihosting. TCG: `-M virt,virtualization=off,gic-version=3 -cpu cortex-a76
-semihosting`; P2: `XLT_P2_AFTER_PC=0x40080000 xlt run`.

TCG and P2 are byte-identical (8 lines):
```
el=0000000000000001
before-undef
undef esr=0000000002000000 elr=0000000040080030 spsr=00000000600003c5
undef esr=0000000002000000 elr=0000000040080034 spsr=00000000600003c5
undef esr=0000000002000000 elr=0000000040080038 spsr=00000000600003c5
after-undef
```
(expected.txt 255 B, sha256 `f4cc7b68a5243972684940a9f6fb893a737a1cd25ec97680a68c170cfd5637b1`;
ELF sha256 `9d1c80530b85e5ba03730c7a58381e6efa0b092306699cf84e2e1710e073d81d`.)

`xlt/tests/undef_engine_test` asserts P2 == expected.txt and asserts the JIT host trap on
`0x40080030` (so a future JIT exception model cannot silently change behaviour).
`test_undefined_encoding()` in `decode_test.cpp` covers the classification: UDF/sentinel/unallocated
→ undefined; CASP (`casp` is valid) → host trap, not undefined; PRFM literal → already a NOP;
ordinary instructions → neither.

## Verification

| check | result |
|---|---|
| `make -C xlt test` | 20/20 PASS, decode_test 1,422 checks |
| P1 runner | PASS |
| P2 runner | PASS, 259/19/419/316/26 B |
| mmu16k (TCG and `-M xlt`) | 470 B `3e5b9b54…` |
| AAVMF distro 60 s | 78 B `b143e9d5…` (rc 124 = timeout, expected) |
| undef fixture | TCG == P2, 8 lines |
| `-M xlt` on undef | exit 71 `xlt: unsupported instruction at 0x0000000040080030` (JIT, documented) |

Binaries: `xlt/build/xlt` sha256 `474e0167da6541e495a006c94ae7a176259ddc36c239d4f83906d38fd64e663f`
(11,674,096 B); QEMU `8ad2a5d88945de59f34e0db3cdc7b2a571d8bd8c49944011281f5666d4841984`.

## 7G rerun (2700 s)

QEMU `8ad2a5d8…` (t188 build), fresh copy of the t145 varstore (`b5d61568…`),
serial `/data3/xlt-logs/t188/serial-7g.log`, stderr empty (0 B). Launched 22:54:22,
`jumping to f745d4a8` at ~23:10 (host was loaded), Darwin 22.5.0 banner, pmap and
`vm_page_bootstrap: 110393 free pages, 159943 wired pages`, `VM bootstrap done: 90 maps,
163 entries and 500 holes left`, then the kernel **handled the undefined instruction and
reached its own panic path**:

```
panic(cpu 0 caller 0xfffffff007467418): context switch with PAN disabled @pcb.c:172
Debugger message: panic
...
** Stackshot Succeeded ** Bytes Traced 1371 (Uncompressed 2240) **
== END OF LOG ==
```

Backtrace (symbolised from `LC_SYMTAB`): `_panic_trap_to_debugger+0x2dc` →
`_DebuggerTrapWithState+0x48` (the `0xe7ffdeff` site) → `_fleh_synchronous+0x28` →
`_sleh_synchronous+0x24c` → `_handle_uncategorized+0x170` → `_handle_debugger_trap+0x430`
→ `_kdp_trap+0x20` → `_machine_switch_context+0xb8` where `pcb.c:172`
`if (__builtin_arm_rsr("pan") == 0) panic(...)` fired.

So the delivery is end-to-end correct: P2 raised EC 0x00, the kernel's synchronous-exception
machinery ran, `handle_debugger_trap` recognised the debugger trap, and the kernel produced a
panic + stackshot instead of the host exiting. Serial 41,850 B, sha256
`47611a0fe263938ea0bcb5ab77d3d234108c2233e861fa10b0be80343c49cdfd`; serial mtime ~23:24
(the panic log; the QEMU process then waited for the debugger until the 2700 s timeout).

The panic itself is a `PAN` modelling gap, not an undefined-instruction delivery bug.
XNU `machine_switch_context` checks `__builtin_arm_rsr("pan") == 0` (`pcb.c:172`), and PAN is
a PSTATE field read as bit 22 (`PSTATE_PAN = 1<<22`, QEMU `target/arm/helper.c:4576/4586`).
A corrected probe (`msr pan,#1; mrs x2,pan; ubfx x2,x2,#22,#1`, EL1) gives:
TCG → `1`, xlt P2 → `0`. Root cause: P2's sysreg 0xc213 read returns the raw boolean
`pan` (0/1) instead of the PSTATE encoding (bit 22), so the kernel's check sees zero.
Additionally P2 does not yet set PAN on exception entry (architecturally PAN is set to 1 when
taking an exception to EL1 with `SCTLR_EL1.SPAN == 0`), which is what the kernel expects when
it enters the debugger trap handler. Both belong to a follow-up PAN task; the carrier/
`DebuggerTrapWithState` handling in this task is complete and correct.
