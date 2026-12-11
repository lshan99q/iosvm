# EXTR fix verification and the 12G launchd truth (t360)

Independent re-verification of commit `a3c32a91bf3f609aab32178c5a00090384ad207f`
(EXTR shift direction in the P2 interpreter), built from a clean snapshot, plus a
fresh 12G `-smp 1` observation of the `-M xlt` launchd stop. The TCG figures in
Section 5 are an incidental control run, not part of the gate.

## 0. Status

| Item | Value |
|---|---|
| Snapshot | `git archive a3c32a9` (895 files, parent `ebbd144`; 6 files +160/−1) |
| Engine binary | `xlt/build/xlt` sha256 `969613e5…` |
| QEMU binary | `qemu-8.2.2-xlt-build/qemu-system-aarch64` sha256 `90987878…` (118,018,608 B) |
| QEMU patches | `0001-accel-add-xlt-accelerator` … `0004-hw-arm-xlt-cooperative-smp` applied to pristine 8.2.2 |
| Unit tests | `make -C xlt test` 38/38 pass |
| EXTR parity | TCG = JIT = P2 = expected, sha256 `66ae2e00…` |
| 12G xlt smp1 (pristine image) | launchd exec, then pid1 SIGSEGV (`namespace 2 subcode 0xb`) -> `panic(cpu 0 caller 0xfffffff007837a24): initproc failed to start`; serial 37,131 B, sha `dca45ea7…`; markers loader +40/darwin +46/pages +46/mac +68; duration 135 s |
| 12G xlt smp1 (stale image, first attempt) | `errno 8` `@kern_exec.c:7161` at +117 s; serial 12,383 B; image APFS region sha `a8294694…` vs pristine `3c5c5300…` (artifact) |
| Verdict | EXTR fix verified; 12G single-vCPU launchd truth recorded (no SIGSEGV, no `hello from launchd.1`) |

## 1. What the fix changes

`a3c32a9` is one behavioural change plus a regression fixture:

- `xlt/src/p2.cpp` (4 lines): the interpreter's `extr` used the JIT's shift
  direction; the architectural result is `concat(Rn:Rm) >> lsb`, so the
  register pair must shift right by the immediate (the W form operates on
  32 bits).
- `xlt/qemu/p2/run.sh`: adds an `extr` three-engine check (TCG reference,
  JIT via `xlt run`, P2 via `XLT_P2_FORCE=1 xlt run`).
- `xlt/tests/fixtures/p2/extr/{start.S,expected.txt,build.sh,link.ld}`: five
  cases — W form lsb 24 (`0x1c0`), lsb 8 (`0x340000ab`), lsb 0 (`0x9abc`),
  X form lsb 24, and a mixed X-form case. Output lines are `extr-w24-ok`,
  `extr-w8-ok`, `extr-w0-ok`, `extr-x24-ok`, `extr-xmix-ok`.

## 1.1 Scope of the fix

`a3c32a9` changes only the P2 interpreter (`xlt/src/p2.cpp`) and adds the three-engine
fixture; the JIT decoder/lifter/codegen path is untouched. A 12G run that executes
through the JIT is therefore expected to behave identically before and after this
commit -- an unchanged stop is not a regression from the EXTR fix. The difference
between the t349 build and `a3c32a9` in Section 3.2 comes from other commits in
between, not from `a3c32a9`.

## 2. EXTR parity, three engines

Fixture ELF sha256 `9cf1c26f2203e5f83fc57cb732ae49052d43d5a1e7abde9c8be7d4f359fa0816`,
built with `xlt/tests/fixtures/p2/extr/build.sh`.

| Engine | Command | Output | sha256 (bytes) |
|---|---|---|---|
| TCG | `qemu-system-aarch64 -M virt -accel tcg -cpu cortex-a76 -smp 1 -m 256M -kernel extr.elf -display none -serial stdio -semihosting` | 5 lines on **stderr** (semihosting), rc=1 | `66ae2e00…` (59 B) |
| JIT | `xlt/build/xlt run extr.elf` | 5 lines on stdout, rc=0 | `66ae2e00…` (59 B) |
| P2 | `XLT_P2_FORCE=1 xlt/build/xlt run extr.elf` | 5 lines on stdout, rc=0 | `66ae2e00…` (59 B) |
| Expected | `xlt/tests/fixtures/p2/extr/expected.txt` | same 5 lines | `66ae2e00…` (59 B) |

TCG needs `-semihosting`; without it the fixture times out with empty stdout.
The TCG rc=1 is the fixture's semihosting exit code, not a failure.

### Suites

- `make -C xlt test`: `xlt tests: pass (38 test binary(ies))`.
- `xlt/qemu/p2/run.sh` (QEMU built here): `run.sh: PASS`.
  - P1 parity PASS.
  - P2.1/P2.2/P2.3 six values: mmu 259 B, semihost 19 B, exc 419 B,
    irq 316 B, exc-off 26 B, uaddlp 759 B, all TCG ≡ xlt.
  - mmu16k / distro snapshots unchanged from the previous run.

Logs: `/data3/xlt-logs/t360/tests-p1-p2.log`, `/data3/xlt-logs/t360/build-*.log`.

## 3. 12G `-M xlt -smp 1`: two recipes, one truth

### 3.1 Stale-image artifact (`errno 8`)

The first single-vCPU attempt used `xlt/qemu/p2/xlt12g-capture.sh` with the 12 GiB
sparse template `/data3/xlt-work/t339/ram12g.img`. That template is not pristine:
the APFS region (file offset `0xBC000000`, length `0x93A04000`) hashes to
`a8294694…`, not the reference `3c5c5300…`, because guest writes from earlier runs
persist in the memory-backend file. On that image the kernel stops at

```
load_init_program: failed loading /sbin/launchd: errno 8
panic(cpu 0 caller 0xfffffff007831858): Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161
```

at +117 s (serial 12,383 B sha `2802aa8f…`; screendumps black/logo only). That
run is an image-provenance artifact, not a property of the current engine.

### 3.2 The t349 recipe (pristine `system.apfs`)

Rebuilt image, exactly as t349/t357 did:

```
truncate -s 12G ram12g.img
dd if=.../userland/system.apfs of=ram12g.img bs=1M seek=$((0xBC000000/1048576)) conv=notrunc,sparse
truncate -s 12G ram12g.img        # APFS region sha256 3c5c530070562f0acae6b33486ea64e7e1a5e099443566f393bb18e1ca755779
cp -a /data2/xlt-work/t133/esp esp; printf '\EFI\BOOT\BOOTAA64.EFI\n' > esp/startup.nsh
boot.sh --machine xlt --smp 1 --mem 12G --vars $ASSETS/images/vars-base.fd --vars-fresh \
        --esp esp --ram-img ram12g.img --timeout 900 --out run-jit
```

with the snapshot `boot.sh`, the `a3c32a9` QEMU (`90987878…`) and fresh vars.

Result (`/data3/xlt-logs/t360/xlt12g-t349recipe/run-jit`): markers loader +40 s,
darwin +46 s, pages +46 s, mac +68 s; `lsd`/`frames`/`home` FAIL; serial 37,131 B,
sha `dca45ea71898b47ed9ff9709e2ca695be15daeb1ac80ad1e08dad0d79e11da37`; duration
135 s. The log contains two boot attempts inside one QEMU run (panic -> reset ->
identical panic).

Serial sequence at the stop:

```
hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development   # +65.2 s
hakios: exec pid=1 path=/sbin/launchd                                  # +66.7 s
shared_region: ... check_np(...) vm_shared_region_start_address() failed
pid 1 exited -- exit reason namespace 2 subcode 0xb, description none
coredump (launchd, pid 1): failed to open core dump file ... error 2
panic(cpu 0 caller 0xfffffff007837a24): initproc failed to start -- exit reason namespace 2 subcode 0xb
```

`namespace 2 subcode 0xb` is signal 11 (SIGSEGV): with pristine media the engine
does execute `/sbin/launchd`, and initproc then dies before `hello from
launchd.1`; there is no `SYNC_FAULT` line (`qemu.err` is 0 B) and no `frames`
marker. Caller `0xfffffff007837a24` is `_proc_prepareexit + 0x18`.

This matches code2's r11 on `a3c32a9` (launchd runs, pid 1 SIGSEGV). It does not
match t349's own 12G JIT log (`ipc_hash.c:286` panic): t349 ran tree `45c3725`,
so the divergence is an engine/QEMU-revision delta between `45c3725` and
`a3c32a9`, not an image difference. Pinning it down needs a build bisect
(t349 build vs `a3c32a9`); the run below is the apples-to-apples reference for
that bisect.

### 3.3 Reading the result

- The earlier `errno 8` was a stale-image artifact and must not be quoted as the
  single-vCPU stop of the current build.
- With pristine media, `a3c32a9` 12G smp1 JIT reaches launchd exec and stops with
  pid-1 SIGSEGV; this is the stop to align with code2 and with any later bisect.
- The 4-vCPU SIGSEGV (`hello from launchd.1`, `SYNC_FAULT`) remains a different,
  later stop and is not reproduced at `-smp 1`.

## 4. Symbol note for the xlt assert caller

The `IOKitBSDInit.cpp:1042` report cites caller `0xfffffff007aed1c0`. In the
prebuilt kernel that address is inside `___btref_invalid + 0x24`, 8 bytes
before `___btlib_remove_notfound_panic` (nearest-symbol bracket; Mach-O symbol
sizes are absent, so this is approximate). The TCG panic caller below,
`0xfffffff0072eacd4`, lands in `_hw_lck_ticket_contended + 0x164`.

## 5. TCG control (incidental, concurrent load)

Three TCG boots were run in parallel against the same asset set and stopped at
17:37. Load was shared with another 12G run, so treat times as qualitative.

| Run | Result |
|---|---|
| 12G smp1 | **PASS home screen at +1192 s**; shot 299,722 B, lit 0.4324; `frames` marker +79 s; serial 454,596 B sha `483b6681…` |
| 12G smp4 | `frames` +660 s; then `Attempting to forcibly halt cpu 0/1/2`, `cpu N failed to halt with error -5: halt not supported for this configuration`, debugger sync timeout, `panic(cpu 3 … ): Ticket spinlock[0xfffffff007b68c80] timeout … @lock_ticket.c:437`; serial 398,441 B sha `068a22d8…` |
| 7G smp4 | `frames` +740 s; SpringBoard and app execs continue past `BSD root`; serial 959,925 B sha `d37c85d5…` when stopped |

Two takeaways: the `failed to halt with error -5` message is guest-side and
appears on TCG too (so it is not xlt-specific); and TCG 12G smp4 can also die in
a spinlock panic under load — the xlt `IOKitBSDInit` assert must be compared to
this class of TCG failure, not to a guaranteed home screen.

## 6. Artifacts

- `reports/xlt-p25-extr-verify.md` (this file).
- Logs and images: `/data3/xlt-logs/t360/` — `extr2-*.{out,err}`,
  `tests-p1-p2.log`, `build-*.log`, `xlt12g-smp1/` (serial, shots, command),
  `tcg12g-smp1/`, `tcg12g-smp4/`, `tcg7g-smp4/`.
- Snapshot: `/data3/xlt-work/t360/snap`; QEMU source/build:
  `/data2/xlt-work/t360/qemu/`.

## 7. Limits

- The 12G runs are single attempts; xlt stops are known to be run-to-run
  sensitive (7G showed one flake in three). The t349-recipe log covers two boot
  attempts in one QEMU run; both stop identically.
- The TCG control runs were concurrent and killed manually, so Section 5 is
  evidence of behaviour, not a timing baseline. `failed to halt with error -5`
  appears on TCG too (`tcg12g-smp4`), i.e. it is guest-side behaviour, not an
  xlt-specific failure.
- HMP `info irq` exposes no counters on this TCG build, so IRQ frequency at the
  exec window was not measured; CPU state there is described only by PC
  sampling (kernel idle PCs `0xfffffff0074644a4/4508/4739e4` alternating with
  EL0 user PCs) and by serial cadence (continuous log growth, no silent
  post-exec window on TCG smp1).
