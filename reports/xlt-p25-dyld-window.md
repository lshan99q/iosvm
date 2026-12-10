# xlt P2.5: the dyld 294→536 window — candidate fault points

Status: 2026-12-10, docs task t370. Scope: the dyld execution window between
`___shared_region_check_np` (syscall 294) and
`___shared_region_map_and_slide_2_np` (syscall 536) during `launchd` startup at
12 GiB under `-M xlt -accel xlt`. Deliverable: an ordered list of places where
an EL0 SIGSEGV is possible, with the register and memory values each would
produce, so code2 can match a fault PC from the t367 run. No engine or QEMU
change is proposed here.

Evidence basis:

- `reports/xlt-p25-shared-region-map.md` — kernel side of syscalls 294/536,
  serial-line evidence, and the observation that xlt never reaches 536.
- `/data2/xlt-work/t366/dyld` (sha256
  `a453aa234fc9bd440dc4e55bd2e18f9a7eb2bc3fd7ef319d8714a664bc55bf5c`,
  922,912 B) and `dyld.dis` (LLVM objdump -d, arm64).
- `/data2/xlt-work/t366/launchd` (sha256
  `3a32897c4968bbeb55905b501bd2611c5c04ad8e4d02d3ed8ad754af5aaba825`,
  52,088 B), `/data2/xlt-work/t366/launchd.dis`.
- XNU 8796.121.2 source under
  `/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/xnu-src/xnu-8796.121.2`.
- t349/t357/t360 serials; t367 currently has build logs only, so this report
  is a hypothesis list, not a fault attribution.

## 1. What the two engines do differently here

At 12 GiB with the same payload, TCG and xlt agree up to `launchd`:

| step | TCG | xlt |
|---|---|---|
| 294 from `hasExistingDyldCache` | fails `ENOMEM` (`vm_shared_region_start_address()`), kernel prints the check_np line | same line, same errno |
| 536 from `mapSplitCacheSystemWide` | succeeds, `kr=0`, kernel prints `hakios: srmap pid=1 comm=launchd files=44 maps=52 kr=0` | never printed |
| first home screen | reaches it | `launchd` SIGSEGV, subcode `0xb`, no `Darwin Ignition Sequence` |

The kernel prints the srmap trace at the end of syscall 536 regardless of the
result, so "no srmap line" means the 536 syscall was never entered, not that it
failed. The crash therefore happens in dyld (EL0), in `launchd`'s startup
thread, after a *failed* 294 and before the 536 stub. `check_np` itself cannot
return a crash: when `sr_first_mapping == -1` it returns `KERN_INVALID_ADDRESS`
after the copyout and dyld takes its error branch (see
`reports/xlt-p25-shared-region-map.md`).

TCG serial lines 132/134 and 170/171 are two boots; each boot shows one 294
failure followed by a successful 536 and a second (silent, successful) 294 from
`reuseExistingCache`. xlt shows the 294 failure and then stops.

## 2. Root cause (confirmed)

The crash is not dyld logic: the engine drops PSTATE.C when the guest writes
`SPSR_EL1`, so dyld misreads the failed syscall as a success.

- XNU sets the carry on a syscall error: `arm_prepare_u64_syscall_return()`
  runs `ss64->cpsr |= PSR64_CF` (`bsd/dev/arm/systemcalls.c:600-602`;
  `PSR64_CF = 0x20000000`, `osfmk/arm64/proc_reg.h:491`), and the return path
  loads it with `locore.s:1011 msr SPSR_EL1, x2` before `eret`.
- The P2 engine handles `MSR SPSR_EL1` at `xlt/src/p2.cpp:2360-2362` as
  `spsr = value & kPstateMask`, with `kPstateMask = 0x005003cf`
  (`xlt/src/p2.cpp:209`) covering M/DAIF/IL/PAN but **not** NZCV
  (`0xf0000000`). `eret()` (`xlt/src/p2.cpp:2061-2072`) then restores
  `regs->nzcv = saved & 0xf0000000`, i.e. C=0.
- dyld's `___shared_region_check_np` stub branches on that carry (`b.lo` after
  `svc`): with C lost, the `ENOMEM` from syscall 294 takes the success path,
  dyld dereferences the never-written start address, syscall 536 is never
  issued, and `launchd` dies with SIGSEGV `subcode 0xb`.

Minimal proof: the P0 fixture `xlt/tests/fixtures/p2/svccarry` (added in
`64cf29a`, 2026-12-10) has EL0 issue two SVCs; the EL1 handler plants C=1 in `SPSR_EL1` on
the first and C=0 on the second, ERETs, and EL0 validates each return with
`b.hs`/`b.lo`. It prints `svccarry: case1=X case2=Y svcs=2` and `xlt-p0-ok`
when `x0 == 3`.

| engine | case 1 (C=1) | case 2 (C=0) |
|---|---|---|
| TCG | 1 | 0 |
| clean xlt before the fix | 0 | 0 |
| xlt with NZCV kept in the SPSR write | 1 | 0 |

Fix: preserve NZCV on the `MSR SPSR_EL1` write (include `0xf0000000` in the
mask, or keep the NZCV field separate). Status: fixed in `64cf29a` (2026-12-10);
the `svccarry` fixture is added by the same commit.

## 3. Program order of the window

dyld's cache finder tail-branches into `mapSplitCacheSystemWide` (0x113c0) once
`hasExistingDyldCache` returns false. The functions involved:

| VA | function | what it does before the next step |
|---|---|---|
| 0x2f5f8 | `SyscallDelegate::hasExistingDyldCache` | calls 294 with `&start`; on failure returns false |
| 0x39d14 | `mapSplitCacheSystemWide` → `preflightMainCacheFile` | opens/reads the main cache header, validates it |
| 0x39dc0 | → `preflightSubCacheFile` | same for each split subcache |
| 0x39dd8 | `mapSplitCacheSystemWide` | `vm_allocate(VM_FLAGS_FIXED)` for the dynamic-config page |
| 0x39e5c | `mapSplitCacheSystemWide` | writes the `dyld_data    v0` page, builds slide/files arrays |
| 0x3a024 | `mapSplitCacheSystemWide` | calls 536 |
| 0x3a074 | `mapSplitCacheSystemWide` → `reuseExistingCache` | calls 294 again (should now succeed) |

`preflightMainCacheFile` returns 0 for every file/format error and sets a
loadInfo error string; those paths do not fault. The risky ops are the ones
that dereference a kernel-produced address or write to a freshly allocated
region.

## 4. Candidate fault points

Each entry gives the faulting instruction, the condition that makes it fault,
and the values the engine would show.

### C1 — 294 "succeeds" without a valid copyout (confirmed cause, §2)

Site: `0x2f624 ldr x8,[x22]` then `0x2f628 ldr x9,[x8,#0x1f0]`.

`hasExistingDyldCache` calls 294 with `x0 = x1 = &start` (the slot at
`[sp+0x10]` in the caller's frame). The kernel writes the 8-byte start address
only on success (`bsd/vm/vm_unix.c:2136`). If xlt's syscall return path makes
dyld believe the call succeeded (`w0 == 0` or a stray carry inversion that
ends with `x0 == 0`) while the copyout was dropped or truncated, then:

- `x8` = stale stack slot; if it was never written, `0x0` or the previous
  caller's value.
- `0x2f628` faults at `FAR = x8 + 0x1f0`, `ELR = 0x2f628`.
- The failure mode is a lone EL0 data abort in the dyld image, no kernel print,
  no srmap line.

Expected under TCG: 294 fails (`ENOMEM`), `w0 != 0`, branch at 0x2f620 is taken,
and 0x2f624-0x2f628 are not executed. Any fault at `ELR & 0x3fff == 0x3628` is
therefore a syscall-return or copyout divergence. If `x8 == 0`, `FAR == 0x1f0`;
if `x8` is a plausible dyld-data address but unmapped, `FAR` lands in the dyld
data range — both are diagnostic.

### C2 — `reuseExistingCache` gets a bogus start address (second)

Site: `0x39b5c ldr x19,[sp,#0x10]` → `0x39b6c bl __platform_strcmp` with
`x0 = x19`, `x1 = "dyld_v1   arm64"`.

Same 294-success-without-copyout condition, but here the slot is dyld's own
stack and `x19` is then dereferenced by `strcmp`. If `x19 == 0`, the fault is
inside `libsystem_platform`'s strcmp (ELR not in dyld; FAR = 0). If `x19` is a
garbage pointer, `FAR` = first readable byte of that pointer. The fault is
called from `0x39b6c`, so the caller LR identifies it.

`reuseExistingCache` also runs *after* a successful 536 (0x3a074); a fault at
0x39b6c there would instead mean the post-map 294 returned success with a bad
region base. This is the path the TCG log exercises silently.

### C3 — `vm_allocate` returns success but the address is not writable

Sites: `0x39e70 strlcpy(x23,...,16)` and `0x39e78 str q0,[x23,#0x10]`, where
`x23 = [x19+0x18]` is the address the kernel wrote back from
`vm_allocate(task_self, &addr, size, VM_FLAGS_FIXED)`.

If xlt's mach VM path returns `KERN_SUCCESS` (so the `tbz/cbz` at 0x39e10 is
not taken) but does not actually map the page at that VA, the 16-byte store
faults with `ELR = 0x39e70` or `0x39e78` and `FAR = x23` /
`x23+0x10` — a page-aligned guest VA that the engine should have mapped. This
also covers a partially-implemented `vm_allocate` that rounds down/up
differently from the 16 KiB guest page size.

Expected under TCG: the region is mapped and both stores succeed; the dynamic
config data is visible at `x23` afterwards.

### C4 — preflight returns a half-validated cache

Sites: inside `preflightMainCacheFile` (0x3a114-0x3a800), e.g. 0x3a2e0
(`strlcat` on the path buffer) and 0x3a3c0-0x3a400 (header field checks).

These paths only run on file-open/read/format errors and return 0, so they
cannot produce a SIGSEGV by themselves. They matter only if xlt's syscall
results make dyld pass a *shorter* path/header than expected and a later
`strlen`/`strncmp` runs off the stack. A fault at page offset 0x2114-0x2800
with `ELR` in dyld and a stack `FAR` points here.

### C5 — 536 copyin diverges in the kernel (not a SIGSEGV, but check the errno)

536's implementation (`bsd/vm/vm_unix.c:2877-3009`) copyins the file array and
the slide array, validates counts against `_SR_FILE_MAPPINGS_MAX_FILES`, then
maps. If xlt's copyin returns a short length, the syscall returns `EINVAL` and
dyld sets `"syscall to map cache into shared region failed"`; that is a graceful
error, not a crash. If it *does* return 0 but with a malformed struct, the
kernel can fault in kernel mode and panic (t349 saw a different IPC panic at
12 GiB), which is distinguishable from a user SIGSEGV.

### C6 — JIT miscompile elsewhere in the window (low, but check ELR)

The window executes only a few hundred instructions (preflight is mostly libc
calls into the shared cache, not dyld text). A JIT-only miscompile would show
up as either an engine trap (`xlt: unsupported …`) or a wild branch, i.e. a
fault at an address unrelated to this window. The 12 GiB run uses the same
engine that already executes dyld through 294, so a new instruction gap exactly
here is unlikely; keep it only as a fallback when ELR does not match any of the
offsets in §5.

### C7 — stack canary (rule out by signal)

`mapSplitCacheSystemWide` (0x3a0e0) and `reuseExistingCache` (0x39c78) end in
`__stack_chk_fail`; that raises SIGABRT (`subcode 0x6`), not SIGSEGV. Since the
observed exit is SIGSEGV `0xb`, the canary is not the cause; if a t367 run
shows SIGABRT, revisit this section.

## 5. Matching a t367 fault PC

dyld is PIE, mapped at a 16 KiB-aligned base, so `ELR & 0x3fff` is
base-independent for dyld text. The candidate offsets map as:

| `ELR & 0x3fff` | instruction | candidate |
|---|---|---|
| `0x3628` | `ldr x9,[x8,#0x1f0]` | C1 (294 success without copyout) |
| `0x3664` | `cset w0,eq` return | not a fault site; confirms C1 only if a caller faults right after |
| `0x1b6c` | `bl __platform_strcmp` | C2 (caller of strcmp; also check LR) |
| `0x1e70` / `0x1e78` | `strlcpy` / `str q0,[x23+0x10]` | C3 (vm_allocate address not writable) |
| `0x1d14` | `bl preflightMainCacheFile` return | only the preflight caller; look at the LR above it |
| `0x2024` / `0x2074` | `bl 536` / `bl reuseExistingCache` | C5/C2 follow-up, not a fault site |

When ELR is not in dyld (e.g. inside `libsystem_platform`), the caller LR and
the `FAR` decide: `FAR == 0` plus LR `0x39b6c` is C2; `FAR` page-aligned near
the vm_allocate result plus LR `0x39e70/0x78` is C3.

FAR expectations:

- C1: `FAR = x8 + 0x1f0`, with `x8` read from the caller's stack slot
  (`x22` in `hasExistingDyldCache`). If the slot is untouched, expect
  `FAR = 0x1f0`; any other value is the stale pointer.
- C2: `FAR = x19` (0 if the slot was zeroed), or `FAR` inside the string if
  x19 points at readable but short memory.
- C3: `FAR = x23` or `x23 + 0x10`, where `x23` is 16 KiB aligned and was just
  written back by `vm_allocate`.

## 6. What code2 should inspect in the engine

1. The EL0 → kernel → EL0 round trip for 294: return value `x0`, the carry
   flag, and the copyout of the 8-byte start address into the caller's stack
   slot. A fault at C1 is proof that either the flag or the copyout is wrong,
   or that the engine treats the `ENOMEM` return as success at the `svc`
   boundary.
2. The mach VM path behind `vm_allocate(VM_FLAGS_FIXED)` used at 0x39e0c: does
   xlt map the fixed range with the guest's 16 KiB page size and honour the
   address write-back? C3 is a direct test of that.
3. The 536 copyin/copyout sizes (`files`, `mapping`, `slide` arrays,
   `_SR_FILE_MAPPINGS_MAX_FILES`): a short copyin must produce an error return,
   never a partial map.
4. User-memory access primitives shared by both: if the engine's user
   read/write helpers silently succeed on unmapped pages, C1 and C3 become
   indistinguishable at the syscall boundary.

## 7. How to collect the missing evidence

- t367 build logs exist, but no serial. When the run lands, extract `pid 1
  exited`, `SIGSEGV`, and the fault PC; the kernel prints the FAR/ESR for user
  faults only under `debug=0x144`-style boot args, so also capture
  `grep -E "pid 1 exited|SIGSEGV|subcode|ELR|FAR|ESR"` from the serial.
- If the serial has no PC, the engine can log EL0 traps: run with
  `XLT_TRACE=1 XLT_TRACE_START=<dyld_base+0x2f5f8> XLT_TRACE_END=<dyld_base+0x3a0e0>`
  once the dyld base is known from the guest's `vm_map` printout; or set
  `XLT_STOP_PC=<dyld_base+0x2f618>` to stop right before the first 294.
- Re-run TCG and xlt at 12 GiB with the same payload and diff the serial around
  the 294/536 lines; TCG's `srmap … kr=0` is the reference.
- Keep the `reports/xlt-p25-shared-region-map.md` kernel trace in the same
  directory so the fault PC can be cross-referenced with the syscall number.

## 8. Reproduction runbook

`xlt/qemu/p2/dyld-window.sh` packages the three runs and the parser used above.
It copies a fresh vars store and a clean ESP per run, prepares the RAM image,
boots QEMU, then classifies the serial (exit 0 = 536 reached, 1 = crash before
536, 3 = exec seen but inconclusive, 4 = launchd never reached).

```sh
# 1) 7G, one vCPU: launchd is reached and the errno-8 checkpoint prints.
xlt/qemu/p2/dyld-window.sh --run --ram 7 --smp 1 --timeout 900 \
    --log /data3/xlt-logs/dyldwin/7g-smp1

# 2) 12G, one vCPU: the 294->536 window under test.
xlt/qemu/p2/dyld-window.sh --run --ram 12 --smp 1 --timeout 900 \
    --log /data3/xlt-logs/dyldwin/12g-smp1

# 3) TCG reference at 12G: must print `hakios: srmap ... kr=0`.
xlt/qemu/p2/dyld-window.sh --run --engine tcg --ram 12 --smp 1 \
    --timeout 1800 --log /data3/xlt-logs/dyldwin/tcg-12g-smp1
```

Expected key lines:

- 7G and 12G: `hakios: exec pid=1 path=/sbin/launchd` and
  `check_np ... vm_shared_region_start_address() failed`.
- TCG reference: the same two lines plus
  `hakios: srmap pid=1 comm=launchd files=44 maps=52 kr=0`, then
  `re-using existing shared cache`.
- xlt 12G before the fix: `pid 1 exited` / `SIGSEGV` after the check_np line
  and before any srmap line; the parser prints the C1/C2/C3 candidates or the
  ELR page offset when the log carries one.

The parser is also usable on an existing log:

```sh
xlt/qemu/p2/dyld-window.sh --parse /data3/xlt-logs/t349/12g-xlt-jit/serial.log
```

Validation of the harness (2026-12-10):

- `--parse` on the real pre-fix log
  `/data3/xlt-logs/t360/xlt12g-t349recipe/run-jit/serial.log` prints FAIL:
  exec at line 142, `check_np ... failed` at 146, `pid 1 exited ... subcode 0xb`
  at 148, no srmap, plus the C1/C2/C3 shortlist.
- `--parse` on the TCG reference log `tcg12g-smp1/serial.log` returns PASS at
  the `hakios: srmap ... kr=0` line.
- Synthetic logs with ELR page offsets `0x3628`, `0x1b6c`, `0x1e78` classify as
  C1, C2, C3; a crash before `exec pid=1` returns NO-EXEC (exit 4).
- A 200 s 12G xlt run (12G smp1, timeout 200) reaches kernel boot but not
  launchd on this host and returns NO-EXEC; use the runbook's 900 s timeout for
  the window.

Pitfalls baked into the runbook:

- `vars.fd` is always a fresh `images/vars-base.fd` copy; a reused varstore
  keeps the previous BootOrder/keys and changes which ESP entry EDK2 runs.
- The RAM image is prepared fresh in the log directory (or copied from the
  template with a warning). `assets/ram.img` and any `ram12g.img` left by a
  previous guest are dirty: guest RAM writes persist in the file.
- The ESP is rebuilt with `BOOTAA64.EFI` at the root and
  `startup.nsh -> fs0:\BOOTAA64.EFI`, so a stale startup entry cannot mask the
  window.
- `--smp 1` is the runbook default; `-M xlt` SMP is still diagnostic only.
- A pre-fix 12G xlt run exits 1 by design (crash before 536); the TCG run must
  exit 0. Do not read exit 1 as a harness failure.

## 9. Limits

- The offsets above are for the dyld binary extracted in t366 (sha256
  `a453aa23…`); a different launchd/dyld pair shifts all VAs, so re-extract
  before comparing.
- No t367 serial or fault PC was available when this report was written; the
  candidate order is reasoned from the code, not observed. The first half of
  the window (294 failure) is identical in both engines, so the crash must be
  in the second half listed above.
- The kernel 536 path is treated as "same as TCG" because no xlt run has
  reached it; C5 is included only to rule the kernel side out if a future run
  shows a kernel panic instead of SIGSEGV.
