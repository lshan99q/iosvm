# xlt P2.5 Stage 1 — launchd `shared_region` failure: source-level map

Status: docs-only analysis for code2. No engine change was made for this report.
Engine snapshot for the serial evidence: `09e11aa` + p37 (`2ea6fa6`), clean `/data3/xlt-work/t360/snap`,
12G pristine image (`APFS sha256 3c5c5300…`). XNU source:
`/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/xnu-src/xnu-8796.121.2`
(kernel image `prebuilt/hakios-kernel`).

## 0. TL;DR

* `shared_region: … check_np(0x…) vm_shared_region_start_address() failed` is printed by the
  **kernel**, not by launchd: `bsd/vm/vm_unix.c:2105-2116` in `shared_region_check_np`
  (`syscall 294`). It means “the task has a shared-region object, but no mapping has been
  installed in it yet” (`sr_first_mapping == -1`), and the syscall returns `ENOMEM` (12).
* This message is **benign on TCG**: the same line appears on every TCG 12G run, immediately
  followed by a successful `syscall 536` (`shared_region_map_and_slide_2_np`), whose kernel
  trace is `hakios: srmap pid=1 comm=launchd files=44 maps=52 kr=0`.
* On xlt the check_np line appears, but **no `hakios: srmap` line ever appears** (0 occurrences
  in every xlt serial checked), and pid 1 exits with SIGSEGV before `Darwin Ignition Sequence`
  is printed. So the missing piece is not check_np; it is either (a) dyld never issuing
  syscall 536, or (b) the kernel path of syscall 536 diverging under the engine.
* Proof that dyld is the caller: the extracted `/usr/lib/dyld` carries local stubs
  `___shared_region_check_np` (`x16=294`) and `___shared_region_map_and_slide_2_np`
  (`x16=536`); launchd imports no such symbols.

## 1. The printer is the kernel, not launchd

`shared_region_check_np()` — `bsd/vm/vm_unix.c:2069`:

| branch | condition | kernel result |
|---|---|---|
| special value | `start_address == DYLD_VM_END_MWL` (line 2090) | `p_disallow_map_with_linking = TRUE`, return 0 |
| NULL pointer | `start_address == 0` and a region exists (line 2099) | remove the region, return 0 |
| non-NULL, region exists, empty | `vm_shared_region_start_address()` returns `KERN_INVALID_ADDRESS` | **print the observed line**, `error = ENOMEM` (2116) |
| non-NULL, region exists, mapped | `kr == KERN_SUCCESS` | `copyout(&start_address, uap->start_address, 8)` (2136) |
| no region at all | `vm_shared_region_get() == NULL` | `error = EINVAL` (2152), no print |

`vm_shared_region_start_address()` — `osfmk/vm/vm_shared_region.c:991`:

```c
sr_first_mapping = shared_region->sr_first_mapping;
if (sr_first_mapping == (mach_vm_offset_t) -1) {
        /* shared region is empty */
        kr = KERN_INVALID_ADDRESS;
} else {
        kr = KERN_SUCCESS;
        *start_address = sr_base_address + sr_first_mapping;
}
```

`sr_first_mapping` is reset to `-1` when the region is created/cleared (`:851`, `:1306`) and set
to the first mapped address inside the map path (`:1815-1816`). So the observed print only means
“nothing mapped yet”; it is the expected first-call state for a fresh exec.

## 2. What dyld does next (the path TCG takes)

`/usr/lib/dyld` (922,912 B, `Mach-O 64-bit arm64 dynamic linker`, extracted to
`/data2/xlt-work/t366/dyld`) contains the syscall stubs:

| symbol | address | body |
|---|---|---|
| `___shared_region_check_np` | `__TEXT` 0x655f0 | `mov x16, #0x126` (294) → `svc #0x80` → `b.lo` success return, else `_cerror_nocancel` (sets errno, returns −1) |
| `___shared_region_map_and_slide_2_np` | 0x65618 | `mov x16, #0x218` (536) → `svc #0x80` → same cerror trampoline |

Call sites in `dyld.dis` (`/data2/xlt-work/t366/dyld.dis`):

| address | enclosing function | call |
|---|---|---|
| 0x2f618 | `dyld4::SyscallDelegate::hasExistingDyldCache(unsigned long long&, …)` (0x2f5f8) | check_np; returns `bool(x0 == 0)` |
| 0x2f680 | `SyscallDelegate::disablePageInLinking` | tail `b` to check_np with `x0 = (unsigned)-1` (DYLD_VM_END_MWL) |
| 0x39b4c | `dyld3::reuseExistingCache` (0x39b14) | check_np, then compares the mapped header with the literal `"dyld_v1   arm64"` |
| 0x3a024 | `dyld3::mapSplitCacheSystemWide` (0x39c7c) | **map syscall 536**, return value stored at 0x3a028 (`mov x23, x0`) |
| 0x3a0f8 / 0x3a104 | `dyld4::deallocateExistingSharedCache` (0x3a0e4) | check_np with `&slot`, then check_np(NULL) to remove the region |

The TCG serial shows the map path being taken with 44 files / 52 mappings:

```
[TCG /data3/xlt-logs/t360/tcg12g-smp1/serial.log]
132: shared_region: … [1(launchd)] check_np(0x16ee6fc60) vm_shared_region_start_address() failed
134: Darwin Ignition Sequence Version 1.0.0: … libignition-51~1538 …
170: shared_region: … [1(launchd)] check_np(0x16ee6f1f0) vm_shared_region_start_address() failed
171: hakios: srmap pid=1 comm=launchd files=44 maps=52 kr=0
```

The xlt run (same image/recipe, JIT default) instead goes:

```
[xlt /data3/xlt-logs/t360/xlt12g-t349recipe/run-jit/serial.log]
146: shared_region: … [1(launchd)] check_np(0x16fbd7c70) vm_shared_region_start_address() failed
147: minisandbox: request 2 (first seen from launchd[1]): allowed
148: pid 1 exited -- exit reason namespace 2 subcode 0xb, description none
154: panic(cpu 0 caller 0xfffffff007837a24): initproc failed to start -- exit reason namespace 2 subcode 0xb
```

(second boot attempt of the same QEMU run: 441 → 443 → 451). `grep -c "hakios: srmap"` is 0 in
all xlt serials checked (t349 12G P2/JIT, t333 7G, t355 runs, t357 12G, t360 xlt runs);
`qemu.err` is 0 B and no `SYNC_FAULT` line is present, so the SIGSEGV was delivered to the guest.

## 3. Kernel side of syscall 536 (the call that never arrives)

`bsd/vm/vm_unix.c:2877` `shared_region_map_and_slide_2_np`:

* argument arrays: `files_count` (`uint32`), `files` (user pointer), `mappings_count`,
  `mappings` (user pointer); all copied in with `shared_region_copyin`.
* limits: `_SR_FILE_MAPPINGS_MAX_FILES = 256` (`:2194`), `SFM_MAX = 256 * 8 = 2048` (`:2860`);
  `files_count == 0` or `mappings_count == 0` returns 0 early (`:2891`, `:2916`).
* slide: `0` when `shared_files[0].sf_slide == 0`; otherwise
  `(read_random() % max_slide) & SLIDE_AMOUNT_MASK` (`:2953-2964`), forced to 0 under
  `bootarg_disable_aslr`. `SLIDE_AMOUNT_MASK` is `~SIXTEENK_PAGE_MASK` = `~0x3FFF` (`:2871-2873`),
  so the slide is a multiple of 16 KiB.
* fixup: every `mappings[m].sms_address += slide_amount`; `sms_slide_start += slide_amount`
  when `sms_slide_size != 0` (`:2975`, `:2986`).
* call `_shared_region_map_and_slide()` (`:2994`) and print the trace:
  `printf("hakios: srmap pid=%d comm=%s files=%u maps=%u kr=%d\n", …)` (`:3000-3003`, trace
  enabled by `static int hakios_sr_trace = 1` at `:79`).

Structs (`osfmk/mach/shared_region.h`):

| struct | line | layout |
|---|---|---|
| `shared_file_mapping_np` | 163 | `sfm_address`, `sfm_size`, `sfm_file_offset`, `sfm_max_prot`, `sfm_init_prot` (8+8+8+4+4 = 32 B) |
| `shared_file_mapping_slide_np` | 171 | `sms_address`, `sms_size`, `sms_file_offset`, `sms_slide_size`, `sms_slide_start`, `sms_max_prot`, `sms_init_prot` (8+8+8+8+8+4+4 = 48 B) |
| `shared_file_np` | 186 | `sf_fd` (int), `sf_mappings_count` (u32), `sf_slide` (u32) (12 B, padded to 16) |

Prot flags (`shared_region.h:207-210`): `VM_PROT_COW 0x08`, `VM_PROT_ZF 0x10`, `VM_PROT_SLIDE 0x20`,
`VM_PROT_NOAUTH 0x40`, `VM_PROT_TRANSLATED_ALLOW_EXECUTE 0x80`.

## 4. Engine semantics checklist (what must match TCG exactly)

These are the observable points between the SVC and the kernel return; any mismatch changes
dyld's branch or the values it consumes.

| # | semantic | exact value / rule | where |
|---|---|---|---|
| 1 | syscall number/ABI | `svc #0x80`, number in `x16`; result in `x0`; **carry set on error**, stub does `b.lo` for success and otherwise calls `_cerror_nocancel` (errno from `x0`, returns −1) | dyld 0x655f0, 0x65618 |
| 2 | check_np (294) error | `x0 = -1`, `errno = ENOMEM (12)`, **no copyout** — the 8-byte slot must keep its previous contents | `vm_unix.c:2116` |
| 3 | check_np success | `x0 = 0`, 8-byte copyout of a 64-bit VA (e.g. `0x16…`) — full 64-bit user VA must work in copyin/copyout | `vm_unix.c:2136` |
| 4 | special args | `DYLD_VM_END_MWL` → 0; NULL → remove region → 0 | `vm_unix.c:2090`, `:2099` |
| 5 | page size | 16 KiB: `ARM_PGSHIFT 14` (`osfmk/arm64/proc_reg.h:1150`), `PAGE_SIZE 16384`, `PAGE_MASK 0x3FFF` (`osfmk/mach/arm/vm_param.h:68-73`); slide info page size is **4096** (`osfmk/vm/vm_shared_region.h:98`) | as cited |
| 6 | map (536) args | 4 args: u32 count, ptr, u32 count, ptr; user pointers, 16 KiB-aligned mappings | `vm_unix.c:2877` |
| 7 | map limits | files ≤ 256, mappings ≤ 2048; 0 → success (0) without mapping | `vm_unix.c:2194`, `:2860` |
| 8 | slide | 0 if `sf_slide == 0`, else random multiple of 16 KiB; applied to every `sms_address` and non-zero `sms_slide_start` | `vm_unix.c:2953-2990` |
| 9 | map failure | `kr != KERN_SUCCESS` → syscall returns −1 with errno (`ENOMEM` for `KERN_RESOURCE_SHORTAGE`/`KERN_NO_SPACE`, `EINVAL` for bad args) and the `hakios: srmap … kr=<n>` trace still prints | `vm_unix.c:2942-3003` |
| 10 | file-backed pages | the mapped file is APFS (vnode pager, `apfs: pagein asks for 32768 bytes at a time (page size 16384)`); page-in must return real file data for file-backed maps so dyld's `"dyld_v1   arm64"` header compare succeeds | TCG serial 131 |
| 11 | mach traps used nearby | `_kernelrpc_mach_vm_map_trap` 15, `mach_reply_port` 26, `thread_self_trap` 27, `task_self_trap` 28, `host_self_trap` 29, `mach_msg_trap` 31, `semaphore_*` 33-39; `mach_vm_map`/`mach_vm_remap` are MIG RPCs over `mach_msg`, not traps | `osfmk/kern/syscall_sw.c:121-150` |
| 12 | errno values | `EINVAL 22` (no region / bad args), `ENOMEM 12` (empty region, resource shortage) | `vm_unix.c:2116`, `:2152` |

Suggested minimal probe for code2 (no engine patch required): trace `svc #0x80` returns for
numbers 294 and 536 under xlt and TCG — record `x0`, `NZCV.C`, and the 8 bytes at the check_np
pointer before/after the call. The first divergence should be visible there (either the
`ENOMEM`/carry pair, or the map syscall never arriving).

## 5. Where the xlt run dies

Sequence under xlt: `check_np` error → `minisandbox: request 2 … allowed` → pid 1 SIGSEGV
(`subcode 0xb`, i.e. signal 11) → `coredump … error 2` → `initproc failed to start`. No
`Darwin Ignition Sequence` print, so the crash is **inside dyld startup**, after the check_np
call and before launchd's entry point. Evidence that it is dyld-side rather than kernel-side:
the kernel survived long enough to log the minisandbox answer and the pid-exit path, and no
engine fault (`SYNC_FAULT`) was reported.

Two consistent hypotheses, both testable with the checklist above:

1. dyld misreads the check_np result (`x0`/carry) or the unwritten 8-byte slot, takes a wrong
   branch, and crashes before building the map arguments.
2. dyld builds the map arguments but crashes in the JIT-translated code before the SVC (a
   JIT-only miscompile at 12G; P2-interpreted kernel code is not involved yet).

Note that the t349 tree (`45c3725`) instead panicked later in `ipc_hash.c:286`, so the table
above is specific to `09e11aa` + p37; do not generalize either panic to "the" Stage 1 failure.

## 6. Unverified / hypotheses

* Which of the three dyld check_np call sites produced the printed line is not proven from the
  serial alone (all three pass a non-NULL pointer at some point).
* The kernel's `check_np` trace only appears in some serials (`t349/12g-xlt/serial.log` has 0
  occurrences), likely because those runs used a kernel build without the `hakios_sr_trace`
  print or died before the call; the reports here quote only serials that contain the line.
* Whether `read_random()` slide selection is byte-identical between engines is not compared here;
  the slide is masked to 16 KiB and any value should be accepted by dyld.
* The 7G xlt runs also never print `hakios: srmap`, so the missing map call is not 12G-specific.

## 7. Evidence index

| artifact | path |
|---|---|
| TCG 12G smp1 serial (has `srmap`) | `/data3/xlt-logs/t360/tcg12g-smp1/serial.log` |
| xlt 12G JIT serial (no `srmap`, SIGSEGV) | `/data3/xlt-logs/t360/xlt12g-t349recipe/run-jit/serial.log` |
| xlt 7G serials (no `srmap`) | `/data3/xlt-logs/t349/7g-smp1-1/serial.log`, `/data3/xlt-logs/t333/7g-smp1-1/serial.log` |
| dyld binary | `/data2/xlt-work/t366/dyld` |
| dyld disassembly | `/data2/xlt-work/t366/dyld.dis` |
| launchd binary | `/data2/xlt-work/t366/launchd` |
| XNU source | `/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/xnu-src/xnu-8796.121.2` |

Reproduce the xlt side with the t349 recipe (pristine 12G image, ESP from `/data2/xlt-work/t133/esp`,
`startup.nsh` = `\EFI\BOOT\BOOTAA64.EFI`) and the `09e11aa` + p37 snapshot; reproduce TCG with
`-M virt -cpu cortex-a76 -smp 1 -m 12G -accel tcg` on the same image.

## 8. Limits

The report maps the kernel/dyld contract and the first observed divergence; it does not identify
the faulting dyld PC, because the guest produced no usable core (`coredump … error 2`) and the
12G xlt run had no fault logging enabled. For a PC-level answer, rerun with `XLT_FAULT_LOG=1`
(`xlt/src/p2.cpp:2679`) and/or `XLT_TRACE`/`XLT_PC_SAMPLE`, and capture `ELR`/`FAR` at the
SIGSEGV; that is the next probe, not a conclusion of this document.
