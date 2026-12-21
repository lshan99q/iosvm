# P2.5 V-flag fix verification (t205)

Status: **V-flag PASS**, with two follow-up findings:

1. the t202 snapshot's **JIT** has an independent ADC/SBC carry defect (C=0:
   result+1) that is **already fixed on HEAD** (`97f0bed`), while P2 is
   correct on both trees;
2. the 7G reproduction on the t202 snapshot could **not** be completed:
   `bench.sh --machine xlt` is incompatible with the t202 machine (no ramfb
   device yet), and the shared boot assets
   (`/data3/xlt-work/p2-fixtures`, exposed as `/home/lshan/xlt/p2-fixtures`)
   were emptied by another process (not by this task) during the task, so the
   pristine
   1440 s payload / EDK2 pair no longer exists on this host.

No code was changed for this task (verification only); nothing was committed.

## 1. Target

- Engine snapshot: `d3c8b05e61c57c583c5f9fca0589efc405628a2c`
  (`fix(xlt): compute V and N flags from sign-extended operands`, parent
  `b1298a5`), extracted with `git archive` to `/data3/xlt-work/t205`
  (753 files, clean).
- The fix recomputes V from `int64_t` sign-extended operands with separate
  ADD/SUB overflow conditions and adds the `p2/flags` fixture
  (`xlt/tests/fixtures/p2/flags`, 17 checks: 32/64-bit ADDS/SUBS and
  signed comparisons of `INT_MIN`/`INT_MAX`, subs, cmp/cmn aliases).
- Build: `make -C xlt -j8` -> `/data3/xlt-work/t205/xlt/build/xlt`
  sha256 `2b8870510a4009d2fbbe410a27c1332bbed8b1b0caacfa184a2cf27f5ab7b3a2`,
  11,700,224 B.
- QEMU for `-M xlt`: built from the same snapshot with
  `xlt/qemu/build-xlt.sh` (`QEMU_WORK_DIR=/data3/xlt-work/t205/qw`,
  source symlinked to the pristine tarball tree `/data2/xlt-work/qemu-8.2.2`):
  `/data3/xlt-work/t205/qw/qemu-8.2.2-xlt-build/qemu-system-aarch64`,
  113,832,320 B sha256
  `8e74bb1b07585be457bdd0f68ea8c610a792ffb8e83ede06f7b555fa2593d3fe`.

## 2. Flags fixture parity (four engines)

Fixture ELF `p2/flags` sha256 `78cc2746d9a6…` (17 output lines). All four
engines produce **byte-identical** serial output:

| engine | invocation | serial sha256 | bytes |
|---|---|---|---|
| TCG oracle | `/usr/bin/qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg -m 512M -kernel flags.elf -semihosting -serial file:…` | `f6b2845124e09f1f79b50451746d6e996b17aedf7264cd184bfd5f1db19b8a01` | 17 lines |
| JIT (CLI) | `xlt run <elf>` (`XLT_JIT_MMU` default) | `f6b28451…` | 17 |
| P2 | `XLT_P2_AFTER_PC=0x40080000 xlt run <elf>` | `f6b28451…` | 17 |
| `-M xlt -accel xlt` | t202 QEMU, `-kernel flags.elf` | `f6b28451…` | 17 |

The expected output in `xlt/tests/fixtures/p2/flags/expected.txt` has the
same sha256, so the V/N flag computation on the t202 snapshot is correct on
both the interpreter and the JIT path (and through the embedded engine).

## 3. Random differential test (TCG vs engines)

To probe beyond the deterministic fixture, a 320-case random program was
generated in `/data3/xlt-work/t205/rand` (`gen_randflags.py`, seed
`0x5EED2025`): 200 ADD/SUB cases (32/64-bit mix) + 120 ADC/SBC cases with a
random carry-in; each case prints the result and NZCV. ELF sha256
`c9178dfd…`.

| comparison | equal? |
|---|---|
| TCG `8278ad770cbd6c2d30086a1c55c621dcbfcad9c2a97f6c78c3f64a8f9a8d0254` vs P2 | **identical** |
| TCG vs t202 **JIT** (`f73a5a89…`, also `-M xlt`) | **69/120 ADC/SBC cases differ** |
| TCG vs JIT built from HEAD `97f0bed` (`c6edc044…`) | **identical** (`8278ad77…`) |

All 69 mismatches are `op=adcs|sbcs` with `c=0`: the JIT result is one
larger than the architectural result while NZCV is identical, e.g.

```
case=0x…c8 op=adcs a=0x87b6137445f2e0e4 b=0xa945bef820244533 c=0
  TCG  r=0x30fbd26c66172617 nzcv=0x30000000
  JIT  r=0x30fbd26c66172618 nzcv=0x30000000
```

With `c=1` every ADC/SBC case matches, and all plain ADDS/SUBS cases match.
So the t202 JIT treats the carry-in as 1 on the C=0 path (a distinct defect
from the P2 V-flag bug fixed in `d3c8b05`; the C=1 path and the flag side
effects are correct). HEAD's lazy-flag rewrite (`06b1155`) fixes it — HEAD
JIT output is byte-identical to TCG. This does not affect the t202 V-flag
verification itself, but it is a real parity gap of that snapshot.

## 4. Regression gates on the t202 snapshot

| gate | result |
|---|---|
| `make -C xlt test` | PASS, 23 test binaries |
| `xlt/qemu/p1/run.sh` (QEMU=t202) | PASS (P1 parity/determinism/failure behaviour) |
| `xlt/qemu/p2/run.sh` (TCG 8.2.2 + t202 QEMU) | PASS: mmu 259 B, semihost 19 B, exc 419 B, irq 316 B, exc-off 26 B |
| `p2/mmu16k` fixture | TCG and `-M xlt` both `3e5b9b5401…`, 470 B (ELF `67c4cbec…`) |
| AAVMF distro boot (`-M xlt`, 60 s) | `b143e9d5f0…`, 78 B, rc=124 — identical to baseline |

## 5. 7G reproduction on the t202 snapshot — blocked

### 5.1 bench.sh vs the t202 machine

`xlt/qemu/p2/bench.sh` is from the later P2.5 tree; `--machine xlt` builds

```
-M xlt -accel xlt … -device ramfb -device virtio-tablet-device … 
```

and the t202 machine rejects it:

```
qemu-system-aarch64: -device ramfb: Parameter 'driver' expects a
dynamic sysbus device type for the machine
```

(ramfb / tablet / keyboard support landed in `a254a1e`, later than
`d3c8b05`), so the bench summary is `markers none`, `home not reached`,
serial sha `e3b0c442` (empty). The bench.sh flow therefore cannot be used
unchanged against this snapshot; on the t202 machine the measured run is the
plain `-M xlt` boot.

### 5.2 Shared assets were deleted mid-task

The boot assets are `/home/lshan/xlt/p2-fixtures` -> `/data3/xlt-work/p2-fixtures`.
At the start of this task that tree held `boot/images/{efi64.fd,payload.bin,
payload-1440.bin,vars-base.fd}` (payload.bin 19,969,368 B,
`loader_return_after=1440`). During the task the tree was emptied by
another process; now:

```
$ ls /data3/xlt-work/p2-fixtures
(empty)
$ ls /data3/xlt-work/t406/assets/images
efi64.fd -> …/boot/images/efi64.fd      (broken)
payload.bin -> …/boot/images/payload.bin (broken)
vars-base.fd -> …/boot/images/vars-base.fd (broken)
```

The only surviving copies of `payload.bin` of that size are the **patched**
diagnostic images from t238 (`/data3/xlt-logs/t238/{nop,px,p20}/payload*.bin`,
nop'd CBNZ / panic-format experiments), which are not acceptable for a
baseline run, and the older stale 300 s/900 s payloads. No pristine 19,969,368 B
payload, `efi64.fd` pair and `vars-base.fd` set exists on this host any more
(`/home/lshan/xlt/p2-fixtures` was the only copy; the t406/t416 harnesses
symlinked into it).

A 7G `-M xlt` boot was launched twice against the t202 QEMU before the assets
disappeared (07:27 and 07:42 in `/data3/xlt-logs/t205/run7g`); with the asset
tree gone it produced only the first 136 B of EDK2 banner/escape output and
was stopped. This is an environment loss, not an engine result.

### 5.3 Reference numbers (t198 baseline, engine `ac3f3a2`)

From `reports/xlt-p25-baseline.md` — same payload/firmware, 1 vCPU/7G,
engine = `ac3f3a2` (t202's parent lineage; only the V-flag fix differs):

- `== XNULOADER v3 ==` at 535.33 s, `jumping to f745d4a8` at 690.40 s,
  first `Darwin Kernel Version` at 1104.55 s, `vm_page_bootstrap` at
  1375.45 s;
- engine stops at 1732.28 s with
  `xlt: unsupported P2 instruction 0ea19402 at fffffff007853e04`
  (`mla v2.2s,v0.2s,v1.2s`, kernel `__TEXT+0x84FE04`,
  `_compute_averunnable+0x28`), serial 30,968 B sha
  `1794b7764c977c7875eb78be2100459ad498925657f8bca398e2c15228bfcda9`.

Since the only t202 delta is in `p2.cpp` flag computation (not in the SIMD
path that traps), the expected t202 7G stop remains the same MLA/+0x84FE04
trap; it could not be re-measured here because the assets are gone.

## 6. Follow-ups / P2.5 next steps

1. **Restore the boot assets** (`payload-1440.bin`, `efi64.fd`, `vars-base.fd`)
   into a stable location before any further 7G work; the deletion broke
   every harness that symlinked `/home/lshan/xlt/p2-fixtures`.
2. Re-run `bench.sh --machine xlt --smp 1 --mem 7G` on a snapshot that has the
   ramfb/tablet devices (>= `a254a1e`) to get real marker/PNG/lit/fps rows;
   on the t202 snapshot use the plain `-M xlt` command + serial parsing.
3. The t202 JIT ADC/SBC carry defect (C=0 result+1) is fixed on HEAD by the
   lazy-flag rewrite; keep a randomized ADC/SBC check in the JIT regression
   set so it cannot regress silently (the deterministic flags fixture does
   not exercise ADC/SBC carry-in).
4. The next P2.5 engine blocker after V flags remains the kernel
   `mla v2.2s` at `__TEXT+0x84FE04` (MLA support, `kMla`), then the 12G-era
   launchd page-in/framebuffer work tracked separately.

## Appendix — commands

```
git archive d3c8b05 | tar -x -C /data3/xlt-work/t205
make -C xlt -j8
QEMU_WORK_DIR=/data3/xlt-work/t205/qw ./xlt/qemu/build-xlt.sh
make -C xlt test
QEMU=/data3/xlt-work/t205/qw/…/qemu-system-aarch64 bash xlt/qemu/p1/run.sh
XLT_TCG_QEMU=/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
XLT_XLT_QEMU=/data3/xlt-work/t205/qw/…/qemu-system-aarch64 bash xlt/qemu/p2/run.sh
xlt/build/xlt run xlt/build/fixtures/p2/flags.elf
XLT_P2_AFTER_PC=0x40080000 xlt/build/xlt run xlt/build/fixtures/p2/flags.elf
python3 rand/gen_randflags.py && … # see rand/ for the exact invocations
```
