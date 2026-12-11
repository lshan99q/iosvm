# t367 — 12 GiB Stage-1 baseline: xlt smp1, 2026-12-10

**Verdict: xlt 12G `-smp 1` is deterministic at the Stage-1 edge — 3/3 runs stop at
`shared_region ... check_np ... vm_shared_region_start_address() failed` → `pid 1 exited -- exit
reason namespace 2 subcode 0xb` (SIGSEGV) → `initproc failed to start` panic at +111…+119 s.
No `srmap`, no frames, no home, no engine trap.** TCG 12G `-smp 1` is the control.

- Task: t367, attempt `7ded0dda-41ce-4392-9e50-5f5aea7f78ad` (exp)
- Clean snapshot: `git archive 123e0ac` → `/data3/xlt-work/t367/verify` (896 files)
- Engine: xlt `b55f2255c0922900d60db4fc…` (191 warnings, 4 non-LLVM), tests not rebuilt here
- QEMU: patches 0001–0004, pristine 8.2.2, binary 118,014,456 B `4c3dab1a…`
- Assets: t133 ESP + `p2-fixtures` efi64/vars-base/payload; fresh vars per run
- 12G image: `system.apfs` 2,476,752,896 B sha256 `3c5c5300…`, written at **0xBC000000 =
  seek=3008 MiB** into a sparse 12 GiB file; x1–x4 + tcg images verified to carry the same APFS
  region. (A first batch used seek=3072 = 0xC0000000 and was discarded; lesson recorded.)
- Logs: `/data3/xlt-logs/t367/` (xlt-smp1-r1/r2/r3, xlt-smp1-faultlog, tcg-smp1-r1)

## 1. xlt 12G smp1 — three fresh-vars runs

| run | wall (s) | serial bytes | serial sha256 (short) | panic after | last shot (size/lit/sha) | stop |
|---|---|---|---|---|---|---|
| r1 | 215.4 | 13,236 | `c8d0be5f…` | +119 s | 1125×2436 / 0.0985 / `56bab1d0…` | shared_region→SIGSEGV 0xb→panic |
| r2 | 116.8 | 16,332 | `add2e0a5…` | +112 s | 1125×2436 / 0.0985 / `56bab1d0…` | same |
| r3 | 119.0 | 13,402 | `32628cc1…` | +111 s | 1125×2436 / 0.0985 / `56bab1d0…` | same |

All three produce the identical shot sequence: 640×480 `15e7d086…` (t0) → 800×600 `c3b3d73f…`
(lit 0) → 1125×2436 `32192932…` (lit 0) → 1125×2436 `56bab1d08bbcf8c3` (lit **0.0985**). The
1125×2436+HOME rule requires lit ≥ 0.30, so these are "booted, no home".

Serial tail (r1, lines 147–154):

```
minisandbox: request 2 (first seen from launchd[1]): allowed
pid 1 exited -- exit reason namespace 2 subcode 0xb, description none
coredump (launchd, pid 1): writing core to /private/var/cores/launchd.core
coredump (launchd, pid 1): failed to open core dump file ...: error 2
panic(cpu 0 caller 0xfffffff007837a24):  initproc failed to start -- exit reason namespace 2 subcode 0xb
```

and immediately before it (line 145):

```
shared_region: 0x792af88a25bdb45f [1(launchd)] check_np(0x16eeb3c70) vm_shared_region_start_address() failed
```

`shared_region` appears exactly once in every run (r1/r2/r3/faultlog); `srmap` appears in none.
The kernel's own exec path did run: `load_init_program … /sbin/launchd` → `hakios: exec pid=1
path=/sbin/launchd`.

Serial byte spread (13.2–16.3 kB) is **not** a different stop: r2 additionally prints the kernel
VM-map block and a second Darwin banner before the same `shared_region`/coredump/panic lines; the
stop class, panic string and final shot hash are identical.

## 2. Fault log (`XLT_FAULT_LOG=1`, one extra run)

Same image class, fresh vars, timeout 400 s: serial 13,307 B `403319f7…`, panic +111 s, last shot
`56bab1d0…`. `qemu.err` recorded four synchronous faults (all before the launchd SIGSEGV):

| EL | EC | ISS | ELR | FAR |
|---|---|---|---|---|
| EL1 | 0x25 | 0x46 | `fffffff007afe2fc` | `fffffff404040000` |
| EL1 | 0x25 | 0x47 | `fffffff007afe178` | `fffffff404084000` |
| EL0 | 0x24 | 0x4f | `00000001011d7418` | `0000000101208000` |
| EL0 | 0x24 | 0x4f | `00000001011d7418` | `000000010120c000` |

The EL1 pair is a kernel data abort (DFSC 0x6/0x7); the EL0 pair is a userland **write permission
fault at level 3** (EC 0x24, ISS 0x4f, WnR=1, FAR `0x101208000`/`0x10120c000`, PC `0x1011d7418`).
That is the page-fault signature that can become the launchd SIGSEGV (subcode 0xb). It is the
closest engine-side evidence of the Stage-1 failure; no engine trap message (unsupported/panic)
exists in these runs.

## 3. TCG control (pristine QEMU 8.2.2, `-M virt,gic-version=3`)

Command: `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 -M virt,gic-version=3 -cpu
cortex-a76 -smp 1 -m 12G -memory-backend=ram -accel tcg,tb-size=1536 -kernel … -pflash …`
plus the same ESP/payload and the local capture copy (`xlt12g-capture-tcg.sh`,
`--timeout 2100`). Result: **PENDING — this section is filled after the single run finishes**
(expected ~+1,260 s home per t341; the run started 19:04:56 and is still in boot screenshots).

## 4. Repeatability verdict

- xlt: 3/3 same stop, same final shot hash, panic 111–119 s. Serial-size flake only from extra
  kernel prints; stop class deterministic.
- No `srmap`/frames/home in any xlt run; `check_np` failure is the terminal kernel event.
- TCG: pending; earlier 12G smp1 reference (t341, same recipe) reached home at +1,260 s with
  308,329 B / lit 0.4275.

## 5. Limits

- This is a baseline, not a fix verification: no engine code was changed; evidence is read-only.
- The tcg run's host is shared (load ~7–8); wall times include contention.
- The fault log records only engine-injected synchronous faults; a SIGSEGV delivered by the guest
  kernel after a correctly-injected permission fault is not itself logged by xlt.

## 6. Gates

`python3 tools/provenance-check.py --root .` and `python3 tools/check-links.py` are re-run at
hand-off; this report adds no tracked files.
