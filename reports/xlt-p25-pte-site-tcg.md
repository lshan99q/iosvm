# t319 — PTE-site TCG ground truth: BLOCKED by site mismatch

Task: t319 (exp), 2026-12-09. Goal was a TCG sample at the
`_pmap_enter_pte` LDAXR/STLXR site (`0xfffffff00743f1cc` / `0xfffffff00743f1d8`)
for comparison with code5's t318 xlt log. The cited PC is **not** the PTE
atomic site in either 7G kernel image; this report documents the mismatch and
what the real sites are.

## TL;DR

1. There are two different 23.8/19.6 MB "7G" kernels in play:
   - `g65fcd7e7-dirty`, UUID `93A4B0CB-8DC7-3C72-8FBB-6D22E659676B`, loaded by
     the 19.9 MB FDT payload at `0xF0000000` (`p2-fixtures/boot/images/payload.bin`).
     **This is the kernel xlt's 7G runs actually execute** (t313 serial).
     `_pmap_enter_pte = 0xfffffff00743e3c8`; its PTE atomic is
     **`casal x9,x19,[x22]` at `0xfffffff00743e4b8`** — there is no LDAXR/STLXR.
   - `ga392acad-dirty`, UUID `9A657C54-D05C-3C36-A44E-B42E9B2F3E84`, the
     25.6 MB payload inside the t133 ESP. `_pmap_enter_pte = 0xfffffff00743e680`;
     LDAXR at `0xfffffff00743e76c`, STLXR at `0xfffffff00743e778`.
2. The task's VAs `0xfffffff00743f1cc` / `…f1d8` are **not** LDAXR/STLXR in
   either binary:
   - 9A65 kernel: inside `_pmap_find_pa_internal` (`b.eq` at `f1cc`, `bl` at `f1d8`).
   - 93A4 kernel: inside `_pmap_find_phys_nofault` (`nop` at `f1cc`, `ldr w8` at `f1d8`).
3. TCG hbreaks on the *real* atomic sites produced **zero hits during a full
   7G boot**, while `_pmap_enter_pte` entry was hit repeatedly (5+ times):
   the atomic-update path is not taken in these boots. A TCG "valid PTE at the
   LDAXR site" sample therefore cannot be produced from these images as-is.

## What was run

QEMU: pristine `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`,
`-M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 7G -net none`,
pflash `p2-fixtures/boot/images/efi64.fd` + fresh `vars-base.fd`, ESP
`/data2/xlt-work/t133/esp`, `-display none -monitor none -no-reboot
-serial file:… -gdb tcp::1234 -S`, payload via `-device loader,…`.

Runs and results (all logs under `/data3/xlt-logs/t319/`):

| run | payload at 0xF0000000 | kernel verified | breakpoint | result |
|---|---|---|---|---|
| run2 | t133 ESP payload (25.6 MB) | `ga392acad` | `0x743e770` (after LDAXR, x22 aligned) | **0 hits**, boot to END OF LOG |
| run3 | t133 ESP payload | `ga392acad` | entry `0x743e680` ×3 + sites | entry hit (x0=0xfffffff007bb7238, x22=0x26f57); sites not reached |
| run4 | t133 ESP payload | `ga392acad` | `0x743e76c` (LDAXR) | **0 hits** |
| run5 | p2-fixtures payload (19.9 MB) | `g65fcd7e7` | `0x743e4b8` (CASAL, x22 aligned) | **0 hits** |
| run6 | p2-fixtures payload | `g65fcd7e7` | entry `0x743e3c8` ×5 + CASAL | entry hit 5× (x0=0xfffffff007bb3638, x22=0x26f58…); CASAL not reached |

`x22` at the entry hits is a small counter (`0x26f57…`), not a page-table
pointer, so the early hits are not the interesting calls either.

## Disassembly evidence

7G kernel actually run by xlt (93A4, `g65fcd7e7`):

```
fffffff00743e4b0: ldr  x8, [x23]
fffffff00743e4b4: mov  x9, x8
fffffff00743e4b8: casal x9, x19, [x22]     ; PTE CAS (LSE), no ldaxr/stlxr
fffffff00743e4bc: str  x9, [x23]
fffffff00743e4c0: cmp  x9, x8
```

ESP payload kernel (9A65, `ga392acad`):

```
fffffff00743e768: ldr   x9, [x23]
fffffff00743e76c: ldaxr x8, [x22]
fffffff00743e770: cmp   x8, x9
fffffff00743e778: stlxr w10, x19, [x22]
```

Cited VAs:
- 9A65: `0x743f1cc` = `b.eq` inside `_pmap_find_pa_internal+0x2c`;
  `0x743f1d8` = `bl _lck_rw_lock_shared`.
- 93A4: `0x743f1cc` = `nop` in `_pmap_find_phys_nofault`;
  `0x743f1d8` = `ldr w8, [x8, #0x118]`.

## Why the LDAXR sample is unavailable

- The 93A4 kernel (what xlt runs) has no LDAXR/STLXR in `_pmap_enter_pte` at
  all; its PTE update is a single `casal`.
- In the 9A65 kernel both the LDAXR/STLXR site and the CASAL-free path exist,
  but a full 7G boot never executed the LDAXR site (0 hits) even though
  `_pmap_enter_pte` entry ran. The same holds for the CASAL site in a full
  93A4 boot (0 hits). So even at the real atomic PCs the guest does not
  exercise the update path in this workload/boot configuration.

## Recommendation (to code5 / captain)

1. Confirm the kernel image and symbol base t318 used: a PC of
   `0xfffffff00743f1cc` cannot be `_pmap_enter_pte` LDAXR in either 7G image;
   it lands in `_pmap_find_pa_internal` / `_pmap_find_phys_nofault`. Likely a
   symbolization/base error or an offset from a different build.
2. If t318's xlt log truly shows `ldaxr` at that PC, capture the xlt-side
   `pc`/symbolization and the image hash (UUID) so the matching kernel can be
   pinned down; then re-scope t319 against that image.
3. For the 93A4 kernel (the one xlt 7G runs), the PTE CAS oracle is
   `0xfffffff00743e4b8` (`casal x9,x19,[x22]`), not LDAXR/STLXR; a meaningful
   TCG sample additionally needs a boot that actually executes the CAS path
   (not observed here).

## Artifacts

- `/data3/xlt-logs/t319/{run2,run3,run4,run5,run6}/` — serial, gdb output,
  qemu logs; gdb scripts `ldaxr.cmd`, `ldaxr2.cmd`, `site.cmd`, `cas.cmd`,
  `entry.cmd`.
- Extracted kernels: `kernel-payload.macho` (93A4/g65fcd7e7, sha
  `7b8441fbb7fd5d54b766…`), `kernel-esp.macho` (9A65/ga392acad).
- No repo source changes; report only.
