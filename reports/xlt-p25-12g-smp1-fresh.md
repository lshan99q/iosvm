# xlt 12G `-smp 1` re-run with a fresh QEMU at `6272919`

Task: t311 (verification, scratch-only; no repository code changes). Follows t309, which
reported `uaddlp` unsupported from a QEMU built on the old t298 tree.

## Answer in one paragraph

A fresh QEMU built at **`6272919`** does implement `UADDLP` (probe passes; the 12G run no longer
prints "unsupported"), **but it does not reach launchd**: with the new "surface the first fault"
behaviour it halts on the first nested kernel exception, reproducibly at
`_skmem_sysctl_init+0x18` (`str w8,[x0]`, bad pointer from `_skmem_get_sysctls_obj`), rc=70 after
68–75 s. The same halt occurs on a **7G `-smp 1` control**, so this is a fresh-engine / first-fault
surfacing issue, **not a 12G-specific stop**. t309's hardware conclusion stands (no 12G
memory/APFS blocker up to the old adler32 point); its `uaddlp` line was indeed a stale-QEMU
artifact, now replaced by an earlier real stop.

## Build identity (HEAD `6272919`)

Local checkout was at `60697a3` (docs), i.e. behind the captain's HEAD, so the build used a clean
`git archive` of the fetched commit (no shared-worktree contamination):

- `git fetch origin feat/xlt-translator` → `FETCH_HEAD` = `6272919 fix(xlt): surface the first
  fault and steady the secondary-vCPU clocks`; archived to `/data3/xlt-work/t311/verify` (866 files).
- `make -C xlt -j8`: **23.7 s**, 187 `warning:` lines, **0 non-LLVM**; `xlt/build/xlt`
  16,456,584 B sha256 `ee47e9bd75361439a66e0e7af690f52e48bba2d5aab2972fd1308433d684d00c`.
- Fresh QEMU: pristine `qemu-8.2.2` copied to `/data3/xlt-work/t311/qemu/`, then
  `QEMU_WORK_DIR=/data3/xlt-work/t311/qemu QEMU_JOBS=16 ./xlt/qemu/build-xlt.sh` — **1971/1971
  targets, rc 0**, binary
  `/data3/xlt-work/t311/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  sha256 `063c5ea58587d25f8f7685bc26792b8ceea58f38ea4ecfd2fe5fe9b3fa072c7b`.
- Old t309 QEMU for comparison: `/data3/xlt-work/t298/qemu/...` sha256 `3aa7679e…`; its tree
  (`823aad7`) has **0 occurrences of `UADDLP` in `xlt/src/decode.cpp`**, confirming t309 used a
  stale engine.
- `uaddlp` smoke on the fresh CLI: `/data3/xlt-work/t302/uaddlp/uaddlp.elf` sha `3ca6654b…`,
  `xlt run` rc 0, `insns=7`, no "unsupported instruction".

## Runs (fresh QEMU, explicit path)

`/data3/xlt-work/t311/boot12g-capture-smp1.sh` (t308 harness copy: `-smp 1`, full-ladder loop,
`ps`-based single-instance guard, `wait || rc` capture), `QEMU_XLT=/data3/xlt-work/t311/qemu/...`.

| run | out dir | result | wall | serial | sha256 | end |
|---|---|---|---|---|---|---|
| 12G `-smp 1` #1 | `xlt-12g-smp1` | rc **70** | +71 s | 7,980 B | `ae1083f329459e72de53b44716af66270096b7e6ff56958a36634ab69f965bd7` | nested exception |
| 12G `-smp 1` #2 | `xlt-12g-smp1b` | rc **70** | +75 s | 7,980 B | `fc823e651373f3e6591606ecced39f8dc8a0264dc5b04ff051c60fd1cd6445d6` | nested exception |
| 7G `-smp 1` control | `7g-fresh-smp1` | rc **70** | 68.5 s | 7,983 B | `f3614d1628b6f1897a89a32bcf406f612c7bd6ec86e6981fb97c3567aada5f19` | nested exception |

Host load 8.55/7.82 (12G) and low for the 7G control; single instance, fresh 12G image from
pristine APFS (`3c5c5300…`) in all 12G runs.

Common markers before the stop: loader +40/+42 s, Darwin, `MAC Framework successfully
initialized`, `mcache: 1 CPU(s)`, `dlil_init … scheduled at least once` — **no `BSD root: md0`,
no launchd exec**. Screendumps: t000 640×480, t030 800×600, t060 1125×2436 black.

## The new stop

`qemu.err` in all three runs:

```
xlt: nested exception cpu=0 ec=25 iss=46|47 pc=fffffff0076f76c8 far=<varies> \
     vbar=fffffff007459000 sctlr=3454593d elr=<varies> sp=fffffff…bc10 halted
```

- `ec=0x25` = data abort taken from the same EL (EL1); `iss` 0x46/0x47 → DFSC 6/7 (translation
  fault, level 2/3).
- `pc=0xfffffff0076f76c8` = `_skmem_sysctl_init + 0x18`. Disassembly (from
  `/data3/xlt-logs/t264/kernel.macho`):
  ```
  0x76f76bc: bl  _skmem_get_sysctls_obj
  0x76f76c0: cbz x0, 0x76f76c8+0x658
  0x76f76c4: mov w8, #3
  0x76f76c8: str w8, [x0]        <-- fault
  ```
  i.e. `_skmem_get_sysctls_obj()` returned a non-null but **unmapped pointer**, and the store to
  `[x0]` takes the fault.
- Varying `far`/`elr` across runs (`0xfffffff843584000` / `0xfffffff24c000000` /
  `0xfffffff2f401c000`; `elr` = `_os_ref_release_barrier_internal` or
  `_ml_set_interrupts_enabled_with_debug+0x50`) shows the pointer/derivation is run-dependent,
  while the faulting PC is fixed.
- The engine labels it **nested**: the data abort arrives while another exception is being
  delivered. `6272919` is exactly the commit that surfaces the first fault and halts (rc 70), so
  the fresh build turns what older engines silently continued past into this stop. The old
  `823aad7`/t298 engine had no `UADDLP` and died later at `_adler32_arm_neon+0x130`; it never
  reported this skmem fault.

## Comparison

| engine | 7G `-smp 1` | 12G `-smp 1` |
|---|---|---|
| old t298 `823aad7` (t309/t300) | launchd `errno 8` panic, 34,530 B (t300) | `errno`-free, dies at `uaddlp` in `_adler32_arm_neon`, 9,284 B (t309) |
| fresh `6272919` (t311) | nested exception at `_skmem_sysctl_init+0x18`, 7,983 B | same stop, 7,980 B (2/2) |

So after fixing the stale-QEMU issue, the first blocker on the 12G `-smp 1` ladder is this early
`_skmem_sysctl_init` fault (present on 7G too), not UADDLP and not 12G memory/APFS.

## Next steps for code5/t298

1. Dump `x0` and the caller chain at the skmem fault (gdbstub break at the data-abort vector and at
   `_skmem_get_sysctls_obj`); compare with TCG where the same boot reaches HomeScreen.
2. Check the translation of `_skmem_get_sysctls_obj` and its callers (pointer/atomics/refcount
   paths), and whether this is the known exception-delivery corruption (ELR/vector/SPSel) leaking
   into a fault path rather than a genuine guest bug — TCG does not fault here.
3. Re-run this exact fresh-QEMU 12G `-smp 1` recipe after the fix; only then move to the `-smp 4`
   SMP ladder (t305/t307's `DebuggerXCall`/PSCI stop is a later blocker).

## Artifacts

`/data3/xlt-logs/t311/`: `xlt-12g-smp1{,b}/{serial.log,markers.log,command.txt,meta.txt,qemu.err,shots/}`,
`7g-fresh-smp1/{serial.log,qemu.err,cmd.txt,result.txt}`, `xlt-build.log`, `qemu-build.log`,
`run.out`, `run-b.out`, `run7g.out`. Scripts: `/data3/xlt-work/t311/{boot12g-capture-smp1.sh,
run7g_fresh.py}`, snapshot `/data3/xlt-work/t311/verify`, QEMU `/data3/xlt-work/t311/qemu`.

## Verification of this report

- `provenance-check.py`: clean (860 tracked files).
- `check-links.py`: 60 problems / 442 references (baseline 57; this report adds no failing
  reference).
- No repository code changes; report only.
