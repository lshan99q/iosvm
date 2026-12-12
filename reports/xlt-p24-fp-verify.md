# P2.4 verification: scalar FP/SIMD register accesses (commit 1b4d96a)

Independent verification of `1b4d96a7e874ba2d1c4d2f3f30efe4787b2f05c3`
("feat(xlt): add scalar FP/SIMD register accesses") from a clean `git archive`
snapshot. The shared worktree also contains code's `M xlt/src/p2.cpp`
(console handoff, t93); none of it was used here.

**Verdict:** PASS for the commit scope (build, scalar FP/SIMD semantics, q
regression, P1/P2 parity, bench, failure paths). **FAIL for the P2.4 boot
gate:** the DEBUG firmware advances to 24,866 B and stops after the console
clear sequence, before `BdsDxe:`'s text banner / `UEFI Interactive Shell` /
`Shell>`; XNULOADER is not reached. Code's 24,866 B figure is reproduced
exactly at 2G.

## 1. Snapshot and patches

- `git archive 1b4d96a | tar -x -C /home/lshan/xlt/t89-verify` -> 610 files.
- Patches: `0001-accel-add-xlt-accelerator.patch` 5,289 B sha256
  `8494ec14dc6f410dee3fdb36878bcebeb39ca0be17e8319ac66c7cfdc6811ab8`;
  `0002-hw-arm-add-xlt-machine.patch` 22,747 B sha256
  `82f760b54a6fe08ddcd399650e33e263317c19ab2d68dd001e49dc14c01f95c1`;
  README 1,136 B. Unchanged from 06d75a1.
- `make -C xlt clean && make -C xlt -j16` rc0, `xlt/build/xlt` 10,675,512 B.
  Warnings: 159 total, all from `/usr/lib/llvm-18` headers; 0 from
  `xlt/src`/`xlt/tests`.
- `make -C xlt test` rc0, 5 test binaries: decode 654 checks, exclusive 36,
  p2_idregs 66, p2_irq 35, `vector_engine_test` q load/store smoke.
- From-scratch QEMU: `QEMU_WORK_DIR=/home/lshan/xlt/t89-qemu bash
  xlt/qemu/build-xlt.sh` rc0, 1971/1971 targets, 0 warnings/0 errors.
  Binary `/home/lshan/xlt/t89-qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  112,278,544 B sha256
  `3ede966ae3d90bfe2d632ab08fb3e01458d67d8519ea461339bc86e5ce73b1b9`.
  `nm` finds `xlt_excl_active` (2 occurrences).

## 2. FP/SIMD scalar-access semantics

Fixture `/home/lshan/xlt/t89/fp/` (SPDX `start.S`, `main.c`, `link.ld`,
`build.sh`, `fp.elf`; ELF 74,984 B sha256
`aaf2d1086de97cd13620d2f879520ad0d65192b195a98234060c0f78929d2e92`):
MMU identity map (1 GiB block), GICD read to force the P2 engine, then:

| Test | Instruction | Check |
| --- | --- | --- |
| stp | `stp d8,d9,[x0,#0x68]` (16 B) | 16 bytes at 0x68/0x70 match |
| d | `ldr d2` / `str d2` | 8-byte round trip |
| s | `ldr s3` / `str s3` | 4-byte round trip |
| pre | `stp d4,d5,[x3,#16]!` | base writeback, 16 bytes |
| post | `ldp d6,d7,[x3],#16` | base writeback, 16 bytes |
| q | `stp q0,q1,[x4,#0x200]` / `ldp q0,q1,[x4,#0x200]` | 32-byte round trip |

`start.S` enables `CPACR_EL1.FPEN=3` **before** the call to C `main`: clang's
`main` prologue itself uses `stp d9,d8,[sp,#-0x70]!`, so TCG traps (EC 0x07,
ESR 0x1fe00000, ELR 0x40081018) if FPEN is still zero. This is a fixture
requirement, not an engine issue (the engine does not model FPEN traps, which
is itself worth noting for P2.5).

Results (rc0, byte-identical across **TCG**, `-M xlt -accel xlt` QEMU, and
`xlt run fp.elf` CLI; stdout sha256
`0293f3798d6ac94052c635176a40eaf48c893dc80c9174f03bb02f5ac4fba3fb`):

```
fp-start
stp=0000000000000001
d=0000000000000001
s=0000000000000001
pre=0000000000000001
post=0000000000000001
q=0000000000000001
sum=4299be5a6bed87b5
fp-ok
```

## 3. Regressions

- `XLT_TCG_QEMU=<t9> XLT_XLT_QEMU=<t89> xlt/qemu/p2/run.sh`: PASS —
  p2-mmu 259 B, p2-semihost 19 B, p2-exc 419 B, p2-irq 316 B, p2-exc-off 26 B.
- `QEMU=<t89> xlt/qemu/p1/run.sh`: PASS (3 images twice + 4 failure paths).
- `xlt/bench/run.sh --xlt <snapshot>/xlt/build/xlt`: rc0, 5/5 checksums,
  total 8.32x (TCG 368,991,198 ticks / 5,903.85 ms vs xlt 44,338,217 /
  709.41 ms; per-test 1.84x, 32.76x, 9.25x, 8.59x, 1.13x).
- Failure paths unchanged: no accel rc1 `-M xlt requires -accel xlt`;
  no drives rc1 `xlt: -kernel <elf> is required for fixture mode; provide
  -drive if=pflash firmware for EDK2`; missing ESP rc1 `Could not read
  directory /nonexistent-esp`; 2 MB pflash rc1 `device requires 67108864
  bytes, block backend provides 2097152 bytes`.
- distro firmware 60 s: serial 78 B (AAVMF banner only), rc124 — unchanged.

## 4. DEBUG ArmVirtQemu boot (the P2.4 gate)

Command (`-M xlt -accel xlt -cpu cortex-a76 -smp 1 -net none`, 64 MiB pflash
`QEMU_EFI_64M.fd` + fresh vars copy):

- **2G run, 900 s cap:** serial **24,866 B**, last line is the ANSI console
  clear sequence (`ESC[2J ESC[01;01H ESC[=3h ...`); no `Synchronous
  Exception`; stalled ~12 min after the clears. This is **exactly code's
  24,866 B**.
- **7G run, 420 s cap:** serial **24,947 B** (+81 bytes = one extra address
  hex digit in the 81 driver `Loading driver`/`add-symbol-file` lines at the
  higher RAM base); same console-clear tail, no exception.

Marker comparison with the t79 TCG ladder (offsets are line-end bytes):

| Marker | t79 TCG (12G) | t89 xlt 2G | note |
| --- | --- | --- | --- |
| `Loading DXE CORE` end | 1860 | 1860 | match |
| `HOBLIST` end | 2056 | 2055 | -1 (address width) |
| DevicePathDxe load end | n/a | 3472 | reached (t54 stopped here at 3,550 B) |
| BdsDxe.efi `Loading driver` | 14490 | 14189 | driver phase |
| `BdsDxe:` text banner end | 25118 | — | **not reached** |
| `UEFI Interactive Shell` | 25534 | — | **not reached** |
| `Shell>` end | 26403 | — | **not reached** |
| XNULOADER | n/a | — | not reached |

At the cut, the serial contains 80 `Loading driver` lines and the BdsDxe.efi
driver load, then repeatedly clears the console. The next expected output
(`BdsDxe:`/Shell banner) never appears.

### Where the boot stops

The stop is after the BdsDxe console switch: BdsDxe clears the screen
(`ESC[2J`, `ESC[=3h`) and then produces no further serial output. This points
at the console handoff / mode-set path (the same area as code's t93
`M xlt/src/p2.cpp` console work), not at FP/SIMD or the page-table walker.
No synchronous exception, no engine abort, no FP trap message in stderr.

**Gate status at 1b4d96a: NOT PASSED.** 24,866 B is reproducible (2G), the FP
blocker is gone, and the boot is far beyond 06d75a1's 3,550 B, but neither
`Shell>` nor XNULOADER is reached.

## 5. Gates

- `python3 tools/provenance-check.py --root .`: clean (612 tracked).
- `python3 tools/check-links.py`: 57 pre-existing problems over 409 refs
  (baseline unchanged).
- No source or binary changes by exp; only this report is added. The
  worktree's `M xlt/src/p2.cpp` and untracked reports are code's, not part of
  this verification.

## 6. Artifacts

- Snapshot: `/home/lshan/xlt/t89-verify`; QEMU build:
  `/home/lshan/xlt/t89-qemu`.
- FP fixture: `/home/lshan/xlt/t89/fp/`; outputs `/tmp/t89-fp-{tcg,xlt,xltq}.out`.
- Parity/bench logs: `/tmp/t89-{p2,p1,bench}.log`.
- DEBUG serials: `/home/lshan/xlt/t89/debug-xlt-2g.serial` (24,866 B),
  `/home/lshan/xlt/t89/debug-xlt.serial` (24,947 B); distro
  `/home/lshan/xlt/t89/distro.serial` (78 B).
- QEMU build log `/tmp/t89-qemu-build.log`.
