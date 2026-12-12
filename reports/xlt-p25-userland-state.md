# xlt P2.5 — post-launchd userland state (t264)

**Verdict:** the guest kernel is alive and busy, but the userland never starts: PID 1 gets stuck inside the kernel before `exec_activate_image()` — the `hakios: exec` line that TCG prints immediately after `load_init_program: attempting …` never appears in any xlt run. Current-phase PC samples are all EL1 kernel VM-fault/pmap/lock/scheduler code, so this is a kernel-side exec/fault loop, not an idle wait. Separately, `-M xlt` has **no framebuffer device** (`MiniIOMobileFramebuffer: no usable boot framebuffer (0x0, depth 0)`), so even a healthy SpringBoard could not draw a screen.

Date 2026-12-08 · logs `/data3/xlt-logs/t264/` · scratch `/data3/xlt-work/t264/` (QEMU clean build) · report-only, no engine changes.

## 1. Post-launchd serial content (t260 runs)

| Run | bytes | post-launchd lines | content |
|---|---|---|---|
| r1 | 11,066 | 16 | 1× `load_init_program: attempting …launchd.development`, 1× `GenericARMPE: the slower cores started too: 1 processors running`, 14× `memory: free 1763, files 0, programs 0, wired 2460 … available 1763` |
| r2 | 10,406 | 12 | same shape, 10× memory lines |
| r3 | 10,406 | 12 | same shape, 10× memory lines |
| t264 PC run | 8,756 | 4 | same shape (stopped earlier) |

Key observations:

- **No `hakios: exec pid=1 path=…` line at all** (0 occurrences in all four xlt serials). TCG prints it twice (see §2).
- No dyld/job-load/watchdog/SpringBoard/launchd-failure lines; no panic/Stackshot/END OF LOG.
- The only recurring output is the kernel `memorystatus` print every ~60 s (`files 0, programs 0`), which proves the kernel's timer/scheduler side is alive; nothing from PID 1.
- The `GenericARMPE: the slower cores started too` line appears **after** the launchd attempt in xlt, and not at all in TCG; it is a kernel/PE side message, so the kernel progresses past that path while PID 1 is stuck.

## 2. TCG reference on the same assets (7G, smp1)

`/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 7G -accel tcg,tb-size=1536 … -serial file:tcg-serial.log -d int -D tcg-int.log`

- 33,462 B serial, sha256 `de9889e31eafcce34ca5408bd6e5ec3e8814e2a70751fb78aa2d0dfffb70c8ec`, wall ≈16.1 s, rc 0.
- Kernel-timestamped ladder: `No POST` 13.096 s → `GenericARMPE: platform "D22AP"` 13.167 s → `MiniIOMobileFramebuffer` 13.354 s → `bsd_do_post - done` 13.504 s → `load_init_program …launchd.development` 13.504 s → **`hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development` 13.518 s** → `load_init_program …/sbin/launchd` 13.523 s → `hakios: exec pid=1 path=/sbin/launchd` 13.531 s → `failed loading /sbin/launchd: errno 8` 14.289 s → panic/Stackshot/END OF LOG.

So in TCG the exec of `launchd.development` fails immediately (ENOENT, no fallback print), `/sbin/launchd` exists but is not a valid image (errno 8 = ENOEXEC), and the kernel panics at 14.29 s.

**First divergence:** right after `load_init_program: attempting to load /usr/appleinternal/sbin/launchd.development`. TCG prints `hakios: exec`; xlt never does and instead stays in kernel code.

Source: `hakios: exec` is printed in `bsd/kern/kern_exec.c:2170` inside `exec_activate_image()` (after `execargs_alloc`/`exec_save_path`, before `namei`). xlt's hang is therefore before that point — i.e., in `execve()` or in `load_init_program_at_path()`'s `copyout` of the argv/path into the scratch user page.

## 3. Where does xlt spend its time? (XLT_PC_SAMPLE)

Method: `XLT_PC_SAMPLE=1000000 XLT_HB=1 XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10`, `-d unimp,guest_errors` (the `-d` filter is a no-op under the xlt accel: 0 log lines), fresh vars, 7G. The run reached `mac` at 88.8 s (sampling makes boot slower), engine stopped at t=141 s.

- `XLTPCDUMP t=141`: ring last-32 samples are **all EL1 kernel PCs**, e.g. `_vm_fault_internal+0x8c/0x584`, `_vm_fault_enter_prepare+0x394`, `_vm_fault_enter+0x150`, `_pmap_enter_options_internal+0x44c/0xb6c`, `_vm_map_lookup_and_lock_object`, `_hw_lock_unlock`, `_lck_rw_assert`, `_add_held_rwlock`, `_sched_clutch_thread_highest_remove`, `_lightweight_update_priority`, `_ledger_credit_thread`.
- At t=60 the ring is boot-time (`_pmap_startup`, `_vm_page_release_startup`), confirming the sampling ring tracks the current phase.
- Top-of-run histogram at t=141 is dominated by EDK2/firmware PCs (`0x1ffb2c048`, `0x47ff1864`, …) because it averages the whole boot; the ring is the phase-local signal.
- Engine progress during userland phase (t260 r1): 4,019,138,517 → 4,425,518,957 insns over 118.2 s ≈ **3.4 MIPS while the serial is static** — the vCPU is executing intensely, not in WFI/idle.

Interpretation: PID 1 is spinning in the kernel's page-fault / pmap / lock path (exec-time copyin/copyout or image mapping). Under JIT the sampling hook records `el=1` unconditionally (`sampling_jit`), so EL0 cannot be distinguished this way; however the sampled PCs are kernel function addresses, and the missing `hakios: exec` print (which happens before userland entry) pins the stall to kernel exec.

## 4. What is missing for the home screen?

Both, but not equally:

1. **Primary: userland services never start.** PID 1 never reaches the exec hook, so launchd/SpringBoard cannot run; the root filesystem also lacks `/usr/appleinternal/sbin/launchd.development` (TCG ENOENT), and `/sbin/launchd` is not a valid image (ENOEXEC) — TCG panics, xlt hangs before either error is reported. A SpringBoard-dependent screen is impossible in this state.
2. **Secondary: no display device.** `-M xlt` has no framebuffer (`MiniIOMobileFramebuffer: no usable boot framebuffer (0x0, depth 0)`); even with a working launchd/SpringBoard the kernel has no scanout. This needs a ramfb/virtio-gpu-style device in the xlt machine later.

## 5. Suggested next steps

- Add EL0/EL1 tracking to the JIT sampling hook (or use a P2-mode run) to confirm the fault-loop address; today the JIT sampler hard-codes `el=1`.
- Trace one exec retry: `XLT_PC_SAMPLE` ring at launchd phase shows pmap/fault churn; a per-fault PC/VA trace (engine-side, not QEMU `-d`) would identify the looping PTE/VA.
- Test a payload with `launchdsuffix=release` to bypass the missing `launchd.development` and see whether `/sbin/launchd` reaches the same exec stall (separates "missing file lookup" from "any exec").
- Add a display device independently; do not expect a screen from the current `-M xlt` even after the exec fix.

## 6. Artifacts

- `tcg-serial.log`, `tcg-int.log` (33,462 B serial)
- `xlt-pc-serial.log` (8,756 B, sha `d937a741…`), `xlt-pc-stderr.log` (XLTPCDUMP/XLTPCHOT/XLTPCLAST)
- `kernel.macho` + `kernel.syms` (extracted from payload.bin: Mach-O at offset 0x20, 53,352 symbols; VA base `0xfffffff007004000`)
- t260 serials used: `/data3/xlt-logs/t260/{r1,r2,r3}-serial.log`
- QEMU build `b42aefb5…` (clean 8.2.2 + repo patches)

## 7. Gates

- `python3 tools/provenance-check.py --root .` → clean.
- `python3 tools/check-links.py` → 57 baseline problems.
- No repo code changes; report only.
