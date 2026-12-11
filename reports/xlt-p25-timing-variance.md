# t323 — TCG vs xlt early-boot determinism (the one-page variance)

## Question

t320 observed two runs of the same xlt binary diverging at serial offset 3,179, with
`vm_page_bootstrap` free/wired differing by exactly 1 page. This task checks whether that is
normal variance (TCG also has it) or xlt-specific IRQ-timing noise.

## Method

- TCG: pristine `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`,
  `-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 7G -accel tcg,tb-size=384`,
  debug pflash `efi64.fd`, fresh `vars-base.fd` copy, ESP `/data2/xlt-work/t133/esp`,
  payload `boot/images/payload.bin` @0xF0000000. Runner
  `/data3/xlt-work/t323/tcg7g.py`; logs `/data3/xlt-logs/t323/tcg-{1,2,3}/`.
- xlt: t321 fresh build at `fc0be5c` (xlt sha `4a4ac723…`, QEMU `117,930,928 B`),
  `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, same pflash/ESP/payload,
  `XLT_JIT_THRESHOLD=1`, runner `/data3/xlt-work/t321/run7g_t321.py`.
  New runs `th1-smp1-c/d/e/f`; `th1-smp1-a/b` and `def-smp1-a` are the t321 runs on the same
  build (symlinked under `/data3/xlt-logs/t323/`, originals in `/data3/xlt-logs/t321/`).

## Results

### TCG (3 runs, same command)

| run | rc | wall | serial | pmap_startup (us) | free / wired pages | zone_meta base |
|---|---|---|---|---|---|---|
| tcg-1 | 0 | 17.00 s | 33,633 B | 76,295 | 110,393 / 159,943 | 0xfffffff314288000 |
| tcg-2 | 0 | 15.75 s | 33,646 B | 28,265 | 110,393 / 159,943 | 0xfffffff1d2000000 |
| tcg-3 | 0 | 15.85 s | 33,505 B | 31,478 | 110,393 / 159,943 | 0xfffffff1c2000000 |

- First byte difference in the first 4 KB: **3,143** for every pair — the
  `pmap_startup() init/release time` digits.
- `vm_page_bootstrap` free/wired is **identical in 3/3** (110,393 / 159,943).
- VM zone addresses and other timing lines still vary run to run (324–353 differing lines
  between TCG runs), so TCG is **not byte-identical**, but its page accounting is stable.

### xlt `XLT_JIT_THRESHOLD=1`, 7G smp1

| run | rc | wall | serial | pmap (us) | free / wired pages |
|---|---|---|---|---|---|
| th1-smp1-a | 0 | 168.8 s | 34,905 B | 463,166 | 108,350 / 159,938 |
| th1-smp1-b | 0 | 169.0 s | 34,903 B | 449,782 | 108,350 / 159,938 |
| th1-smp1-c | 0 | 170.2 s | 34,940 B | 443,410 | 108,351 / 159,937 |
| th1-smp1-d | 0 | 172.5 s | 34,952 B | 457,264 | 108,351 / 159,937 |
| th1-smp1-e | 0 | 168.4 s | 34,516 B | 433,362 | 108,351 / 159,937 |
| th1-smp1-f | 0 | 172.3 s | 34,950 B | 446,949 | 108,350 / 159,938 |
| def-smp1-a (threshold 16) | 0 | 105.2 s | 34,569 B | 429,075 | 108,351 / 159,937 |

- All 7 smp1 runs reach `launchd` → `hakios: exec pid=1` → `errno 8` →
  `panic … @kern_exec.c:7161` (caller 0xfffffff007831858). **0/7 hit the t320 nested-fault stop**;
  the fault group is not reproducible on `fc0be5c` with this recipe.
- First 4 KB byte difference in every pair is **3,178/3,179** — again the
  `pmap_startup` microseconds.
- `vm_page_bootstrap` splits into exactly two groups, one page apart:
  - 108,350 free / 159,938 wired: a, b, f (3/7)
  - 108,351 free / 159,937 wired: c, d, e, def (4/7)
- No other early line differs *before* the free/wired line. After it, the VM zone ordering
  and base addresses diverge, e.g. `zone_meta` at 0xfffffff1d8000000 (a) vs
  0xfffffff1b4000000 (c), followed by different zone orders (`bsd_pageable` vs
  `gIOKitPageableFixed3`, `io_submap`, …) and different later timing lines.

### What differs between the two xlt page-count groups

The observable difference starts at `vm_page_bootstrap`: 1 page moves between free and wired.
Everything before that line is byte-identical (EDK2 boot, loader, kernel early init through
`pmap_startup`). Serial has no IRQ log line (IRQ logging is in `XLT_IRQ_LIFE`/qemu.err, not serial), so
there is no IRQ-specific kernel text line to point at; the nearest observable is the
`pmap_startup` time and the free/wired count, immediately followed by allocator-chosen VM zone
bases. The 1 page is consistent with one allocation/free happening before `pmap_startup`
completes (e.g. an interrupt-time allocation path).

## Conclusion

1. **TCG has timing variance but stable page accounting** (3/3 identical free/wired;
   first diff only in `pmap_startup` microseconds at offset 3,143).
2. **xlt has the same timing variance plus a 1-page free/wired split** (3 vs 4 runs on this
   build), first diff at 3,178/3,179. Since TCG does not show a page-count change in 3 runs,
   the 1-page split is most likely xlt-side timing noise (IRQ/allocation ordering), not a
   normal TCG-level variance — but it is 1/108,350 pages (0.0009 %) and does not select a
   different code path.
3. The previous "fault group" (t320) is **not reproducible in 7/7 smp1 runs** on `fc0be5c`;
   both 1-page groups cross to the TCG-level launchd `errno 8` panic. If code2 needs the fault
   group for comparison, it should capture a faulting run with `XLT_IRQ_LIFE`/periodic stats;
   the serial alone does not expose it.
4. No repository changes; logs under `/data3/xlt-logs/t323/` (TCG runs, symlinks to t321 xlt
   runs) and `/data3/xlt-logs/t321/`.

## Artifacts

- `/data3/xlt-logs/t323/{tcg-1,tcg-2,tcg-3}/` — TCG serial, qemu.err, vars.
- `/data3/xlt-logs/t321/{th1-smp1-a,b,c,d,e,f,def-smp1-a}/` — xlt runs (c–f new for t323).
- Runner scripts `/data3/xlt-work/t323/tcg7g.py`, `/data3/xlt-work/t321/run7g_t321.py`.
