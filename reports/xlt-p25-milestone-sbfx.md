# SBFX-fix milestone verification on a clean 7G snapshot (t248)

SPDX-License-Identifier: MIT

Verified commit `b0c64867f90952490040c764f4dc2848d1512b26`
(`fix(xlt): sign-extend sbfx/sbfm fields extracted from a nonzero lsb`,
expanded from t238's triage) from a `git archive` snapshot, not the shared
worktree. Everything below is measured on that snapshot; the shared
`xlt/` tree was not used for any build or run.

## 1. Snapshot, binaries, tests

| item | value |
|---|---|
| snapshot | `git archive b0c6486` → `/data2/xlt-work/t248/verify` |
| `xlt/build/xlt` | sha256 `1afea4984404969ea481cb926bd4abc8576166373c58f37683ea24f21ba206d3` |
| `xlt/build/qemu/libxlt.a` | sha256 `72eed286fc580d6eacc5b91bd3d4af93afd76314318fe6349cded3014c1c46c2` |
| QEMU (from pristine 8.2.2 + snapshot patches, `QEMU_WORK_DIR=/data2/xlt-work/t248/qemu`) | sha256 `c3682a958fba62b10b63887e5bf6cec72f7783cebf4605e1e5b7f7068331246c` (116,493,920 B, 1971/1971 targets) |
| `make -C xlt test` | **30/30 PASS** (includes `sbfx_engine_test`) |
| xlt build warnings | 0 from `xlt/src` (LLVM headers only) |
| QEMU build | 1 unrelated warning (third-party dtc), rc 0 |

SBFX fixture rebuilt from the snapshot:
`xlt/tests/fixtures/p2/sbfx/build.sh` → ELF 66,928 B,

```
sha256 4ce3db6f10402a24de9ff0144274be9c9aa809c0233c913a2f1645bb8ac1b006
```

Three-form check through the engine (guest output prefix; the CLI appends an
`xlt: wall=…` stats line whose timings differ per run, so whole-file hashes
are not comparable):

```
XLT_JIT_MMU=1 xlt run sbfx.elf  →  sbfx-lsb4-ok / sbfx-lsb0-ok / sbfx-w-ok  rc 0
XLT_JIT_MMU=0 xlt run sbfx.elf  →  sbfx-lsb4-ok / sbfx-lsb0-ok / sbfx-w-ok  rc 0
```

The three forms (lsb≠0, lsb=0, W-form) agree in JIT and P2; the t238
miscompile is gone.

## 2. Two fresh-checkout 7G runs (default JIT)

Recipe: `qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1
-m 7G`, DEBUG `QEMU_EFI_64M.fd` pflash + fresh `vars-base.fd` copy,
`virtio-blk` ESP + payload at `0xF0000000`, `-no-reboot`,
`XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_HOST_PROF=1
XLT_TRACE_LIMIT=0`, label `t238-verify`, 2700 s cap.

| run | rc | wall | serial | sha256 | marker host times (s from launch) |
|---|---|---|---|---|---|
| 1 | **248** (`tswrap` -8) | 121.486 | 8,690 B | `c7fe2994a4e9403668946d2189a530743749dfe3126a9aeb708673e7b399ad6b` | loader 36.197, jumping 37.042, Darwin 40.935, pages 42.877, mac 74.864 |
| 2 | **248** | 119.608 | 8,690 B | `b3c8479650f90da370839132286c27d97db116f2e40fdf8a62ac7939777c4ec5` | loader 36.209, jumping 37.330, Darwin 41.230, pages 43.172, mac 72.896 |

Serial size is byte-identical and the ladder moves within ±2.4 s; the sha
differs only in timing digits and host-epoch strings. rc 248 is the bench
wrapper's representation of QEMU dying by **signal 8 (SIGFPE)**:
`tswrap.py` returns `-8`, which the shell sees as 248.

Run-2 engine accounting (last `XLTCACHE`, t=90.060 s): lookups 4,676,287,
L1 4,639,680 (99.22 %), L2 28,558, misses 8,049, recompiles 84, promotes 337,
epoch flushes 3, `translate_ns` 2.221 s, `opt_jit_ns` 54.096 s, SoftTLB
172,404,442 hits / 1,822,959 misses, PTW 432,321, `p2_steps` 18,694,
chains 240,186,272 / chain_misses 483,069, tier0 243,411.
Last heartbeat t=92.203 s, 1,674,811,016 insns. Wall − engine = 27.4 s,
consistent with the t247 teardown (26 s) and not part of boot time.

## 3. Milestone result

- `vm_kern.c:1259` `pe_result == KERN_SUCCESS` panic: **gone**. Neither run
  prints `panic(cpu`, `ASSERT`, or `vm_kern.c`; `grep` count 0 in both
  serials.
- Ladder reached: `jumping to f745d4a8` → `Darwin Kernel Version` →
  `pmap_startup()` → `vm_page_bootstrap` → `MAC Framework successfully
  initialized` → `BSD root: md0, major 1, minor 0` →
  `load_init_program: attempting to load /usr/appleinternal/sbin/launchd.development`.
  This is **past the kernel, into the launchd exec window**.
- No userland/SpringBoard/HomeScreen output: the last serial line pair is
  `MiniIOMobileFramebuffer: no usable boot framebuffer (0x0, depth 0)` then
  the launchd attempt, and the process dies ~93 s in. The `-M xlt` machine
  exposes no display device, so a screenshot check is not applicable to
  this target as built; if a screen check is required, the machine needs a
  ramfb/virtio-gpu device first.
- **New stop point (blocker F1)**: SIGFPE in JIT-generated host code,
  reproducible in 2/2 runs at the same point (engine t≈92–94 s). A
  diagnostic run under `SIGFPE stop` gdb shows the fault in generated
  code at `div %rcx` with `rcx = 0`; the preceding instructions are the
  AArch64-`udiv` lowering sequence. AArch64 division by zero must yield
  zero (and `INT_MIN/-1` must yield `INT_MIN`), not trap, so the lifter/JIT
  path is missing the divide guard. Last heartbeat before the fault:
  `pc=0xfffffff007303400` (run 2: `0xfffffff0072e10e8`).
  This is the next thing to fix; it is not a regression of t238.
- F2: even after F1, `-M xlt` has no framebuffer, so "home screen" cannot
  be reached without adding a display device; the kernel's
  `MiniIOMobileFramebuffer: no usable boot framebuffer (0x0)` is expected and
  should not be read as a new kernel failure.

## 4. TCG reference on the same assets, same measurement basis

Re-run rather than reusing t232's number, because the question was whether
15.86 s was "END OF LOG" or "process exit".

```
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 \
  -accel tcg,tb-size=1536 -m 7G ... -no-reboot -serial file:serial-tcg.log
```

| metric | value |
|---|---|
| rc / wall | 0 / **16.13 s** |
| serial | 33,648 B sha256 `15dfc0df330fd2c388e322a47a222ba9c3a37a84e5eff04d07bc158db3fa0968` |
| last serial write | **14.76 s** after launch (file mtime − birth) |
| last lines | `/usr/appleinternal/sbin/launchd` → `/sbin/launchd` failed → `panic(cpu 0 caller …)` → Stackshot → `== END OF LOG ==` |

So the "15.86 s" in t232/t245 was process wall to exit; the last serial line
(END OF LOG) is ~1.1–1.4 s earlier, and the guest has already panicked
there. On a same-basis comparison:

- TCG reaches its last serial line at **14.76 s**.
- xlt's last serial line is written at **88.55 s** (diagnostic run:
  serial birth 02:12:00.43, mtime 02:13:28.98; SIGFPE at 93.47 s wall).
- Same point: xlt is **~6.0× slower** than TCG, and unlike TCG it never
  reaches the panic/Stackshot because it dies first with F1.

(For completeness: launchd itself is not proven to have run in either
setup — TCG's serial shows the launchd load *failing*, and xlt dies during
the same exec window. The kernel-to-launchd path is what was verified.)

## 5. Gates

- `python3 tools/provenance-check.py --root .`: clean (report-only change).
- `python3 tools/check-links.py`: 57 baseline problems, references grew by
  this report; no new link target is added.
- No binaries committed; this report is the only artifact.

## 6. Verdict

**SBFX-fix milestone: PASS** — clean-build, deterministic 2/2, panic gone,
fixture three-form agreement, kernel ladder complete through `BSD root` to
the launchd exec attempt.

**Next blockers**: F1 JIT divide-by-zero SIGFPE (critical, actionable), F2
no framebuffer device in `-M xlt` (screen check blocked), F3 launchd exec
outcome (cannot be judged until F1 is fixed; TCG itself fails to load
launchd in this payload).

## Reproduce

```bash
git -C /home/lshan/iosvm\&o archive b0c6486 | tar -x -C /data2/xlt-work/t248/verify
make -C /data2/xlt-work/t248/verify/xlt -j16
make -C /data2/xlt-work/t248/verify/xlt test
QEMU_WORK_DIR=/data2/xlt-work/t248/qemu \
  bash /data2/xlt-work/t248/verify/xlt/qemu/build-xlt.sh
bash /data2/xlt-work/t248/run_7g.sh t238-verify 1   # 2, fresh vars each
```

Artifacts: `/data3/xlt-logs/t248/` (`bench-t238n-a{1,2}.log`,
`serial-t238n-a2.log`, `xlt-stderr-t238n.log`, `serial-tcg.log`,
`serial-diag.log`, `diag.err`, `gdb.out`, `attempts-t238n.tsv`),
snapshot `/data2/xlt-work/t248/verify`, isolated QEMU
`/data2/xlt-work/t248/qemu/qemu-8.2.2-xlt-build/`.
