# t321 — XLT_JIT_THRESHOLD=1 vs default on clean fc0be5c (7G)

## Question

t320 reported that `XLT_JIT_THRESHOLD=1` changed the 7G stop from a nested exception to
`load_init_program` and suspected a timing race (serial offsets 3,179 apart, free/wired 1 page
difference). This run characterized both settings on the freshly built commit
`fc0be5c` ("flush JIT page digests on TLBI and audit IRQ bank state").

## Method

- Clean snapshot: `git archive fc0be5c` → `/data3/xlt-work/t321/verify` (866 files).
- Engine build: `make -C xlt -j8`, sha256 `4a4ac723…` (187 warnings, all LLVM header notes,
  0 from project sources). Tests 33/34; the only failure is `mmio_guard_test`, which hard-codes
  `/home/lshan/xlt/qemu-8.2.2-xlt-build` and therefore cannot find this out-of-tree QEMU.
- QEMU: from pristine `qemu-8.2.2` + repo patches + t198 `dtc` (with `meson.build`/`libfdt`),
  `/data3/xlt-work/t321/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  (117,930,928 B), `-M xlt`.
- Guest: 7G, smp 1/4, debug `p2-fixtures/boot/images/efi64.fd`, fresh vars,
  ESP `/data2/xlt-work/t133/esp`, payload `p2-fixtures/boot/images/payload.bin` at 0xF0000000
  (same image used in t313/t315/t318/t319; kernel UUID 93A4).
- Runner `/data3/xlt-work/t321/run7g_t321.py` (fresh vars per attempt, 300 s budget,
  serial/QMP/screenshots/stderr in `/data3/xlt-logs/t321/<tag>/`).
- Engine defaults (`xlt/src/libxlt.cpp:806-818`): `XLT_JIT_THRESHOLD` unset → **16**,
  `XLT_JIT_THRESHOLD=0` → 1; `XLT_HOT_THRESHOLD` 256; `XLT_CHAIN_BUDGET` 64.

## Runs

| tag | smp | XLT_JIT_THRESHOLD | rc | wall | serial | sha256 |
|---|---|---|---|---|---|---|
| th1-smp1-a | 1 | 1 | 0 | 168.8 s | 34,905 | `89e53f76…` |
| th1-smp1-b | 1 | 1 | 0 | 169.0 s | 34,903 | `292fc4ac…` |
| th1-smp4-a | 4 | 1 | 0 | 188.7 s | 33,556 | `9117925…` |
| th1-smp4-b | 4 | 1 | 70 (timeout) | 300.2 s | 13,717 | `eef8502…` |
| def-smp1-a | 1 | unset (16) | 0 | 105.2 s | 34,569 | `5011db55…` |
| def-smp4-a | 4 | unset (16) | 70 (timeout) | 300.1 s | 8,292 | `d85b17c6…` |

All smp1 runs and th1-smp4-a reach `launchd` → `hakios: exec pid=1` → `errno 8` →
`panic … Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161` and end at
`== END OF LOG ==`.

## Markers (th1-smp1-a vs TCG 7G reference)

| marker | xlt th1-smp1-a | TCG (t319 run6, g65fcd7e7) |
|---|---|---|
| MAC Framework | 7,420 B | 7,386 B |
| BSD root md0 | 8,201 B | 8,234 B |
| launchd attempt | 8,442 B | 8,407 B |
| hakios exec | 8,716 B | 8,489 B |
| errno 8 | 9,103 B | 8,647 B |
| panic kern_exec.c:7161 | 9,160 B (caller 0xfffffff007831858) | 8,704 B (same) |
| END OF LOG | 34,380 B / 508 lines | 32,974 B / 495 lines |

TCG itself does **not** reach libSystem on this payload; it dies at the same launchd exec
`errno 8`. The xlt run therefore reaches the same guest-level failure, not a different one.
The raw serial differs from byte 2,056 only because xlt prints an extra
`display 1125 x 2436 at 1fb5f9000` line (TCG has no display).

## Timing race

- th1-smp1-a vs th1-smp1-b: first differing byte **3,178** —
  `pmap_startup() init/release time: 463166` vs `449782 microsec`.
- th1-smp1-a vs def-smp1-a: first differing byte **3,178** as well
  (`463166` vs `429075`), then
  `vm_page_bootstrap: 108350 free / 159938 wired` vs `108351 free / 159937 wired`
  — exactly the 1-page variance t320 saw; later the VM zone layout lines reorder
  (`zone_meta`/`io_submap`…).
- Everything before 3,178 B is byte-identical across all three smp1 runs, including the
  EDK2 boot and the first kernel lines. The `XLT_JIT_THRESHOLD` value does not change the
  guest code path; both groups converge to the same launchd panic and differ only in the
  timing-sensitive VM layout lines.

## Conclusion

1. On `fc0be5c`, **the default threshold (16) and th=1 both reach the TCG-level failure**
   (`launchd` exec `errno 8` panic). t320's "fault vs crossing" split is reproduced as a
   1-page timing race at `pmap_startup`, not as a code-path difference.
2. TCG 7G reference stops at the same launchd exec failure; xlt now matches it at the guest
   level. Remaining differences are timing/layout (free/wired ±1 page), the extra fabricated
   display line, and wall time (xlt 105–169 s vs TCG 16 s).
3. smp4 remains unstable: 1 of 3 runs reached the panic; th1-smp4-b timed out at
   `pc 0xfffffff0072f581c esr 0x96000005 far 0x3130333637000000` with PSCI
   `cpu 1 did not stop`, def-smp4-a timed out at the `lo0` legacy-TX message.
   This is a separate SMP blocker, not a threshold effect.
4. Test-suite caveat: `mmio_guard_test` passes only with an in-tree QEMU path; out-of-tree
   builds fail that test for environment reasons. 33/34 is expected for this snapshot.

## Artifacts

- `/data3/xlt-logs/t321/` — serial, qemu.err, QMP log, screenshots per run; `matrix.log`.
- `/data3/xlt-work/t321/` — snapshot build, QEMU, runner, matrix script.
- No repo changes; report only.
