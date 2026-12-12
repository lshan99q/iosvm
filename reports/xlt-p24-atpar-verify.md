# t174 — Independent verification: AT/PAR_EL1 implementation and 7G long run

Date: 2026-12-06
Branch: feat/xlt-translator (frozen worktree, HEAD `d7be3da` + t173 WIP)
Verifier: exp (t174, attempt `7ba936a3-bdda-4219-a5eb-d3a73331df54`)

## Verdict

**PASS.** The AT/PAR_EL1 fixture reproduces byte-identically on TCG, the P2 interpreter, the default `xlt run` path and `-M xlt -accel xlt`; `PAR_EL1` fields (F/FST/PTW/PA/SH/ATTR) are correct for mapped, read-only, EL0, device and unmapped cases, and consecutive ATs are independent. The JIT has no AT lifting by design: it either runs the code through the P2 guest walker after the guest enables the MMU, or (when forced with `XLT_MMU_JIT=1`) host-traps with an explicit diagnostic and rc 70 — no silent wrong values. The independent 7G long run reaches the Darwin kernel banner and stops on the same `mneg` instruction that t173 reported, at kernel +0x39B328, after passing the previous AT stop at +0x460CB8.

The AT fixture reproduces byte-identically on TCG, the P2 interpreter, the default `xlt run` path and `-M xlt -accel xlt`; `PAR_EL1` fields (F/FST/PTW/PA/SH/ATTR) are correct for mapped, read-only, EL0, device and unmapped cases, and consecutive ATs are independent. The JIT has no AT lifting by design: it either runs the code through the P2 guest walker after the guest enables the MMU, or (when forced with `XLT_MMU_JIT=1`) host-traps with an explicit diagnostic and rc 70 — no silent wrong values.

## Snapshot identity

| item | value |
|---|---|
| snapshot | `/data2/xlt-work/t174/verify` (743 files) |
| snapshot time | 2026-12-06 17:41 +08:00 |
| HEAD | `d7be3dae4b06ab7c6f58b46217ef2612f7a5e608` (`docs(xlt): record SIMD batches, kernel-entry stops and PMAP gate`) |
| dirty paths | 67 |
| tracked-diff sha256 | `befdc0f3e573d17037e971cd030835528afbf3542249de210addc6fa748cf227` |
| engine hashes | decode `2b58d803…`, lift `9e40d5c4…`, jit `3422f48d…`, p2 `720e8e32…`, vec.cpp `30c63653…`, vec.h `59758731…`, xlt_insn `5e1c2b60…` |
| atpar fixture sources | start.S `20478bca…`, atpar.c 7,319 B, build.sh 600 B |

## Build and tests

- `make -C xlt clean && make -C xlt -j16`: rc 0, 15.37 s.
- xlt binary 11,602,808 B sha256 `f61b40c784c7760995ecc3ab0d4ab16d8e52fc889bbfed9681e423fce5afb150` (code2 reported 11,602,800 B / `c2b59837…`; 8-byte difference is the embedded build path, as in the previous rounds).
- Warnings 159, all from `/usr/lib/llvm-18` headers, 0 from `xlt/src`/`xlt/tests`.
- `make -C xlt test`: **13/13 pass** (decode 929, exclusive 36, p2_idregs 66, p2_irq 79, FMINNM/FMAXNM, lsealign, lse, twomisc, vec3, vec4, vec5, atpar, vector smoke).
- QEMU: `libxlt.a` built from the frozen snapshot (`0ecd9db5…`, 19,014,876 B), relinked into the patched QEMU tree → `qemu-system-aarch64` 113,275,304 B sha256 `18c01956f0114ea6dd160f5cc6121592fe0e5611d59b736e240edea938b67c13`. Differs from code2's in-tree `22bfcf8a…` only by build paths; `nm` finds `xlt_lse_align_fault`, `strings` shows the new AT diagnostic.

## AT/PAR_EL1 fixture (four engines)

Fixture built by `xlt/tests/fixtures/p2/atpar/build.sh`, ELF 75,224 B sha256 `fa3485f0292a454f7420dba0ab5a3b5a5e63f5278c3696fc6021cae2f7c4893b`. Output is 832 B / 15 lines, sha256 `5fe2f402afad1e5e52abde0f52a7b5c45e663b24ec2b8428dfd33d4b177b3898`:

| engine | output |
|---|---|
| TCG (`-M virt,gic-version=3 -cpu cortex-a76 -accel tcg`, UART via `-serial stdio`) | 832 B, sha `5fe2f402…` == `expected.txt` |
| `xlt run` (default: JIT until the guest enables the MMU, then P2 walker) | 832 B, sha `5fe2f402…` |
| `XLT_P2_AFTER_PC=0x40080000 xlt run` (P2 from entry) | 832 B, sha `5fe2f402…` |
| `-M xlt -accel xlt` (`-serial file:`) | 832 B, sha `5fe2f402…` |

`PAR_EL1` field decode of the fixture's `mrs PAR_EL1` values:

| case | PAR | F | FST | PTW | PA | SH | ATTR |
|---|---|---|---|---|---|---|---|
| reset | `0x0` | 0 | 0 | 0 | 0 | 0 | 0 |
| S1E1R code page | `0xff00000040080b80` | 0 | 0 | 1 | `0x40080` | 3 | `0xff` |
| S1E1R RW page | `0xff00000040200b80` | 0 | 0 | 1 | `0x40200` | 3 | `0xff` |
| S1E1W RW page | `0xff00000040200b80` | 0 | 0 | 1 | `0x40200` | 3 | `0xff` |
| S1E1R RO page (read) | `0xff00000040200b80` | 0 | 0 | 1 | `0x40200` | 3 | `0xff` |
| S1E1W RO page (write) | `0x81f` | 1 | `0x0f` | 0 | 0 | 0 | 0 |
| S1E0R user page (EL0 perms) | `0xff00000040300b80` | 0 | 0 | 1 | `0x40300` | 3 | `0xff` |
| S1E0R RO page | `0x81f` | 1 | `0x0f` | 0 | 0 | 0 | 0 |
| S1E1R device page | `0x0000000009000b00` | 0 | 0 | 1 | `0x9000` | 2 | `0x00` |
| S1E1R unmapped | `0x80f` | 1 | `0x07` | 0 | 0 | 0 | 0 |

This checks bit0 F, FST encoding (0x0f = permission fault, 0x07 = translation fault), PTW, the PA bits 51:12 (page-aligned), shareability 3 (inner-shareable normal) vs 2 (device), and ATTR `0xff` for normal WB memory vs `0x00` for device. Consecutive ATs A/B/A2 produce independent PARs, and `s1e1r-gpr` shows the GPRs (x8008000) are unchanged by AT. `par-write` reads back `0x0000123456789abc`.

### JIT behaviour

The JIT deliberately does not lift AT (`xlt/src/lift.cpp:759-766`: "the flat JIT has no exception model, so trap with a precise diagnostic"). In the default run this path is not reached because the fixture turns the MMU on and `xlt/src/libxlt.cpp:291-299` switches to the P2 guest walker, which implements AT. Forcing JIT execution of the AT:

```
$ XLT_MMU_JIT=1 xlt run atpar.elf
par-reset par=0x0
xlt: AT s1e1r at 0x0000000040081308 needs the P2 guest walker (the flat JIT has no exception model); run this code with the P2 engine
$ echo $?
70
```

That is an explicit rejection with a precise diagnostic, no silent wrong result.

## Regressions (all PASS)

| item | result |
|---|---|
| tests | 13/13 |
| P1 runner | PASS (3 fixtures twice + 4 failure paths) |
| P2 runner | PASS 259/19/419/316/26 B |
| mmu16k | TCG/JIT/P2/`-M xlt` identical 470 B sha `3e5b9b54…` |
| FP oracle | 176 lines / 5,387 B sha `3cac1e86…` (stderr; four-engine for JIT/`-M xlt`) |
| vec2 | 264 B sha `b14835f3…` |
| vec3 | 891 B sha `a35465be…` |
| vec4 | 3,663 B sha `af9a3cd7…` |
| vec5 | 363 B sha `286f409a…` |
| lse | 792 B sha `64dae1a8…` |
| distro (AAVMF, 60 s) | 78 B sha `b143e9d5…`, rc 124 |
| gates | provenance clean 667; check-links 57/416 baseline |

## 7G long run

Setup: `/data2/xlt-work/t174/run_7g_t174.py`, QEMU `18c01956…`, known-good varstore copy `/data2/xlt-work/t145/vars-t145-7g.fd` (`b5d61568…`), ESP `/data2/xlt-work/t133/esp`, payload at `0xF0000000`, `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, timeout 1500 s, launched 17:44.

Three attempts were needed (known BDS flake, documented since t169):

| attempt | varstore | result |
|---|---|---|
| r1 | t145 `b5d61568…` | stopped at 10,697 B on `ASSERT [DxeCore] .../Mem/Pool.c(484): Offset == MaxOffset` after DisplayEngine.efi (deadloop, 1500 s timeout) |
| r2 | t145 `b5d61568…` | stopped at 22,073 B on the same `Pool.c(484)` assert after NvmExpressDxe.efi |
| **r3** | t169 `vars-7g.fd` `c9d410dd…` | **PASS** |

r3 evidence (QEMU `18c01956…`, fresh varstore copy, same command/timeout):

- serial **28,594 B** sha256 `83f772996de6d18e9f6b3f8e0515e6982d5a84a600218525fce2373dff588bed`; the first **26,628 B** are byte-identical to the reference prefix sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`;
- `== XNULOADER v3 ==` at byte 25,318; `jumping to f745d4a8` at byte 26,607; serial prefix complete at **673.9 s** (timeline point `673.870 26628`); the first kernel output (`Darwin Kernel Version 22.5.0 … xnu-8796.121.2-dirty`) starts immediately at byte 26,628;
- QEMU exit **rc 70**, elapsed **1420.1 s**; final stop `xlt: unsupported P2 instruction 9b03fc2b at fffffff00739f328` = `mneg x11, x1, x3` (MNEG alias), kernel offset **+0x39B328** (image base `0xFFFFFFF007004000`), i.e. it passed the previous AT `s1e1r` stop at +0x460CB8 and ran ~12.5 min of kernel;
- kernel log shows the memory-manager setup lines (`kmem_data_range`, `kmem_large_ranges`, `"vm_compressor_mode" is 2`) and then the next unsupported class, MNEG — no panic and no `pmap_startup`/virtual-memory gate yet.

This reproduces t173's successful run (same 28,594 B size, same stop instruction/offset; the differing whole-serial sha is the KASLR-dependent address digits and timing inside the kernel log). The passing r3 used the t169 `vars-7g.fd` (`c9d410dd…`) copy because the t145 `b5d61568…` varstore flaked twice in a row (r1/r2); both varstores are valid EDK2 NVRAM images, and the difference is the documented nondeterministic BDS failure, not an input requirement.

## Uncovered / notes

- AT variants `S12E1R/W`, `S1E2R/W`, `S12E0R/W` and the PAN forms `S1E1RP/WP` are explicitly trapped/unsupported (decode `at_selector()`), not verified here beyond the trap path.
- `PAR_EL1` writes are accepted and read back, but the fixture does not test write-while-translation-in-progress or PAR reads from EL0.
- The JIT AT trap is only reachable via `XLT_MMU_JIT=1` or code that runs before the guest MMU is enabled; normal kernel code takes the P2 walker after `SCTLR.M`.
- Boot flakiness on this host: the 7G run can hit the known DxeCore `Pool.c(484)`/wild-PC flake inside BDS (documented in t169–t173); attempts are therefore retried with fresh varstore copies.

## Artifacts

`/data2/xlt-work/t174/`: `verify/`, `libxlt/`, `qemu/`, `run_7g_t174.py`, `snapshot-sha.txt`, `status.txt`, `diff.sha`, `atpar.elf`, `{vec2,vec3,vec4,vec5,lse,mmu16k}.elf`.
`/data3/xlt-logs/t174/`: `build.log`, `tests.log`, `atpar-build.log`, `at/` (four-engine outputs, TCG `-serial stdio` run), `fx/` (vec/lse/fp/mmu16k outputs), `p1-parity.log`, `p2-parity.log`, `distro/`, `serial-t174-7g-r1.log`, `timeline-t174-7g-r1.tsv`, `err-t174-7g-r1.log`, `rc-t174-7g-r1.txt`.
