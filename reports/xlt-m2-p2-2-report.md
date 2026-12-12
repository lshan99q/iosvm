# xlt M2/P2.2 verification: EL0/EL1 exceptions, AP/XN, illegal ERET, DAIF

**Verdict: PASS** for commit `23ab73ec447be2c2f9e139f326f89781e2ed1d1e` (tip; the P2.2 code landed
in `01523b6` and the tip adds P2.3), verified from a clean `git archive` snapshot with a fresh QEMU
build.

Date: 2026-11-29. Host: 2x Xeon E5-2698B v3 (32 threads), 62 GB RAM, Linux 7.0.0-42-generic,
clang/lld 18.1.3, LLVM 18.1.3, capstone 4.0.2, QEMU 8.2.2 (upstream tarball). Host load during the
runs: 4.4-12.3 (shared machine).

## 0. Method

Same clean-snapshot method the captain made standard for t20. The shared worktree was dirty
(uncommitted P2.4 WIP in `xlt/src/lift.cpp`, docs edits, untracked negative fixtures), so every
number below comes from:

```sh
rm -rf /tmp/xlt-verify-t27-23ab73e && mkdir -p /tmp/xlt-verify-t27-23ab73e
git -C "/home/lshan/iosvm&o" archive 23ab73e | tar -x -C /tmp/xlt-verify-t27-23ab73e
```

569 source files at archive time. Nothing was compiled from the shared worktree.

## 1. Inputs

| Item | Value |
| --- | --- |
| Commit under test | `23ab73ec447be2c2f9e139f326f89781e2ed1d1e` |
| `xlt/qemu/patches/0001-accel-add-xlt-accelerator.patch` | 4,788 B, sha256 `7f1600df6e51ad34e9be2fcaf469fe29f98ff9aa50dfb604548e8a171b6950e9` |
| `xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch` | 10,130 B, sha256 `f6cc522177a45fd77ba47118bb38822e9d9875e1266ce301ad126b76ffe32eb0` |
| QEMU source | upstream `qemu-8.2.2.tar.xz`, sha256 `847346c1b82c1a54b2c38f6edbd85549edeb17430b7d4d3da12620e2962bc4f3` |
| Clean QEMU tree | `/home/lshan/xlt/qemu-8.2.2-t27` (pristine commit `d0a8f1b`, patched commit `05198b5`, 9 files, +493) |
| Snapshot | `/tmp/xlt-verify-t27-23ab73e` |
| PIC libxlt | `/home/lshan/xlt/t27-libxlt/libxlt.a`, 16,207,770 B |

Note on patch hashes: the t25/t27 dependency text quoted `0002` as 9,908 B / `82a28726…`. At the
verified tip the P2.3 commit has already updated `0002` to 10,130 B / `f6cc5221…`; the measured
files are authoritative and both apply cleanly.

Application checks: `patch -p1 --dry-run --batch --forward` and an independent
`git apply --check --directory=qemu-8.2.2-t27` from `/home/lshan/xlt` are clean for both patches;
then `patch -p1 --batch --forward` applies them with no `.rej`/`.orig`. `git apply` reports one
cosmetic whitespace warning: `0002-hw-arm-add-xlt-machine.patch:350: new blank line at EOF`.

The PIC archive uses the committed source list from `xlt/qemu/build-xlt.sh:53`
(`decode.cpp jit.cpp libxlt.cpp libxlt_c.cpp lift.cpp p2.cpp`); `p2.cpp` is required for the P2
sysreg/MMU/ERET helpers.

## 2. QEMU build (fresh, patched, no cache)

```sh
../qemu-8.2.2-t27/configure --target-list=aarch64-softmmu --disable-docs --disable-werror \
  --disable-gtk --disable-sdl --disable-vnc --disable-opengl --disable-spice --disable-libssh \
  --disable-guest-agent \
  --extra-cflags="-I/tmp/xlt-verify-t27-23ab73e/xlt/src -I/usr/lib/llvm-18/include" \
  --extra-ldflags="-L/home/lshan/xlt/t27-libxlt -lxlt -lLLVM-18 -lcapstone -lpthread -ldl -lz \
  -ltinfo -lstdc++ -lm -Wl,-rpath,/usr/lib/llvm-18/lib"
ninja -j16 qemu-system-aarch64
```

| Metric | Value |
| --- | --- |
| Configure | exit 0 (`/tmp/qemu-t27-configure.log`) |
| Targets | 1971/1971 |
| Wall time | 90.02 s (user 803.31, sys 100.43; load 5.51 -> 12.33) |
| warnings / errors | 0 / 0 (`/tmp/qemu-t27-build.log`) |
| Binary | `/home/lshan/xlt/qemu-8.2.2-t27-build/qemu-system-aarch64`, 111,914,584 B |
| sha256 | `2ee53d127f3d15eff86554efc431473e6cd860fbb9cea60cd90cae994482b8ac` |
| `--version` | `QEMU emulator version 8.2.2` |
| `-M help` | `xlt  xlt AArch64-to-x86-64 translator (P1)` |
| `-accel help` | `xlt` and `tcg` |

Snapshot xlt build: `xlt/build/xlt` 10,307,472 B,
sha256 `74e2270a43a4e9dce455aa03fb099874c83b73acde25d62bd4c3a0eea3a8e555`; 184 warning lines
(159 from `/usr/lib/llvm-18` headers + 25 from `src/p2.cpp` `__int128` under `-Wpedantic`, lines
1085-1103 and 1827-1830 — carry-over finding); `make -C xlt test` -> 481 + 26 checks pass.

## 3. P2.2 acceptance: the 419-byte oracle

Fixture built from the snapshot: `exc.elf` 133,320 B,
sha256 `c9b4c53d1ca74104df2695fc405cecaa86c235fbb9e044fe7f52e2a4a6f723ae`.

Run shape:
`<qemu> -M virt|active -accel tcg|xlt -cpu cortex-a76 -smp 1 -m 256M -kernel exc.elf -display none
-serial stdio -monitor none -no-reboot`.

| Side | Runs | stdout | rc | stderr |
| --- | --- | --- | --- | --- |
| pristine TCG (t9 build) | 2 | 419 B, sha `b9eef31443d4fb3e2ef5e9b9cd0ac422ae72bcf369b7687f2124650bf42b6e62` | 0 | empty |
| patched TCG (t27 build) | 2 | same | 0 | empty |
| `-M xlt -accel xlt` (t27 build) | 2 | same | 0 | empty |

Deterministic and byte-identical across all three engines. Exact text:

```text
xlt-p2.2-start
svc: esr=0x0000000056000042 elr=0x0000000040200008 spsr=0x00000000000003c0
dabt: esr=0x000000009200000f far=0x0000000040203000 elr=0x0000000040200008
recovered=0xfeedfacecafebeef
daif: masked=0x00000000000003c0 unmasked=0x0000000000000000 remasked=0x00000000000003c0
illegal: esr=0x000000003a000000 elr=0x0000000040082654 spsr=0x00000000001003c5 il=0x0000000000000001 seen=0x0000000000000001
xlt-p2.2-ok
```

Field-by-field vs the architectural expectations:

| Item | Observed | Meaning |
| --- | --- | --- |
| SVC from EL0 | `ESR 0x56000042`, `ELR 0x40200008`, `SPSR 0x3c0` | EC 0x15, IL=1, imm 0x42; ELR points past the SVC; saved PSTATE is EL0t with DAIF masked |
| Lower-EL data abort | `ESR 0x9200000f`, `FAR 0x40203000`, `ELR 0x40200008` | EC 0x24 (lower EL), permission fault level 3; retried load recovers `0xfeedfacecafebeef` after the handler installs the page |
| DAIF | `0x3c0 -> 0x0 -> 0x3c0` | `daifclr #0xf` clears, `daifset #0xf` restores |
| Invalid SPSR on ERET | `ESR 0x3a000000`, `ELR 0x40082654`, `SPSR 0x1003c5`, `il=1` | ERET with IL=1/M=EL1h raises PSTATE.IL; next fetch takes EC 0x0e; recorded SPSR carries IL=1 |
| Identifier | `xlt-p2.2-ok` | all of the above seen |

AP/XN coverage: the fixture places EL0 code on a user read-only 4 KiB page (descriptor `0x7C3`)
and the EL1-only permission-probe page at `0x40203000` (AP=01 `0x743`), which is exactly the rule
derived from `target/arm/ptw.c` (AP=01 user-RW mappings are EL1 execute-never, so EL1 code cannot
share them). xlt matches TCG on both paths.

CLI path (`xlt run exc.elf`): rc 0, stdout == the same 419 B oracle (sha `b9eef314…`), stderr is
the stats line only.

## 4. Supplementary trap coverage (scratch fixture, not in the repo)

To cover the task's "DAIF-masked trap, SP bank, illegal PSTATE.IL from EL0" points beyond the
committed oracle, a scratch image was built at `/tmp/t27-scratch/` (SPDX sources, same freestanding
recipe; ELF sha256 `769a032769b3828cfc17f7ceee8489a88dc8cab7d9ff6f56b7f9ea4ad8fb2`). It produces a
byte-identical stream on TCG and xlt twice (sha256
`5b9c8f1b767eb103bc77d08c32e01996d0507465e118fd2b9a80435c4d79b36b`, rc 0, empty stderr):

```text
xlt-traps-start
0x0000000040100000 el0=0x0000000040200000
daif_masked=0x00000000000003c0
svc: esr=0x0000000056000011 spsr=0x00000000000003c0 el0_sp=0x0000000040200000 el1_sp=0x00000000400fff00
illegal: esr=0x000000003a000000 spsr=0x0000000000100000 bad=0x0000000000000000
xlt-traps-ok
```

* `svc #0x11` with PSTATE.DAIF=0x3c0: SVC still traps (not suppressed), no IRQ vector is taken.
* SP banks: EL0 SP = `0x40200000`; inside the handler SP_EL1 = `0x400fff00` (= SP_EL1 base
  `0x40100000` minus the 256-byte frame).
* ERET with SPSR = `0x100000` (IL=1, M=EL0t) from EL0: EC 0x0e, recorded SPSR `0x100000`, no
  bogus vector.

This scratch fixture needs one workaround: the xlt JIT fast path does not execute `eret` (it reports
`xlt: unsupported instruction at 0x…`), because `P2Engine::enabled()` only becomes true once the
guest enables the MMU (`SCTLR.M`) or the GIC (`GICD_CTLR.EnableGrp1`). The fixture therefore writes
`GICD_CTLR=0x10` before the EL0 tests. The committed `exc.elf` enables the MMU, so the acceptance
oracle is unaffected; this is recorded as finding F1.

## 5. Supplementary prefetch abort (untracked negative fixture)

The worktree's untracked `xlt/tests/fixtures/p2/mmu/{neg.c,neg_probe.S,build-neg.sh}` builds a
75,432-byte image (sha256 `a765d71bf1fded41e98a0178bf9e3600972e6249a0c787cc55274acf43c62e11`) that
adds a same-EL instruction abort at an unmapped VA. TCG and xlt agree byte-for-byte
(sha256 `47aebf71bc47409e3e981144d50613d0c7ab7025370907fc0e375cecd4eebb87`):

```text
xlt-p2.1-neg-start
alias1=0x1111111111111111
ifetch: esr=0x0000000086000006 far=0x0000000070000000 elr=0x0000000070000000
Mmmio: fr=0x0000000000000090
sctlr: phys=0x1111111111111111 alias2=0x2222222222222222
xlt-p2.1-neg-ok
```

`ESR 0x86000006` = EC 0x21 instruction abort same EL, FSC 6 translation fault level 2. The SCTLR.M
off/on path with alias remap also matches TCG. These sources are **not part of commit `23ab73e`**;
this is supplementary coverage only.

## 6. Regressions

* `XLT_TCG_QEMU=<t9 build> XLT_XLT_QEMU=<t27 build> xlt/qemu/p2/run.sh` -> PASS:
  `p2-mmu` 259 B, `p2-semihost` 19 B, `p2-exc` 419 B, `p2-irq` 316 B, all TCG/xlt identical.
* `QEMU=<t27 build> xlt/qemu/p1/run.sh` -> PASS: fixture1/fixture2/qemu-smoke identical twice;
  failure paths `no-kernel`, `unknown-accel`, `machine-needs-accel`, `accel-needs-machine` all rc 1.
* `make -C xlt test` -> 481 + 26 checks pass (2 binaries).
* Benchmark from the snapshot: all five checksums match, total **9.90x**:

| test | TCG ticks | TCG ms | xlt ticks | xlt ms | speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| alu64 | 11,239,032 | 179.82 | 5,906,117 | 94.49 | 1.90x |
| memcpy | 160,768,128 | 2572.29 | 3,240,501 | 51.84 | 49.61x |
| hash | 135,022,480 | 2160.35 | 13,581,868 | 217.30 | 9.94x |
| ptrchase | 126,911,415 | 2030.58 | 11,172,206 | 178.75 | 11.35x |
| indcall | 15,217,646 | 243.48 | 11,461,244 | 183.37 | 1.32x |
| **total** | **449,158,701** | **7186.53** | **45,361,936** | **725.79** | **9.90x** |

* CLI: `xlt --version` -> `xlt 0.1`; `xlt run exc.elf` rc 0 with the byte-identical oracle.

## 7. Repository gates

| Gate | Result |
| --- | --- |
| `python3 tools/provenance-check.py --root .` | clean (572 tracked files) |
| `python3 tools/check-links.py` | 57 problems over 398 references — the same pre-existing set; the only failing path is `tools/glwire/harness/README.md`, which references a missing gate document (tracked at HEAD, unrelated to xlt). The earlier dangling notes-file token in `reports/xlt-m2-p2-1-report.md` was fixed to point at the real `xlt/qemu/p2/NOTES.md`. |
| `bash tools/check-spdx.sh` | 59 of 145 files unlabelled (same 59 as the baseline; denominator grew with the new P2 files) |
| `clang-format-18 --dry-run --Werror` on snapshot `xlt/src/*` and `xlt/tests/*.cpp` | clean |
| `bash -n xlt/qemu/build-xlt.sh xlt/qemu/p2/run.sh` | clean |
| Binaries/build outputs | none added to the repo; all evidence under `/tmp` or gitignored `xlt/build/` |

## 8. Docs check

* `xlt/qemu/p2/NOTES.md:57-88` documents the P2.2 behaviour (PSTATE/SPSR/ELR, VBAR+0x400 for
  EL0 and +0x200 for current-EL, SVC imm in ISS, lower-EL data abort EC 0x24, illegal-ERET
  PSTATE.IL, DAIF/SPSel/SP banking) and matches the observed oracle.
* `docs/xlt-translator.md` section "M2/P2.2: exceptions and privilege" (lines ~297-360) matches:
  traps table, AP/XN rule for the `0x7C3` user-RO page, 419 B oracle sha.
* `xlt/qemu/p2/PLAN.md:190` P2.2 milestone row matches (SVC EC 0x15, illegal ERET → IL, DAIF
  honoured, PSCI works). The "What P2 starts from" table (PLAN.md:61) correctly describes the P1
  end state.
* One gap: none of the docs state that P2 exceptions are only active once the P2 interpreter is
  enabled (MMU or GIC); see F1.

## 9. Findings

| id | severity | finding |
| --- | --- | --- |
| F1 | medium | P2.2 exception state is only modelled once `P2Engine::enabled()` returns true: `xlt/src/p2.cpp:1443-1448` requires `SCTLR.M` or `gic_active`, otherwise `xlt/src/libxlt.cpp:158` reports `xlt: unsupported instruction` for `eret` (and the JIT does not lift it — `xlt/src/decode.cpp:449`). The committed `exc.elf` enables the MMU, so the acceptance oracle passes, but a P2.4 payload that takes an exception before enabling the MMU/GIC would die fatally. Recommendation: state the condition in NOTES/PLAN, and/or hand SVC/ERET (or any PSTATE-affecting op) to the P2 interpreter regardless of MMU state. |
| F2 | low (carry-over) | 25 `ISO C++ does not support '__int128'` warnings from `xlt/src/p2.cpp:1085-1103,1827-1830` under `-Wpedantic`; build succeeds but `-Werror` would fail. Code was asked to clean these up. |
| F3 | low (carry-over) | `git apply` whitespace warning `0002-hw-arm-add-xlt-machine.patch:350: new blank line at EOF`; applies cleanly, cosmetic. |
| F4 | info | The negative/prefetch and trap fixtures are scratch or untracked; they supplement but are not part of the verified commit and not part of the acceptance gate. |

No blocking failures.

## 10. Reproduction artifacts

| Path | Contents |
| --- | --- |
| `/tmp/xlt-verify-t27-23ab73e` | clean snapshot of `23ab73e` + snapshot builds |
| `/home/lshan/xlt/qemu-8.2.2-t27` | fresh QEMU 8.2.2 + patches (`d0a8f1b` -> `05198b5`) |
| `/home/lshan/xlt/qemu-8.2.2-t27-build` | clean out-of-tree build (binary sha `2ee53d12…`) |
| `/home/lshan/xlt/t27-libxlt` | PIC `libxlt.a` from the snapshot |
| `/tmp/qemu-t27-{configure,build}.log`, `/tmp/t27-xlt-build.log`, `/tmp/t27-bench.log` | build/bench evidence |
| `/tmp/t27/` | oracle runs (`exc-*.out`), neg fixture runs, suite logs (`p2-run.log`, `p1-run.log`) |
| `/tmp/t27-scratch/` | trap fixture sources + `traps.elf` + runs |

Repo changes by this task: `reports/xlt-m2-p2-2-report.md` (this file, untracked) and the link fix in
`reports/xlt-m2-p2-1-report.md`. The verified commit is named above; no source, patch or QEMU file
was modified.
