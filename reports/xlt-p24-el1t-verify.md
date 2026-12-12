# xlt P2.4 — independent verification of the EL1t IRQ-bank fix (t124)

- **Task:** t125 (verify `a27d394` in a clean snapshot)
- **Commit under test:** `a27d394be5f96c9a70eae6c59e525d84b4d7dad3`
  (`fix(xlt): keep EL1t IRQ handlers on SP_EL1`, 2 files, +63 −10:
  `xlt/src/p2.cpp`, `xlt/tests/p2_irq_test.cpp`)
- **Snapshot:** `git archive a27d394 | tar -x -C /data2/xlt-work/t125` (615 files)
- **Host/build:** clang 18.1.3, lld 18.1.3, QEMU 8.2.2 (pristine tarball, sha256
  `847346c1b82c1a54b2c38f6edbd85549edeb17430b7d4d3da12620e2962bc4f3`)
- **Verdict: FAIL (partial)** — the exception-entry half of the fix works, but the
  guest-visible EL1t bank is still wrong after the IRQ; a correct TCG run prints
  `el1t-ok` while the engine prints `el1t-fail`. Details in Findings F1–F3.

## 1. Build and in-tree tests (clean snapshot)

```
make -C xlt -j16                     rc 0   xlt/build/xlt 10,686,744 B
make -C xlt test                     rc 0
  decode_test: 654 checks passed
  exclusive_test: 36 checks passed
  p2_idregs_test: 66 checks passed
  p2_irq_test: 79 checks passed
  vector_engine_test: q load/store smoke passed
  xlt tests: pass (5 test binary(ies))
```

Compiler warnings: 159 lines, all from `/usr/lib/llvm-18` headers; 0 from xlt sources.
Patches applied by `xlt/qemu/build-xlt.sh` (hashes in snapshot):
`0001` `8494ec14dc6f410dee3fdb36878bcebeb39ca0be17e8319ac66c7cfdc6811ab8`,
`0002` `82f760b54a6fe08ddcd399650e33e263317c19ab2d68dd001e49dc14c01f95c1`.

QEMU was rebuilt from the pristine tarball plus those patches
(`QEMU_WORK_DIR=/data2/xlt-work/t125/qemu`, disposable source copy):

- `[1971/1971] Linking target qemu-system-aarch64`, rc 0
- binary `qemu-8.2.2-xlt-build/qemu-system-aarch64` 112,287,424 B,
  sha256 `d4a3ccda1b2a804fcf369c223438406e65f8567f57dc9460da750f543e9f21ba`
- log `/data3/xlt-logs/t125/qemu-build.log`

## 2. EL1t reproducer (scratch, not in-tree)

t124 did not commit a standalone ELF fixture (its regression is the in-tree
`p2_irq_test` EL1t case), so exp built one in `/data2/xlt-work/t125/el1t/`:

- `start.S`: multibyte vector table; **EL1t IRQ slot at +0x80** and EL1h control
  slot at +0x280 both branch to `irq_entry`, which saves x0–x30 on the exception
  SP, calls `irq_handler_c(sp_at_entry)` and `eret`s.
- `main.c`: GICv3 init, 8-qword canary at `0x400fd000`, timer `TVAL=625000`
  (~10 ms), `SP_EL0=0x400ff000`, `msr spsel,#0`, `DAIFClr`, loop until the IRQ
  count becomes 1; the handler records SPSR/ELR/SP/SP_EL0, checks the canary,
  disables the timer and EOIs. The program ends with `el1t-ok` or `el1t-fail`
  and exits with 0.
- ELF `el1t.elf` sha256
  `c4c2f737148ece70b37946f97a77264a8f15b29af8307ca3698ef833b1ddfd11`.

TCG oracle command (pristine build, run 3×):

```
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 256M \
  -kernel el1t.elf -serial file:... -accel tcg
```

## 3. TCG vs xlt

| run | stdout sha256 (full) | result |
|---|---|---|
| TCG ×3 | `233c4977ea5510160487ac37eb7f14f82e04cfcbf0b7be79cf54316907992df5` | `sp_after_switch=0x400ff000`, `sp_after=0x400ff000`, `canary_ok=0x1`, `sp_ok=0x1`, `mode_ok=0x1`, `rec0 spsr=0x80000344 elr=0x40081164 sp=0x40092170 sp_el0=0x400ff000`, **`el1t-ok`** |
| xlt CLI `/data2/xlt-work/t125/xlt/build/xlt run el1t.elf` ×3 | `aea121626818eafedba827b2d101422e45fca879a28437ab2d45ba12989894e9` | `sp_after_switch=0x40092270`, `sp_after=0x40092270`, `canary_ok=0x1`, **`sp_ok=0x0`**, `mode_ok=0x1`, `rec0 spsr=0x80000344 elr=0x40081174 sp=0x40092180 sp_el0=0x40092270`, **`el1t-fail`** |
| xlt QEMU `-M xlt -accel xlt` | same as CLI (`aea12162…`) | same `el1t-fail` |

Both xlt paths are deterministic (3/3 identical), so this is an engine defect, not
a flaky run. The debug variant and the minimal probe are in the scratch dir:

- `el1t_dbg.elf` (sha256 `92c40e16…`): same switch instructions, prints the bank
  values immediately after `msr spsel,#0` and exits, no IRQ. xlt output
  `sp_after_switch=0x400ff000`, `sp_el0_read=0x400ff000`
  (sha256 `51764820cf439180daa3111b34ae3e4eb02e58e65aba377cc56604c0941b449c`).
- `probe.elf` (sha256 `74d83bb1…`): pure-asm bank probe. xlt QEMU output
  (sha256 `9312228d…`) shows `msr SP_EL0` and `msr spsel,#0` work
  (`sp=0x400ff000`), but after `mov sp,x4` at EL1t `mrs sp_el0` still reports the
  old `0x400ff000` while `mov sp` reads `0x400ee000` (probe line 5).

## 4. Findings

### F1 — high: EL1t bank restore after the IRQ is still wrong

The handler is entered on SP_EL1 (`sp=0x40092180`, main SP `0x40092270`) and SPSR
is `0x80000344` (M=4 = EL1t), so the exception-entry half of t124 works. But the
handler's `mrs sp_el0` reads `0x40092270` (a stale SP_EL1 value) instead of
`0x400ff000`, and after ERET the guest's `sp_after`/`sp_after_switch` are also
`0x40092270`; `sp_ok=0` and the fixture prints `el1t-fail`. The interrupted EL1t
frame is therefore not restored to the EL1t bank on return.

### F2 — high (hypothesis with strong evidence): stale SP write-back by the JIT

`XLT_TRACE` over `0x40081154..0x4008115c` (the first instructions after
`msr spsel,#0`) shows `pstate=0x3c4/0x344` (EL1t) while `CpuRegs.sp` is still
`0x40092270`; i.e. the PSTATE switch happened but the SP value visible to the
engine (and later saved into SP_EL0 by IRQ entry) was rolled back. The same
switch sequence prints the correct `0x400ff000` when the block ends right after
the switch (`el1t_dbg.elf`), and `XLT_OPT=0/1/2/3` all reproduce the failure in
the full fixture. This points at the JIT block caching `CpuRegs.sp` at entry and
writing that stale value back at block exit after `xlt_pstate_write` /
`xlt_sysreg_write` helpers have changed the bank, instead of reloading the live
`CpuRegs.sp` after a mid-block helper call.

Suggested engine-side checks: reload `regs->sp` (and the active-bank shadow)
after every helper that may change it (`xlt_pstate_write` SPSel,
`xlt_sysreg_write` SP_EL0/SP_EL1), or keep SP in memory across helper calls;
verify the block epilogue does not store a stale cached SP over the switch.

### F3 — medium: `mov sp` at EL1t does not sync the SP_EL0 shadow

In `probe.elf`, after `mov sp,x4` executed while in EL1t, `mrs sp_el0` still
returns the pre-`mov` value. A `mov sp` in the lifted code apparently writes the
`CpuRegs.sp` field directly instead of going through the banked write path used
for other registers.

### Context note

A 3-IRQ version of the fixture hangs: the engine delivers exactly one P2IRQLIFE
(`deliver id=27 … pstate=344 sp=400920c0`, one IAR, one EOI) and does not re-pend
while the timer line stays asserted (t118 lifecycle limitation), so the fixture
was reduced to a single IRQ. This is not counted against t124.

## 5. Regression gates (clean snapshot)

- P1 parity: PASS, log sha256
  `6ec514083f8a127e3eadd2b915e83f6adf2b9e84dfc86050ae451a5addbf164d`.
- P2 parity: PASS, 259/19/419/316/26 B, log sha256
  `96b8362308d6643313be85270e5501252080195febdfa2a3267e060ecfadc530`.
- Distro boot 60 s: 78 B sha256
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`
  (AAVMF banner, rc 124) — matches the expected baseline.
- DEBUG M0, 2G, `-M xlt -accel xlt` (2 runs):
  - run 1: **10,238 B** sha256
    `3c2a3b06a77cff6846ad9663fe5c3c315eeb2dd7d99e710aadd7ffbb99ac3f6c`,
    last line `ASSERT [DxeCore] .../BaseLib/LinkedList.c(594): !IsListEmpty (Entry)`
    after `DriverHealthManagerDxe.efi`; 26 `Loading driver` lines.
  - run 2: see `/data3/xlt-logs/t125/debug/serial-2.log`
    (final byte count/sha recorded there; the run reached the same
    post-driver-load window).
  - The t119 symptom is gone: no `Synchronous Exception`, no `0xBFD2CEF4`, no
    EL1t fault in either run. The pool/list corruption assert still occurs at a
    nondeterministic site (LinkedList vs StackCheck), i.e. this verification does
    not claim the underlying corruption is fixed; it only shows the EL1t
    synchronous-fault symptom no longer reproduces.

## 6. Artifacts

| artifact | sha256 |
|---|---|
| `xlt/build/xlt` | `e027b212ba36b638a020798f42db723e6a11315b7f09919b62c87e29b6a56210` |
| QEMU xlt build | `d4a3ccda1b2a804fcf369c223438406e65f8567f57dc9460da750f543e9f21ba` |
| `el1t.elf` | `c4c2f737148ece70b37946f97a77264a8f15b29af8307ca3698ef833b1ddfd11` |
| TCG stdout (×3) | `233c4977ea5510160487ac37eb7f14f82e04cfcbf0b7be79cf54316907992df5` |
| xlt CLI stdout (×3) | `aea121626818eafedba827b2d101422e45fca879a28437ab2d45ba12989894e9` |
| xlt QEMU stdout | `aea121626818eafedba827b2d101422e45fca879a28437ab2d45ba12989894e9` |
| `el1t_dbg.elf` | `92c40e163a19345bb1da232fe4524bfdea0d765fb0ba41f160ca40fa30c17380` |
| `probe.elf` | `74d83bb14b449582b409e197880d35f3ce75042a300482d4307a431d27d711bd` |
| p2 parity log | `96b8362308d6643313be85270e5501252080195febdfa2a3267e060ecfadc530` |
| p1 parity log | `6ec514083f8a127e3eadd2b915e83f6adf2b9e84dfc86050ae451a5addbf164d` |
| distro serial | `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` |
| DEBUG serial run 1 | `3c2a3b06a77cff6846ad9663fe5c3c315eeb2dd7d99e710aadd7ffbb99ac3f6c` |

Raw logs: `/data3/xlt-logs/t125/`; scratch fixtures/scripts:
`/data2/xlt-work/t125/el1t/`. Nothing outside `reports/` was added to the repo.

## 7. Recommendation

Do not accept t124 as complete for P2.4 yet. Keep its exception-entry change
(handler now lands on SP_EL1 with M=4), but fix the guest-visible bank
restore — the stale SP write-back after bank-switching helpers (F2) and the
`mov sp` SP_EL0 shadow (F3). Re-run this fixture afterwards: a passing engine
must print the TCG hash `233c4977…` (or at least `sp_ok=0x1 … el1t-ok`), and the
DEBUG M0 two-run check should confirm the 0xBFD2CEF4 symptom stays gone while the
separate pool/list corruption is handled in its own task.

Reproduce:

```
cd /data2/xlt-work/t125
make -C xlt -j16 && make -C xlt test
./xlt/build/xlt run el1t/el1t.elf            # expect 233c4977… after a fix
qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 \
  -smp 1 -m 256M -kernel el1t/el1t.elf -nographic -monitor none
```
