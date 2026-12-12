# t210 — data abort at skmem_sysctl_init: triage

STATUS: complete (triage). No engine change committed.

## Conclusion first

1. The stop reported from the t203 7G boot is **not** a missing stage-1 permission
   (AP/XN/PAN/cache/device) in the engine's page-table walk. It is a *translation*
   fault (DFSC 0x07, level 3) on a pointer produced by the Skywalk memory
   allocator: `sk_sys_obj`, written by `skmem_sysctl_init()`.
2. The previous symbolization (`thread_func+0x18`) was wrong. The faulting code is
   `_skmem_sysctl_init+0x18`, and the write is `sysctls->version = SKMEM_SYSCtl_VERSION`
   (3), followed by the `SKMEM_SYSCtl_TCP_LIST` copies — exactly the C source at
   `bsd/net/skmem_sysctl.c:35-41`. The faulting instruction is `str w8,[x0]` with
   `x0 = FAR = sk_sys_obj`.
3. With the current HEAD (t208: BFM/BFXIL fix `c0d7104`, NZCV fix `d5bd8e8`,
   SADALP `79d7981`) the boot **does not reproduce** the abort: it gets past the
   earlier kernel init and stops earlier in a different place, on an unrelated
   unsupported instruction — `mla v2.2s, v0.2s, v1.2s` (0x0ea19402) in
   `_compute_averunnable` (kernel +0x84FE04). That is the MLA/MLS batch (t211).
4. Therefore the abort is currently **blocked behind t211**: the MLA trap preempts
   the boot path before the point where `skmem_sysctl_init` ran in t203. There is
   no evidence of an engine MMU bug; the decisive descriptor evidence could not be
   captured because no data abort occurred at HEAD.

## Evidence — t203 crash scene (pre-`c0d7104` engine)

Serial `/data3/xlt-logs/t203/serial-7g.log` (54,233 B, sha256
`a59ec5aac1bdb88190c3b0a2dfa7b811d7450f6a036e06774c43e4cf4a57acb3`):

```
panic(cpu 0 caller 0xfffffff007af7224): Kernel data abort. at pc 0xfffffff0076f76c8, lr 0xfffffff0076f76c0
  x0: 0xfffffff298764000  x1: 0xfffffff6850d9458  x8: 0x0000000000000003  x9: 1
  ...
  esr: 0x96000047  far: 0xfffffff298764000
```

- ESR 0x96000047: EC 0x25 (data abort, same EL), WnR=1 (write), DFSC 0x07
  (translation fault, level 3). It is a *translation* fault, not permission.
- `pc` maps to `_skmem_sysctl_init+0x18`: `mov w8,#3; str w8,[x0]` — the version
  store. `lr` is the return address after `bl _skmem_get_sysctls_obj` (0x7910674),
  which returns the global `sk_sys_obj` at `0xfffffff007f25850`.
- `x0 = sk_sys_obj = 0xfffffff298764000`; the same boot's panicked kernel prints
  `Zone map: 0xfffffff29e764000 - 0xfffffff89e764000` (size 0x60000000). The
  pointer is exactly 0x06000000 below the zone-map base, with identical low bits
  (0x764000). That pattern is consistent with a corrupted/bit-masked arena base,
  not with a random value.
- Mach-O mapping note (used for the disassembly above): the payload has a 32-bit
  XNUPP header, so `file = 0x20 + fileoff + (VA - vmaddr)`, i.e. for
  `__TEXT_EXEC` `file = VA - 0x7003FE0`. With the earlier `VA - 0x7004000` mapping
  the fault word decoded to `mov w2,#85` (not a store), which is how the wrong
  symbolization arose.
- Backtrace: `panic_trap_to_debugger ← sleh_synchronous ← kdp_trap` (debugger
  trap) `← _Call_continuation+0x40`; the user frames are the bootstrap thread.
- Boot context: MAC framework / AMFI / Sandbox policy init completed; the last
  normal line is `No POST boot-arg set.`; `skmem_region_init` was logged at
  `[229570.968850]` and the panic immediately follows skmem region/object
  allocation.

## Evidence — HEAD 7G rerun (t208 engine, 2026-12-07)

Command as in previous batches: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`,
ArmVirtQemu `QEMU_EFI_64M.fd`, fresh t145 varstore copy, ESP
`fat:rw:/data2/xlt-work/t133/esp`, payload loader at `0xF0000000`, 2700 s.
Serial `/data3/xlt-logs/t210/serial-7g3.log` (30,968 B, sha256
`9db31018d80e2d8752e52b26cfa570b5f1fe6585f2728c1a4b927ffb86df90e0`);
stderr 61 B: `xlt: unsupported P2 instruction 0ea19402 at fffffff007853e04`.

Timeline: XNULOADER v3 → `jumping to f745d4a8` → Darwin 22.5.0 →
`mig_table_max_displ = 54 mach_kobj_count = 371` → AMFI/Sandbox →
`No POST boot-arg set.` → host trap at 12:24:45.

`0x0ea19402` = `mla v2.2s, v0.2s, v1.2s`, in `_compute_averunnable`
(kernel +0x84FDDC): `dup v2.2s,w8; mul v2.2s,v2.2s,v3.2s; mla v2.2s,v0.2s,v1.2s`.
No `P2FAULT`/`P2WALK` line was produced, i.e. no data abort happened before the trap.

Builds: xlt `9f5fe2c6397d27556281ad379452c212f0eea651d1c7c661c8560eaf697176d1`
(t208 HEAD, clean rebuild); QEMU rebuilt clean
`5bf7948d6a80fb21…` (from `xlt/qemu/build-xlt.sh`; the debug-walk build used for
the run differed only by an env-gated dump, see below).

## Why the crash is blocked / what changed

`skmem_sysctl_init` is called late in `bsd_init` (skmem region init → sysctl
object → sysctl init). In the t203 build the boot reached it immediately after
`No POST boot-arg set.`; at HEAD, the scheduler path calls `_compute_averunnable`
earlier and hits the unsupported `mla`, so the boot stops before the skmem code.

Candidate causes for the t203 pointer (cannot be separated yet):
- pre-`c0d7104` BFXIL/BFM semantics (the BFM commit also fixed BFXIL bit
  placement) corrupting a bitfield-assembled address; or
- pre-`d5bd8e8` NZCV invalidation changing scheduler/flag-dependent control flow;
  or
- a genuine guest-side missing mapping that would also fault under TCG (no TCG
  evidence at this exact PC; TCG reached launchd, but its boot path/addresses
  differ, e.g. zone map base `0xfffffff1ae000000` vs `0xfffffff29e764000`).

## Diagnostic hook (saved, not committed)

`/data2/xlt-work/t210/p2walk.patch` adds an env-gated `P2WALK` page-table walk
dump to `Impl::deliver_fault` (levels, indices, descriptors, AF/AP/XN, TLB hit).
Apply with `git apply` before rebuilding QEMU when reproducing. It is inert
unless `XLT_P2_FAULT` is set.

## Next steps (t211 → rerun)

1. Implement MLA/MLS (t211) and rerun 7G with `XLT_P2_FAULT=1`.
2. If the skmem fault recurs: read `P2WALK`. Valid leaf descriptor → engine
   walker/permission bug (then compare TTBR/TCR/va_bits with TCG). Invalid/zero
   leaf → pointer corruption; bisect `c0d7104`/`d5bd8e8` by building the engine at
   `79d7981` (t203 state) in a worktree and rerunning.
3. If it does not recur, close it as fixed by the BFM/BFXIL or NZCV commits and
   record the t203 serial as the historical sample.

## Regression state

No engine changes in this task. `make -C xlt test` 26/26 at HEAD; P1/P2/mmu16k/
distro gates from t208 remain valid (no code touched). Worktree clean for `xlt/src`.
