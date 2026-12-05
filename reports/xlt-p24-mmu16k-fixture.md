# XNU TTBR1 translation fixture: TG1=2 is 4 KiB, not 16 KiB

Status: oracle delivered for the **actual** XNU TTBR1 configuration; the
"16 KiB TTBR1" premise from t136 is corrected here.

## Summary

t136 read TCR_EL1 `0x22A51A251A` at the XNU kernel trampoline and decoded
TTBR1 as a 16 KiB granule (TG1=2). That decode used the TG0 encoding table.
For TCR_EL1.TG1 the Arm ARM encodings are 0b01=16 KiB, 0b10=4 KiB,
0b11=64 KiB; QEMU implements the same mapping in
`target/arm/helper.c:tg1_to_gran_size` (case 1 -> Gran16K, case 2 -> Gran4K).
Therefore **TG1=2 means a 4 KiB TTBR1 granule**, and this XNU image uses
4 KiB translation in both regions (T0SZ=T1SZ=26, IPS=2, MAIR 0xFFBB4400).

Consequences:
- No 16 KiB TTBR1 granule support is needed for this boot. The engine's
  existing 4 KiB LPAE walk plus TTBR1 selection/high-VA delta
  `0xFFFFFFEF10000000` is the path to verify.
- The 16 KiB zeroed block in the XNU trampoline is page zeroing, not a
  translation-table granule.
- t136's report line "TG0=0 (4K), TG1=2 (16K)" should be read as
  "TG0=0b00 (4K), TG1=0b10 (4K)".

Evidence (QEMU 8.2.2 + pristine `qemu-system-aarch64`):
- An all-valid 4K-indexed TTBR1 probe (marker pages indexed by
  `(VA>>12)&0x1FF`) returns marker **0x1FC** for the fixture's high data VA,
  i.e. QEMU walks TTBR1 with 4 KiB L3 indexing under this TCR.
- A 16 KiB-table variant faults (level 1/3) because the index mask and
  granule do not match the programmed TCR.

## Fixture

In-repo sources (SPDX, built by `build.sh`):

- `xlt/tests/fixtures/p2/mmu16k/start.S` — entry, BSS zero, `bl main`,
  PSCI SYSTEM_OFF, vector table (current-EL SPx sync slot -> fault handler).
- `xlt/tests/fixtures/p2/mmu16k/link.ld` — base 0x40080000, 4 KiB-aligned
  sections, `.text.high2` for the second high-VA code page, 1 MiB stack.
- `xlt/tests/fixtures/p2/mmu16k/mmu16k.c` — tables and tests.
- `xlt/tests/fixtures/p2/mmu16k/build.sh` — clang `--target=aarch64-unknown-elf
  -O2 -ffreestanding -nostdlib -fno-pic -fno-stack-protector
  -mgeneral-regs-only -mno-outline-atomics -fno-asynchronous-unwind-tables
  -fuse-ld=lld -Wl,-T,link.ld -Wl,--build-id=none`.
- `xlt/tests/fixtures/p2/mmu16k/README.md` — design and oracle command.

Geometry (TCR `0x22A51A251A`, 38-bit VA):
- TTBR0: one 4 KiB L1 table with 1 GiB blocks for PA 0x0 (devices) and
  0x40000000 (RAM).
- TTBR1: 4 KiB tables. HIGH_BASE `0xFFFFFFF007400000` -> L1 index 0xC0
  (bits 37:30 for a 38-bit VA), L2 index 0x3A, L3 index 0x00; 512 pages of
  4 KiB mapping PA 0x40080000. Data page index 0x1FC with `AP=RW,XN`;
  code pages `AP=RO,XN=0`.
- 32 MiB L2 block: `0xFFFFFFF080000000` -> L1 0xC2/L2 0x00, PA 0x48000000
  with XN.
- Unmapped high VA: `0xFFFFFFF007480000` (L3 0x80) -> level-3 translation
  fault.
- MAIR `0xFFBB4400`; SCTLR M|C|I (`0x30C5183D`).

## Oracle

Command (same as the task's `-cpu cortex-a76` command; run from the repo
root after `xlt/tests/fixtures/p2/mmu16k/build.sh`):

```
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 \
  -accel tcg -m 512M -kernel xlt/build/fixtures/p2/mmu16k.elf \
  -display none -monitor none -no-reboot -serial stdio
```

Artifacts:
- ELF: 87,664 B, sha256 `67c4cbec6e0bd8e0ff794503dcb805de5bea7d79f7e6bde17e0d39dd9fe2d453`,
  entry 0x40080000 (`llvm-readelf-18 -h`).
- Three independent runs, byte-identical stdout:
  **470 B, sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`**.
- Raw logs: `/data3/xlt-logs/t138/` (`serial-a76-4k-final-{1,2,3}.log`, plus
  `serial-a76-4k-fix-*.log` from the pre-fix run).

Expected stdout (exact):

```
mmu4k-start
mmu-on tcr=0x00000022a51a251a ttbr0=0x0000000040086000 ttbr1=0x0000000040088000 mair=0x00000000ffbb4400 sctlr=0x0000000030c5183d
high-page: va=0xfffffff0075fc000 val=0x1122334455667788 low=0x1122334455667788
high-call: pc=0xfffffff007402740 ret=0xfeedfacecafe884c
l2block: va=0xfffffff080000000 val=0xabc0000000000def
fault-now
fault: esr=0x0000000096000007 far=0xfffffff007480000 elr=0x000000004008256c ec=0x0000000000000025 iss=0x0000000000000007
mmu4k-ok
```

Notes:
- TTBR0/TTBR1 bases depend on the binary layout; the values above are from
  the recorded ELF and are stable for it. A rebuilt ELF changes
  `ttbr0`/`ttbr1` (and possibly `elr`), so hash after rebuild.
- The fault prints once and then PSCI SYSTEM_OFF; exit status 0.

## xlt engine parity (t135/t139)

`xlt run xlt/build/fixtures/p2/mmu16k.elf` (with the TTBR1/T1SZ fix) produced
the same 470-byte stdout as TCG:

```
sha256 3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198
```

The engine now selects `T1SZ`/`T0SZ` per TTBR, computes the start level from
the corresponding `va_bits`, and masks the starting-level index to
`min(9, va_bits - shift)`. This fixes the 0xC0-vs-0x1C0 L1 index bug.

## What the engine must match

- TCR_EL1 0x22A51A251A: T0SZ=26, TG0=0b00 (4 KiB), T1SZ=26, TG1=0b10
  (4 KiB), IPS=2 (40-bit PA), ASID=2.
- TTBR0 identity blocks at 0x0/0x40000000; TTBR1 4 KiB tables at L1/L2/L3
  shifts 30/21/12 near the high VA.
- High-VA store/load and a high-VA call across two 4 KiB pages must return
  the values in the expected stdout; the 32 MiB L2 block must alias
  PA 0x48000000; the unmapped VA must take a level-3 translation fault with
  ESR 0x96000007 and FAR 0xFFFFFFF007480000 (not a data abort from a bad
  stage-1 attribute).
- No 16 KiB-granule page-table walk is exercised by this XNU image.

## Gates and artifacts

- `python3 tools/provenance-check.py --root .` -> clean (630 tracked files).
- `python3 tools/check-links.py` -> 57 pre-existing problems over 415 refs
  (same as main; none in this report).
- Scratch/probes: `/data2/xlt-work/t138/`
  (`probe2.c`, `probe4k.c`, `mmu16k.c` variants, `serial-*.log`).
