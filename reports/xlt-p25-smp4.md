# P2.6: cooperative four-vCPU `-M xlt` (t277)

Status: **delivered**, isolated against `2ea6fa6`. `-M xlt -smp 4` boots EDK2 to an 800×600
ramfb console; `-smp 1` keeps the P2 fixture suite byte-identical; `make -C xlt test` passes.

## 1. What was wrong

`-M xlt` described one CPU and ran one vCPU:

* `hw/arm/xltm.c` had one `xlt_cpu_regs`, one `ArmSysRegs`, one engine pointer, and
  `mc->max_cpus = 4` was already set but nothing used it beyond `NB_CPUS` and the `/cpus` loop.
* PSCI `CPU_ON` always returned `-2` (`INVALID_PARAMETERS`, or `-4` for MPIDR 0) and
  `AFFINITY_INFO` only knew MPIDR 0, so EDK2's `ArmPsciMpCoreInfo` marked every secondary
  "cannot start" and the firmware stayed uniprocessor.
* The engine GIC had a single redistributor frame (`0x080A0000..0x080BFFFF`) and answered
  `GICR_TYPER` with a hard-coded "last frame, processor 0".
* `xlt_engine_run()` ran to `halt`/`exit`, so there was no way to time-slice between CPUs.

## 2. Design: cooperative, single host thread

The guest sees `min(smp.cpus, 4)` vCPUs; the host keeps **one** execution stream (`xlt-guest`
thread). `xltm_guest_run()` round-robins 20,000-instruction slices over the runnable vCPUs.
No true concurrency is introduced, so the engine's block cache, SoftTLB and chain table stay
single-threaded and need no barriers — the same reason `SMP-PLAN.md` §0 picked this model.

State split:

| State | Owner |
|---|---|
| `CpuRegs` (x0–x30/SP/PC/NZCV/halted/exit_code), `ArmSysRegs`, PSTATE, SP bank, ICC/`GICR` frame (SGI/PPI, `WAKER`, timers) | per vCPU (`XltCpu cpus[4]`, `P2Engine` per vCPU) |
| compiled block cache (`Jit`/LLJIT, L1/L2 keyed cache, chain table, direct edges) | process-wide |
| stage-1 translation cache (`JitTlbState`), `code_epoch`, compiled-page/IC-invalidation index | process-wide (`g_ic`) |

The shared-`JitTlbState` choice is conservative: all vCPUs run the same EDK2 page tables, and
every `TLBI`/`SCTLR`/`TTBR`/`IC` operation bumps the shared `tlb_epoch`, so a fill by one vCPU is
valid for the others and an invalidation by one is seen by all. Per-vCPU `TTBR0` sharding is
listed as future work in `SMP-PLAN.md` §"P2.6 implementation status".

## 3. Engine changes (`xlt/src`)

* `p2.h` / `p2.cpp`
  * per-vCPU identity: `P2Engine::set_cpu(index, count)`, `cpu_index()`, `cpu_count()`,
    `make_current()` (binds `g_engine` for the JIT helper trampolines).
  * `reset_for_cpu_on()`: EL1h, `PC` from the caller, SCTLR/TTBR/TCR/MAIR/VBAR/ESR/FAR cleared,
    PSTATE `0x3c5`, GICR/ICC/active priorities/timers cleared, pending faults dropped,
    `tlb_epoch++`.
  * `inject_sgi(intid)` for cross-vCPU SGIs; `p2_set_sgi_router(cb, opaque)`.
  * `set_slice_mode(true)` makes a guest `WFI` set `wfi_stalled` and yield the slice instead of
    sleeping in the host; `take_wfi_yield()` clears it (used by `step_one`).
  * `request_off()` / `take_off_request()` back PSCI `CPU_OFF`.
  * GIC: `redist_typer(frame)` = affinity value in bits 63:32, `Last` on the final frame;
    `GICD_TYPER` `CPUNumber = cpu_count-1`; `gic_read`/`gic_write` decode
    `frame = (addr - 0x080A0000) / 0x20000` (foreign frames: `TYPER` readable, writes RAZ/WI);
    `gic_send_sgi` routes the target list (and `IRM`) through the SGI router.
  * process-wide IC state: `code_epoch`, the compiled-page bloom filter and the compiled
    VA/PA page sets plus the pending-invalidation list moved into one `g_ic` object that every
    `P2Engine` references, so a compile on one vCPU is visible to the others' `IC IVAU`.
* `libxlt.h` / `libxlt.cpp`
  * `SliceReason { kSliceHalted, kSliceBudget, kSliceWfi, kSliceOff }`,
    `add_vcpu(CpuRegs*)`, `run_vcpu(index, budget, reason, error)`, `reset_vcpu(index)`,
    `stop_vcpu(index)`, `set_irq_all(intid, level)`, `inject_sgi(index, intid)`.
  * the dispatcher body became `run_impl(vcpu_index, regs, budget, trace, stats, error,
    slice_reason)`; `LibXlt::run()` is the same call with `slice_reason == nullptr`, so the CLI
    and the whole existing test suite keep the old semantics.
  * the MMU interpreter's L1/L2 keyed code cache, chain state, `seen_vas` and tier-0 counters
    were hoisted into `Impl::MmuCache` so they survive slice boundaries instead of being rebuilt
    per entry into the engine.
  * `Impl::jit_ready`: `Jit::init()` recreates both `LLJIT` instances *and* their
    `ThreadSafeContext`, which orphans already-registered modules; with slices `run_impl` is
    re-entered thousands of times, so it now initialises exactly once (this was the
    `std::system_error: Invalid argument` crash seen on the first slice).
* `libxlt_c.h` / `libxlt_c.cpp`: C ABI for the above (`xlt_engine_add_vcpu` returns the vCPU
  index, `xlt_engine_run_vcpu`, `xlt_engine_reset_vcpu`, `xlt_engine_stop_vcpu`).

## 4. Machine changes (`xlt/qemu/patches/0004-hw-arm-xlt-cooperative-smp.patch`)

* `XltCpu cpus[4]` (`regs`, `sysregs`, `present`, `on`, `off`), `ncpus = min(smp.cpus, 4)`.
  Sysreg read/write and every device callback use `cpus[cur_cpu]`.
* `xltm_guest_run`: round-robin slices of `XLT_SLICE_INSNS = 20000`; `reason == kSliceWfi`
  parks the vCPU, `kSliceOff` marks it off (PSCI `CPU_OFF` returned 0), `cpu->regs.halted`
  exits with its `exit_code`; when nothing is runnable or everything is WFI-idle the scheduler
  sleeps 200 µs instead of spinning.
* PSCI: `CPU_ON` (32/64-bit) validates the MPIDR, resets the vCPU through
  `xlt_engine_reset_vcpu`, sets `PC = entry`, `X0 = context`, returns 0 / `-4` (already on) /
  `-2` (out of range); `CPU_OFF` returns 0 and parks the caller; `AFFINITY_INFO` returns 0 (on),
  1 (off) or `-2`; `PSCI_FEATURES` advertises CPU_OFF.
* DT: `/cpus/cpu@0..N-1` with `enable-method = "psci"`; `/intc` redistributor `reg` size is
  `0x20000 * ncpus`; `/psci` unchanged.
* IRQs from PL011/virtio fan out to all vCPUs (broadcast model: a level IRQ is offered to every
  vCPU, the GIC model keeps per-vCPU pending state, so the one that enables it takes it).

## 5. Verification

| Check | Command | Result |
|---|---|---|
| engine unit tests | `make -C xlt test` | all suites PASS (see `tests.log`), no new warnings |
| P2 fixture parity (`-smp 1`) | `XLT_XLT_QEMU=<new> xlt/qemu/p2/run.sh` | `run.sh: PASS`; mmu 259 B, semihost 19 B, exc 419 B, irq 316 B, exc-off 26 B — TCG/xlt identical |
| `-smp 4` display | `xlt/qemu/p2/smp4-smoke.py --cpus 4` | `PASS cpus=4 800x600 with 41 distinct rows at 24.2s` (fresh vars; TianoCore splash visible) |
| `-smp 2` display | same smoke with `--cpus 2` | `800x600` with 66 distinct rows at 26.8 s |
| `-smp 4` shell | 200 s run, serial | reaches `UEFI Interactive Shell v2.2` / `Shell>` prompt (~110 s) |
| clean patch series | pristine 8.2.2 + `git apply` 0001..0004 | all four apply cleanly (`APPLIED 0001`…`APPLIED 0004`) |
| provenance / links / format | `tools/provenance-check.py`, `tools/check-links.py`, `clang-format-18 --dry-run --Werror` | provenance clean (840 files); links 57 problems over 433 refs (repo baseline is already red, no new FAIL); no new clang-format violations vs `c93ad5b` |
| build from the working tree | `ninja qemu-system-aarch64` after the patch series | relink with 0 warnings; the committed patch is exactly this tree's diff against the 0001-0003 baseline commit |

Engine timing: `-smp 4` reaches the ramfb mode set at ~11 s and a painted 800×600 frame at
~21–24 s; the four vCPUs share one host thread, so this is wall-clock cooperative progress, not a
4× throughput claim.

## 6. Known gaps

* per-vCPU `TTBR0`/TLB sharding — not needed while every vCPU shares the EDK2 page tables.
* `WFE` is still a no-op and `SEV` does not wake anything (pre-existing); a vCPU spinning on
  `WFE` burns its slice.
* no vCPU hotplug beyond `max_cpus = 4`; `-smp 5+` is capped to 4 (DT and `NB_CPUS` follow the
  cap).
* the exclusive monitor is PA-granular and process-wide, which is what `SMP-PLAN.md` §5 asked
  for, but it is still single-host-thread (no cross-vCPU reservation hand-off).
* the block cache's promotion counter is shared, so 4 vCPUs promote a block 4× faster than one —
  harmless for correctness, worth revisiting for the 7G profile.

## 7. Reproduce

```bash
# engine + machine
bash xlt/qemu/build-xlt.sh                       # applies patches/0001..0004
make -C xlt test
XLT_XLT_QEMU=$PWD/../qemu-8.2.2-xlt-build/qemu-system-aarch64 bash xlt/qemu/p2/run.sh

# display parity
python3 xlt/qemu/p2/smp4-smoke.py --cpus 4 \
    --qemu /path/to/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
    --assets /home/lshan/xlt/p2-fixtures/boot --out /tmp/smp4
```

## 8. Artefacts

* `xlt/qemu/patches/0004-hw-arm-xlt-cooperative-smp.patch` (new)
* engine: `xlt/src/p2.h`, `p2.cpp`, `libxlt.h`, `libxlt.cpp`, `libxlt_c.h`, `libxlt_c.cpp`
* docs: `xlt/qemu/p2/{MACHINE-SPEC,SMP-PLAN,ACCEPTANCE}.md`
* test: `xlt/qemu/p2/smp4-smoke.py` (new)
* evidence: `/data3/xlt-work-t277/run-smp4f/best.png` (800×600 TianoCore splash),
  `/data3/xlt-work-t277/p2-new.log`, `/data3/xlt-work-t277/tests.log`
