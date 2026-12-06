# xlt P2.4 kernel ISA coverage audit

Date: 2026-12-06. Scope: static audit only; no engine changes, no commit.

## 1. Kernel image selected

Payload: `/home/lshan/xlt/p2-fixtures/boot/esp/EFI/hakios/payload.bin`
(25,601,640 bytes, sha256 `8e918e04dc9bf0e719915ae367d5b4fecee0d82dbbc6714bebdbb4a3dc555ff9`). It starts with the
XNUP header:

- magic `XNUP`, size `0x0186a660` (25,600,608), name `kernel`
- a 64-bit Mach-O image starts at file offset `0x20`
- Mach-O `MH_MAGIC_64`, `CPU_TYPE_ARM64`, `MH_EXECUTE`, 25 load commands

The audited code is the Mach-O **`__TEXT_EXEC,__text`** section:

- VA `0xfffffff00728c000`, file offset `0x288000`, size `0x86f76c`
- **2,212,228** disassembled instructions (`llvm-objdump-18 --macho -d -j __text`)
- auxiliary text sections `__hib_text` (0xf10) and a second zero/1,164-byte
  `__text` are not in this count; they add roughly 2,100 instructions.

The P2.4 kernel entry given by the loader is `__start = 0xfffffff00745d4a8`.
The vector stop is kernel offset `0x4615e4` from `__TEXT` base
`0xfffffff007004000`, VA `0xfffffff0074655e4` (entry-relative `+0x813c`). A
128 KiB window around entry and 256 KiB around the stop were marked as the
"possible early path" for ranking; this is a coarse proximity heuristic, not a
call-graph proof. The static payload bytes at this exact VA are zero-filled,
not the live `orr` word, so the kernel image executed by xlt at that point is
transformed/patched by the loader; the static scan is representative of the
kernel instruction mix but cannot source-verify that one stop word.

## 2. Method and limitations

1. Extracted the XNUP payload and sliced the Mach-O from `+0x20`; verified with
   `file`/`llvm-objdump --macho --private-headers`.
2. Disassembled `__TEXT_EXEC,__text` with `llvm-objdump-18 --macho -d -j __text`.
3. Converted every instruction to its little-endian word, kept 453,988 unique
   encodings (2,212,228 occurrences).
4. Ran each unique word through `xlt::decode()` (the in-tree decoder linked
   against `xlt/build/obj/decode.o`), which classifies support/trap at the
   decoder level.
5. Extracted engine support sets from `case Opcode::k...` labels in
   `xlt/src/lift.cpp` (166 cases, JIT) and `xlt/src/p2.cpp` (167 cases,
   interpreter), joined via `opcode_name()`; `eret` is the only P2-only
   decoded class, and there is no JIT-only class.

Limitations: `llvm-objdump` also linearly decodes literal pools/padding inside
`__text`; those appear as `udf`/`.long` and inflate the unsupported count. The
top-50 table keeps them visible but marks them; the path-adjacent counts below
exclude them when interpreting relevance. This audit measures decoder
acceptance, not full semantic coverage of every lift/P2 operand shape; known
forms that decode but trap at lift time (e.g. `brk`) are called out separately.

## 3. Headline numbers

| Metric | Count |
|---|---:|
| Disassembled `__TEXT_EXEC,__text` instructions | 2,212,228 |
| Unique encodings scanned | 453,988 |
| Decoder-supported instructions | 2,207,886 (99.804%) |
| Decoder-unsupported / trap | 4,342 (0.196%) |
| JIT-only decoded classes | 0 |
| P2-only decoded classes | 1 (`eret`, 1 occurrence) |
| Unsupported in entry±64 KiB window | 1,113 |
| Unsupported in stop±128 KiB window | 1,196 |
| Unsupported in first 256 KiB of text | 28 |

The apparent 1,113 entry-window and 1,196 stop-window hits are dominated by
`udf` (909) and `.long` (169) data/padding. Excluding those, only a few dozen
true unsupported instructions sit near the marked entry/stop windows.

## 4. Unsupported encodings, top 50 by occurrence

Columns: mnemonic, total occurrences, occurrences in the coarse early-path
windows. `udf`/`.long` are normally literal data/padding, not executed path.

| # | mnemonic | count | in early/entry/stop windows |
|---:|---|---:|---:|
| 1 | `udf` | 915 | 909 |
| 2 | `smull` | 580 | 4 |
| 3 | `ld1.b` | 215 | 0 |
| 4 | `tbl.16b` | 178 | 3 |
| 5 | `.long` | 176 | 169 |
| 6 | `ushll.8h` | 128 | 0 |
| 7 | `uaddw.4s` | 90 | 0 |
| 8 | `uaddw2.4s` | 86 | 0 |
| 9 | `ushll.2d` | 76 | 2 |
| 10 | `uzp1.4s` | 66 | 0 |
| 11 | `ushll.4s` | 65 | 2 |
| 12 | `cnt.8b` | 61 | 0 |
| 13 | `uaddlv.8b` | 61 | 0 |
| 14 | `ushll2.8h` | 55 | 0 |
| 15 | `rev32.16b` | 52 | 0 |
| 16 | `ushl.4s` | 50 | 22 |
| 17 | `addv.4s` | 47 | 1 |
| 18 | `xtn.2s` | 44 | 6 |
| 19 | `xtn.4h` | 41 | 2 |
| 20 | `uzp1.8h` | 41 | 0 |
| 21 | `shl.2d` | 38 | 4 |
| 22 | `shl.4s` | 36 | 2 |
| 23 | `ushl.2d` | 35 | 0 |
| 24 | `uadalp.2d` | 35 | 0 |
| 25 | `umaxv.4h` | 30 | 0 |
| 26 | `fmov` | 29 | 0 |
| 27 | `mvn.16b` | 29 | 0 |
| 28 | `uzp2.4s` | 29 | 0 |
| 29 | `uzp1.4h` | 28 | 0 |
| 30 | `ushll2.2d` | 28 | 0 |
| 31 | `cmlt.4s` | 25 | 2 |
| 32 | `ld1.s` | 24 | 0 |
| 33 | `cmlt.16b` | 24 | 0 |
| 34 | `sshll.4s` | 24 | 0 |
| 35 | `ld2.2d` | 22 | 0 |
| 36 | `zip1.4s` | 21 | 8 |
| 37 | `rev32.8b` | 21 | 0 |
| 38 | `sshll2.4s` | 20 | 0 |
| 39 | `rev16.16b` | 20 | 0 |
| 40 | `ld1.4s` | 19 | 12 |
| 41 | `ushll2.4s` | 19 | 0 |
| 42 | `shl.16b` | 18 | 0 |
| 43 | `shl.4h` | 18 | 0 |
| 44 | `bic.4s` | 18 | 16 |
| 45 | `uzp1.8b` | 18 | 0 |
| 46 | `ld1.16b` | 18 | 0 |
| 47 | `rev64.2s` | 17 | 1 |
| 48 | `addp.2d` | 17 | 0 |
| 49 | `ushr.4s` | 17 | 0 |
| 50 | `sshll2.8h` | 16 | 0 |


### Decoded-unsupported classes (top 20)

| mnemonic | opcode | count |
|---|---|---:|
| `udf` | unsupported | 915 |
| `smull` | unsupported | 580 |
| `ld1.b` | unsupported | 215 |
| `tbl.16b` | unsupported | 178 |
| `ushll.8h` | unsupported | 128 |
| `uaddw.4s` | unsupported | 90 |
| `uaddw2.4s` | unsupported | 86 |
| `ushll.2d` | unsupported | 76 |
| `uzp1.4s` | unsupported | 66 |
| `ushll.4s` | unsupported | 65 |
| `cnt.8b` | unsupported | 61 |
| `uaddlv.8b` | unsupported | 61 |
| `ushll2.8h` | unsupported | 55 |
| `rev32.16b` | rev32 | 52 |
| `ushl.4s` | unsupported | 50 |
| `addv.4s` | unsupported | 47 |
| `xtn.2s` | unsupported | 44 |
| `xtn.4h` | unsupported | 41 |
| `uzp1.8h` | unsupported | 41 |
| `shl.2d` | unsupported | 38 |

The decoded-unsupported table is the subset that `xlt::decode()` actually
rejected (Capstone may decode the word, but the neutral opcode remains
`unsupported`). All top raw mnemonics above except `.long`/`udf`/`at` are in
this set; `rev32`, `bic`, `mvn`, `mul`, `movi`, `dup`, `fmov`, conversions and
`cmp` reject only specific vector operand/width forms while their scalar forms
are supported.

## 5. Special instruction families requested by the task

| Family | Occurrences | Status |
|---|---:|---|
| SIMD load/store `ld1-4`/`st1-4` | 378 | unsupported (scalar/q ldr/str/ldp/stp q are supported) |
| `zip/uzp/trn` | 266 | unsupported |
| `tbl`/`tbx` | 178 | unsupported |
| `pmull` | 0 | absent from this kernel |
| SHA/AES | 0 | absent from this kernel |
| LSE atomics (`ldadd`, `swp`, `cas`, ...) | 0 | absent; decoder would trap LSE |
| `dc` | 76 | supported classes (`dc zva/civac/...`); no unsupported top entry |
| `ldr/str q`, `ldur/stur q`, `ldp/stp q` | many | supported q accesses (t72/t88); not in unsupported top 50 |
| `ic` | 2 | supported classes; no unsupported top entry |
| `msr`/`mrs` | 316/309 | common system regs supported; no unsupported top entry |
| `eret` | 1 | P2-only, JIT lacks a case |
| `svc`/`hvc`/`brk` | 0/5/110 | hvc supported by both; brk trap handled by both |

No LSE, PMULL, SHA or AES appears in this kernel text; the next large block is
integer SIMD widening/narrowing/permute and structured vector memory, not
crypto/atomics.

## 6. Path-adjacent unsupported instructions

After removing `udf` and `.long`, the highest-frequency unsupported mnemonics
inside the entry/stop proximity windows are:

| mnemonic | path-window count | total |
|---|---:|---:|
| `ushl.4s` | 22 | 50 |
| `bic.4s` | 16 | 18 |
| `ld1.4s` | 12 | 19 |
| `st1.4s` | 8 | 10 |
| `dup.4s` | 8 | 11 |
| `zip1.4s` | 8 | 21 |
| `uminv.16b` | 7 | 9 |
| `xtn.2s` | 6 | 44 |
| `smull` | 4 | 580 |
| `shl.2d` | 4 | 38 |
| `ushr.2d` | 4 | 4 |
| `ushl.2s` | 3 | 13 |
| `tbl.16b` | 3 | 178 |
| `ushll.2d` | 2 | 76 |

These are consistent with the vector stop seen dynamically: the first missing
classes are not exotic crypto but ordinary integer SIMD widening/permute and
vector memory.

## 7. Recommended next three implementation batches

**Batch 1 (highest leverage): integer multiply/widen/narrow/shift.**
`smull` (580), `ushll`/`ushll2` (~390), `uaddw`/`uaddw2` (~190),
`xtn`/`xtn2` (~100), `shl`/`ushl`/`ushr` (~200), `umlal` (~16), plus their
signed variants. These dominate the static gap and several occur on the
entry/stop path. Implement element-width widening/narrowing and the standard
2-source multiply/accumulate group, with scalar/Q distinction and explicit
traps for unavailable forms.

**Batch 2: SIMD permutation/table/reduction.**
`zip/uzp/trn` (266), `tbl`/`tbx` (178), `cnt` (61), `addv`/`addlv`/
`uminv`/`umaxv` (~150). These are cheap integer lane operations and directly
cover the path-adjacent `uzp1`/`uminv`/`tbl` cases.

**Batch 3: structured SIMD memory plus the remaining vector logical/FP
forms.**
`ld1/st1/ld2/st2/ld3/st4` (378), `ld1r` etc., then vector `mvn`/`bic`/`mul`,
`rev32`/`rev16`/`rev64` and the remaining vector `fmov`/conversion forms.
Keep `q` scalar/q access paths unchanged. This batch closes the dynamic
vector-memory stop family and the residual form-specific decoder rejects.

`eret` is not a batch driver: it is one P2-only instruction and the kernel's
exception path is already routed to P2 in the current design. If JIT-only
execution of EL1 exception returns becomes a goal, add a JIT ERET case or force
P2 for exception-return blocks.

## 8. Artifacts

- payload: `/home/lshan/xlt/p2-fixtures/boot/esp/EFI/hakios/payload.bin`
- Mach-O slice: `/tmp/kernel.macho`
- disassembly: `/tmp/kernel_text.dis` (2.24M lines)
- unique encoding scan: `/tmp/kernel_scan.tsv` (453,988 rows)
- scanner: `/tmp/scan_kernel.cpp`
- audit report: this file

No source files were modified for this audit.
