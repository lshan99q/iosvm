# xlt M2/P2.3 verification: GICv3, generic timer, IRQ delivery

**Verdict: PASS** for the P2.3 code commit `23ab73ec447be2c2f9e139f326f89781e2ed1d1e`
("feat(xlt): add P2.3 GICv3 and timer interrupts"), verified from a clean `git archive` snapshot
with a fresh QEMU build. Two semantic gaps are accepted and documented below (HPPIR1 with PMR
masking, WFI not blocking); they do not affect the P2.3 oracle or the P1/P2.1/P2.2 contracts and
are flagged for P2.4.

Date: 2026-11-29. Host: 2x Xeon E5-2698B v3 (32 threads), 62 GB RAM, Linux 7.0.0-42-generic,
clang/lld 18.1.3, LLVM 18.1.3, capstone 4.0.2, QEMU 8.2.2. Host load 2.7-11.0 during the runs
(shared machine; nothing in this verdict depends on a quiet host).

## 0. What was verified, and against what

The shared worktree moved on while this task ran (docs commits after P2.3), so every number below
was produced from a snapshot of the code commit under test:

```sh
rm -rf /tmp/xlt-verify-t30-23ab73e && mkdir -p /tmp/xlt-verify-t30-23ab73e
git -C "/home/lshan/iosvm&o" archive 23ab73e | tar -x -C /tmp/xlt-verify-t30-23ab73e
```

At verification time the shared HEAD was `bc84bbb` (docs); the P2.3 code commit remains `23ab73e`.
The in-repo oracle (`xlt/tests/fixtures/p2/irq.elf`) was not modified; all extra checks are scratch
fixtures under `/tmp/t30-scratch/` and never entered the repository.

## 1. Inputs and fresh tree

| Item | Value |
| --- | --- |
| Code commit | `23ab73ec447be2c2f9e139f326f89781e2ed1d1e` |
| `0001-accel-add-xlt-accelerator.patch` | 4,788 B, sha256 `7f1600df6e51ad34e9be2fcaf469fe29f98ff9aa50dfb604548e8a171b6950e9` |
| `0002-hw-arm-add-xlt-machine.patch` | 10,130 B, sha256 `f6cc522177a45fd77ba47118bb38822e9d9875e1266ce301ad126b76ffe32eb0` |
| QEMU source | `qemu-8.2.2.tar.xz`, sha256 `847346c1b82c1a54b2c38f6edbd85549edeb17430b7d4d3da12620e2962bc4f3` |
| Fresh tree | `/home/lshan/xlt/qemu-8.2.2-t30` (pristine commit `3c9711d`, patched commit `34424cb`, 9 files +493) |
| Snapshot | `/tmp/xlt-verify-t30-23ab73e` (569 source files before builds) |
| PIC libxlt | `/home/lshan/xlt/t30-libxlt/libxlt.a`, 16,207,770 B |

Apply checks on the fresh tree and an independent pristine copy `/tmp/t30-pristine`:
`patch -p1 --dry-run --batch --forward` clean for both patches; `git apply --check --directory=qemu-8.2.2-t30`
clean for both from `/home/lshan/xlt`. Patch 0002 still prints the documented cosmetic
`new blank line at EOF` warning at line 350 and applies without fuzz.

## 2. QEMU build

Configure (out of tree, exit 0, `/tmp/qemu-t30-configure.log`) with the same flags and
`--extra-cflags`/`--extra-ldflags` as `xlt/qemu/build-xlt.sh`; then `ninja -j16 qemu-system-aarch64`:

| Metric | Value |
| --- | --- |
| Targets | 1971/1971 |
| Wall time | 92.70 s (user 803.76, sys 101.12; start load 6.16) |
| warnings / errors | 0 / 0 (`/tmp/qemu-t30-build.log`) |
| Binary | `/home/lshan/xlt/qemu-8.2.2-t30-build/qemu-system-aarch64`, 111,913,936 B |
| sha256 | `564c73dcd2b72e50daef8ad36bfcc3d3ac9800f20c2d1d777b925447fdfd49c3` |
| `--version` | `QEMU emulator version 8.2.2` |
| `-M help` | `xlt  xlt AArch64-to-x86-64 translator (P1)` |
| `-accel help` | `xlt`, `tcg` |

## 3. Engine, tests and fixture

Snapshot build: `xlt/build/xlt` 10,307,472 B, sha256
`17be7d70ea1ac805061950512168aa32dfc9884025aae8909224fa7ba60d30b7`. 184 warning lines, of which
159 are from `/usr/lib/llvm-18` headers and 25 from `xlt/src/p2.cpp` (`__int128` under
`-Wpedantic`, lines 1085-1103, 1827-1830; carry-over finding F4). `make -C xlt test` passes:
`decode_test: 481 checks`, `p2_irq_test: 26 checks`, 2 test binaries.

In-repo fixtures built from the snapshot: `irq.elf` 74,304 B sha256
`6c37156db61eba89035be2994f722ffe12aa9b958caeab0d8be61a16ab885e11`; `mmu.elf` 75,344 B sha
`92b291ea…`; `semihost.elf` 66,264 B sha `63c8d01c…`; `exc.elf` 133,320 B sha `c9b4c53d…`.

## 4. In-repo P2.3 oracle parity

Command shape per run:

```sh
timeout 30 /home/lshan/xlt/qemu-8.2.2-t30-build/qemu-system-aarch64 \
  -M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 256M -kernel irq.elf \
  -display none -serial stdio -monitor none -no-reboot
# and the same ELF with:  -M xlt -accel xlt   (no gic-version needed)
```

TCG (pristine t9 build and the fresh t30 build) and xlt produced the identical 316-byte stdout,
sha256 `f1c4aa2156c36d3da84d00f391a4a7a7ec17c5beed96e81e671c58fc53006893`, rc 0, empty stderr,
twice per side and deterministic:

```text
xlt-p2.3-start
cntfrq=0x0000000003b9aca0
gic: ok
timer: count=0x0000000000000001 istatus=0x0000000000000001
timer: count=0x0000000000000002 istatus=0x0000000000000001
timer: count=0x0000000000000003 istatus=0x0000000000000001
sgi: count=0x0000000000000001
hppir=0x00000000000003ff rpr=0x00000000000000ff
xlt-p2.3-ok
```

This exercises the CNTFRQ value, three PPI 30 timer ticks with `ISTATUS=1`, the self SGI, and the
idle `HPPIR1=1023`/`RPR=0xFF` after EOI. The default `-M virt` on TCG is GICv2 (the oracle hangs
there), so `gic-version=3` is mandatory for the TCG side; this is the documented deviation from
the bare `-M virt` wording.

### GICR_WAKER quirk

The in-repo fixture writes `GICR_WAKER=0` and polls `ChildrenAsleep` bit 2; both engines complete
and print `gic: ok`. An explicit scratch probe (`/tmp/t30-scratch/edge1`, ELF sha
`3038562a8220d149d6fd86d20e9baa3cd8f7c6fdf11a1ffcf30fa86847ea58dd`) printed:

| sequence | TCG (QEMU 8.2.2) | xlt |
| --- | --- | --- |
| reset read | `0x6` | `0x6` |
| write 0, read | `0x0` | `0x0` |
| write 2, read | `0x6` | `0x0` |
| write 0, read | `0x0` | `0x0` |

So the reset value and the "write 0 then poll" path match, while QEMU's bit-1 `ProcessorSleep`
quirk on a `write 2` is not mirrored by the engine (`xlt/src/p2.cpp:474`). The documented guest
sequence (`write 0`) is unaffected; recorded as F3, low severity.

## 5. Independent interrupt checks (scratch fixtures)

All scratch sources are SPDX, live in `/tmp/t30-scratch/`, and are not part of the repository.

### (a) DAIF gating — PASS on both engines

Pend PPI 30 (`CNTP_CTL=1`, `ISTATUS=1`) with `DAIF.I=1`: no IRQ (count 0). Clear `I`
(`msr daifclr,#2`): exactly one IRQ (count 1), timer disarmed. Both engines identical.

### (b) priority / HPPIR ordering after a PMR change — ordering PASS, masked-HPPIR divergence

Pend PPI 30 (priority `0xA0`) and SGI 0 (priority `0xC0`) with `PMR=0x30` (both blocked), then
raise `PMR=0xF0`:

| observation | TCG | xlt |
| --- | --- | --- |
| `HPPIR1` while both blocked by PMR | `0x0` (SGI, higher priority) | `0x3FF` |
| delivery order | PPI 30, then SGI 0 | same |
| `HPPIR1` inside PPI handler | `0x1E` (SGI still pending) | same |
| `RPR` in PPI handler / SGI handler | `0x40` / `0x80` | same |
| `HPPIR1` after SGI EOI | `0x3FF` | same |

Delivery, priority order, EOI/RPR and the post-change HPPIR values match. The blocked-PMR HPPIR
value does not: `xlt/src/p2.cpp:263` skips candidates whose priority is `>= icc_pmr`, so a pending
but PMR-masked interrupt is invisible to HPPIR1, while TCG returns the highest pending INTID
regardless of PMR. This contradicts the contract text in `xlt/qemu/p2/NOTES.md:125` ("a pending
interrupt is also visible in ICC_HPPIR1") and `docs/xlt-translator.md:381`. Finding F1, medium;
the P2.3 oracle is unaffected because it reads HPPIR only when `PMR=0xF0` lets everything through.

### (c) EOI / running priority — PASS on both engines

The same test records `IAR1=0`, then `IAR1=30`; after each `EOIR1` the running priority drops
(`RPR=0x40` then `0x80`), the lower-priority SGI stays pending while the PPI is active, and after
the last EOI `HPPIR1=1023`. Identical on both engines.

### (d) IRQ from EL0 — PASS on both engines

Scratch fixture `/tmp/t30-scratch/edge2` (ELF sha
`6db673c6371f4a4fee04e8a9b8a02fc41bf6bb368849bb7f7f26f204756c08b4`) runs EL0 code on a user
read-only 4 KiB page (`0x7C3`), user stack/data on `0x743` pages, arms PPI 30, and ERETs to EL0 with
`SPSR=0x340` (EL0t, IRQ unmasked, D/A/F masked). The IRQ is taken to the EL1 lower-EL vector
(`VBAR+0x480`), records `SPSR=0x340` and `ELR=0x40200000` (the EL0 loop), and returns to a user
`svc #1`, which the lower-EL sync vector catches with `ESR=0x56000001`, `ELR=0x40200008`,
`SPSR=0x340`. TCG and xlt are byte-identical for two runs each, stdout sha
`cd0b6158464ca488df11379f9e4413e4c3bc5b37a0effc6922ebec4a080d8e72`, rc 0, empty stderr, all
checks 1 and `xlt-irq-el0-ok`. So the source-EL vector selection, EL0/EL1 PSTATE and SP banks, and
the ERET-back-to-EL0 path match TCG.

### (e) WFI wake — TCG PASS, xlt does not block (documented gap)

Scratch edge1 arms PPI 30, executes `wfi`, then prints. TCG sleeps until the IRQ, takes it at the
WFI, returns to the instruction after `wfi` (`ELR=after`). xlt implements `wfi` as a no-op
(`xlt/qemu/p2/NOTES.md:84`: "WFI/WFE do not yet block"), so the IRQ lands later: the IRQ is taken
inside the following print loop with `ELR` at `0x4008…1e58`, not `after`. The check is therefore a
known limitation of the P2.3 engine, accepted for this milestone and flagged as F2 (medium) for
P2.4; it does not change the P2.3 oracle, which only needs the interrupt to be delivered while the
guest spins on a condition.

## 6. Regressions

| Check | Result |
| --- | --- |
| `XLT_TCG_QEMU=<t9> XLT_XLT_QEMU=<t30> xlt/qemu/p2/run.sh` | PASS: p2-mmu 259 B, semihost 19 B, exc 419 B, irq 316 B all identical |
| direct P2.1 mmu / P2.2 exc / P2.3 irq | P2.1 259 B sha `53c45c14…`, P2.2 419 B sha `b9eef314…`, P2.3 316 B sha `f1c4aa21…`, all identical TCG/xlt |
| `QEMU=<t30> xlt/qemu/p1/run.sh` | PASS: fixture1/fixture2/qemu-smoke identical twice; 4 failure paths rc 1 |
| semihost direct | both engines print `xlt-p2-semihost-ok` (TCG's semihosting SYS_EXIT returns status 1, the documented path) |
| `make -C xlt test` | 481 + 26 checks pass |
| `xlt/bench/run.sh` | exit 0, 5/5 checksums, total 8.94x (TCG 435,501,006 ticks/6968.01 ms vs xlt 48,676,034/778.81 ms; per test 1.87/48.33/9.37/9.69/1.19x) |
| `-M xlt` without `-accel xlt` | rc 1, `qemu-system-aarch64: -M xlt requires -accel xlt` |
| `-M virt -accel xlt` | rc 1, `-accel xlt is only supported by -M xlt` (+ generic init failure) |
| no `-kernel` | rc 1, `xlt: -kernel <elf> is required` |

The bench total varies with host load (8.94x here; 9.68-10.04x in earlier runs) but never
approaches the 1.5x floor, and the checksums are the contract.

## 7. Gates

| Gate | Result |
| --- | --- |
| provenance-check | clean, 573 tracked files |
| check-links | 57 problems over 406 refs — the pre-existing set; zero from xlt/ or the new report |
| check-spdx | 59 of 145 unlabelled — unchanged count, no xlt files |
| clang-format (`--dry-run --Werror`, snapshot xlt/src + tests) | clean |
| `bash -n` on `xlt/qemu/build-xlt.sh`, `xlt/qemu/p2/run.sh` | clean |

## 8. Docs consistency

* `xlt/qemu/p2/NOTES.md:115-128` describes the GICR/ICC/IRQ model and the WAKER quirk; the oracle
  behaviour matches. `NOTES.md:84` accurately discloses that WFI/WFE do not block.
* `xlt/qemu/p2/ARM-DETAILS.md:633,649-651` documents `GICR_WAKER` (`ProcessorSleep[1]`) and says a
  guest writes 0 and polls `ChildrenAsleep`; the engine does exactly that. `ARM-DETAILS.md:681`
  calls ICC_HPPIR1 the "highest priority pending INTID" (no PMR qualifier), consistent with TCG and
  inconsistent with the engine's PMR filtering (F1).
* `docs/xlt-translator.md:374-381` documents the ICC register set and that HPPIR1 reports the
  highest pending INTID without acknowledging; the PMR-filtering behaviour (F1) is a mismatch.
* `xlt/qemu/p2/PLAN.md:125` (one redistributor, WAKER, ICC registers) and `MACHINE-SPEC.md:141`
  (redistributor and ICC modelled in the engine) match the delivered P2.3 implementation.
* `xlt/qemu/p2/PLAN.md:190` P2.3 milestone row and the docs P2.3 section (316 B oracle, SGI,
  timer) match the measured oracle.

## 9. Findings

| id | severity | item |
| --- | --- | --- |
| F1 | medium | HPPIR1 ignores PMR-blocked interrupts in xlt (`xlt/src/p2.cpp:263`) but returns the highest pending INTID on TCG. Docs (`xlt/qemu/p2/NOTES.md:125`, `docs/xlt-translator.md:381`) promise TCG behaviour. The P2.3 oracle is unaffected; fix the filter and/or wording before P2.4 firmware relies on HPPIR while masking. |
| F2 | medium | WFI/WFE do not block in xlt (`xlt/qemu/p2/NOTES.md:84`). The task's WFI-wake check cannot pass: TCG returns to the instruction after `wfi`, xlt takes the IRQ at a later instruction. Documented P2.3 limitation; a real WFI wait is desirable before P2.4's boot/idle path. |
| F3 | low | `GICR_WAKER` write-2 differs: QEMU keeps `ProcessorSleep` (`0x6`), xlt reads back `0x0` (`xlt/src/p2.cpp:474`). The documented guest sequence (write 0, poll bit 2) matches; no oracle impact. |
| F4 | carry-over | 25 `-Wpedantic` `__int128` warnings from `xlt/src/p2.cpp:1085-1103,1827-1830`; and the cosmetic `0002` blank-line-at-EOF warning. Same as in the P2.1/P2.2 reports. |

Accepted P2.3 gaps (documented, not regressions): single vCPU, one GIC cluster, GICv3 only (no
GICv2), no ITS/LPIs, no secure state, no blocking WFI/WFE; PL011 SPI 33 is wired and exercised by
the oracle's `sgi`/timer path only insofar as the engine's IRQ input is concerned — virtio-mmio
SPI 48+i, PL011 RX and ITS/PL031 remain P2.4 work. The P2.4 machine-feature list from the boot
baseline (GICv3 dist/redist/ITS at `0x08000000`/`0x080A0000`/`0x08080000`, PL031 at `0x09010000`)
is *present on virt*; EDK2/XNULOADER boot with ACPI and no `-kernel`, so the accelerator's P2.4
machine must expose the same windows, but ITS/PL031 were not shown to be required for the P2.4
early-boot path.

## 10. Artifacts

| Path | Contents |
| --- | --- |
| `/tmp/xlt-verify-t30-23ab73e` | clean snapshot of `23ab73e` plus built xlt and fixtures |
| `/home/lshan/xlt/qemu-8.2.2-t30` | fresh pristine QEMU + patches (`3c9711d` -> `34424cb`) |
| `/home/lshan/xlt/qemu-8.2.2-t30-build` | QEMU build (binary sha `564c73dc…`) |
| `/home/lshan/xlt/t30-libxlt` | PIC `libxlt.a` from the snapshot |
| `/tmp/qemu-t30-{configure,build}.log`, `/tmp/t30/p2-run.log`, `/tmp/t30/p1-run.log` | build and suite logs |
| `/tmp/t30-scratch/edge1` | DAIF/priority/EOI/WFI/WAKER probe (`3038562a…`) |
| `/tmp/t30-scratch/edge2` | EL0 IRQ fixture (`6db673c6…`) |
| `/tmp/t30-bench.log`, `/tmp/t30/*.out` | benchmark and oracle captures |

No repository file was modified by this task except this report (untracked; commit owner is the
docs/commit task). The in-repo oracle and all fixtures were only read and rebuilt.
