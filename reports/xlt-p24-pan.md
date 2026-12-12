# P2.4 — PAN (Privileged Access Never) modeling

Task t189 (deps t188). Previous ladder stop: kernel panic `context switch with PAN
disabled @pcb.c:172` after P2 correctly delivered EC 0x00 for the Apple debugger
sentinel `_DebuggerTrapWithState+0x84`. QEMU/TCG proved the guest is right and the
engine's PAN state was wrong.

## Root cause

Two independent defects in the P2 EL model:

1. `MRS PAN`/`MSR PAN` read/wrote a raw boolean instead of PSTATE bit 22.  TCG's
   `aa64_pan_read` returns `pstate & PSTATE_PAN` (0x400000 when set) and
   `aa64_pan_write` stores only bit 22; a probe `msr pan,#1; mrs; ubfx #22`
   returned 1 on TCG and 0 on xlt (the engine returned the raw flag).
2. Exception entry/ERET dropped PAN: `kPstateMask` did not include bit 22,
   `take_exception` forced `0x3c0|0x5`, and there was no SCTLR_EL1.SPAN rule.
3. The asynchronous IRQ entry (`take_irq`, timer/timeslicing path) also forced
   `0x3c0|0x5` and never applied the SPAN rule, so every timer interrupt ran the
   handler with PAN=0 (found after the first 7G rerun still panicked at
   `pcb.c:172` right after the timeslicing messages).

## QEMU ground truth (8.2.2)

* `trans_MSR_i_PAN` (`target/arm/tcg/translate-a64.c:1946`) — `MSR PAN, #imm`
  sets/clears PSTATE.PAN from `imm & 1`; only at EL > 0.
* `aa64_pan_read`/`aa64_pan_write` (`target/arm/helper.c:4574`) — bit-22 encoding.
* `take_aarch64_exception` (`target/arm/helper.c:11249`) — `new_mode |= old_mode &
  PSTATE_PAN`, then if the target is EL1 and `SCTLR_EL1.SPAN == 0` →
  `new_mode |= PSTATE_PAN`.  SCTLR_EL1.SPAN is **bit 23** (`cpu.h:1368`).
* ERET (`target/arm/tcg/helper-a64.c:760`) — `spsr &= aarch64_pstate_valid_mask`
  (PAN included when aa64-pan) and `pstate_write(spsr)`: PAN is always restored
  from SPSR; SPAN does not suppress the restore.
* XNU `machine_switch_context` (`pcb.c:319`) panics when `__builtin_arm_rsr("pan") == 0`.

## Implementation (xlt/src/p2.cpp)

| Piece | Change |
|---|---|
| PSTATE mask | `kPstateMask = 0x005003cf` (PAN bit 22 now carried into SPSR and ERET) |
| Exception entry | preserve old PAN, then set PAN when `(sctlr & (1<<23)) == 0` |
| `MRS/MSR PAN` 0xc213 | read `pstate & 0x400000`; write `(pstate & ~PAN) \| (value & PAN)` |
| MSR encoding | capstone reports the write-side sysreg as 0xda13 (op1=3); accepted as an alias |
| `MSR PAN, #imm` | `pstate_write` case 0x04 (capstone PSTATE code 4) sets/clears bit 22 |
| IRQ entry | `take_irq` preserves the interrupted PAN and sets PAN when `SPAN == 0` (both EL0→EL1 and EL1→EL1 vectors); ERET then restores SPSR.PAN |
| PAN permission | `translate()`/`tlb_lookup()` deny EL1 data accesses to `AP[1]==1` pages when PAN=1 → permission fault (DFSC 0x0C+level) |

ERET inherits the existing `pstate = saved & kPstateMask` path, so restoring PAN
from SPSR needed only the mask fix.

## Fixture: xlt/tests/fixtures/p2/pan/

`start.S` (EL1 entry + vector table with current-EL-SPx sync at 0x200 and
lower-EL-AArch64 sync at 0x400), `pan.c` (tests, MMU table for the permission
case), `link.ld` (0x40080000), `build.sh` (`-march=armv8.2-a`), `expected.txt`.

19 lines:

1. `pan-read-after-1` / `pan-read-after-0` — `MSR PAN,#1/#0` immediate form,
   MRS returns 0x400000 / 0.
2. `pan-reg-read-after-set` / `pan-reg-read-after-clear` — `MSR PAN, Xt` with the
   PSTATE encoding (0x400000 / 0).
3. SPAN=0: `span0-entry-pan=0x400000` (entry set), `span0-spsr-pan=0` (old state
   preserved in SPSR), `span0-eret-pan=0x400000` (ERET restores from SPSR).
4. SPAN=1: `span1-entry-pan=0` (unchanged), `span1-eret-pan=0x400000`.
5. EL0 round trip: `el0-entry-pan=0x400000` (SPAN=0), `el0-spsr-pan=0x400000`
   (EL0 PAN preserved), `el0-eret-pan=0x400000`.
6. PAN permission: AP[1]=1 page 0x80081000→0x40300000; with PAN=1 an EL1 load
   takes EC 0x25 with `pan-page-esr=0x9600000f`, `fsc=0x0f`, `far=0x80081000`;
   with PAN=0 the same load succeeds.

Fixture note: two global results are read through small `noinline` accessors
(`load_pan_entry()` etc.).  With the plain volatile reads clang 18 hoisted the
load above the `svc` in this exact shape and printed stale values; the opaque
calls make the ordering explicit and are harmless otherwise.

## Verification

| Item | Result |
|---|---|
| TCG (serial capture) | 19 lines / 631 B, sha256 `2d36a670bf7acb4779ca59a84bd5e244e8783ca632fc82c3b4dcd4f8b4800d0f` |
| xlt P2 (`XLT_P2_AFTER_PC=0x40080000`) | byte-identical to TCG |
| PAN probe (`msr pan,#1; mrs; ubfx #22`) | TCG=1, xlt P2=1 (was 0) |
| `make -C xlt test` | 21/21 PASS |
| P1 runner | PASS |
| P2 runner | PASS 259/19/419/316/26 B |
| mmu16k TCG / `-M xlt` | 470 B sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` both |
| AAVMF distro 60 s | 78 B sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124) |
| xlt binary | sha256 `077dc187edae227adb011b5601b82e3595cd025ee9e4a9ce01d2ff055cf0da41` (11,675,312 B) |
| QEMU (`xlt/qemu/build-xlt.sh`) | sha256 `ba7537b17d206fc0158ed8819ad6ef2d74760e72731e8664074bfb987ea9880c` |
| pan.elf | sha256 `fd266fccd316f007c241bb90e4b43ae1b68b57e8ef9363fef6fecb81d97943af` (75,632 B) |

`-M xlt` note: the fixture starts in the flat JIT (MMU off) so the first `svc`
hits the JIT's documented lack of a guest exception model and exits 71.  The
P2 interpreter path (and the kernel, which runs with the MMU on) is the
architectural reference; the fixture's engine test accepts the JIT trap.

## 7G boot

Run 1 (23:56, QEMU `8c8ab073`, fresh t145 varstore copy) reached the kernel and
printed Darwin 22.5.0, `VM bootstrap done: 90 maps, 163 entries and 501 holes
left`, Firehose/OSLog/timeslicing — then still panicked at
`context switch with PAN disabled @pcb.c:172` (serial 42,000 B, `== END OF LOG ==`).
The panic arrived right after the timeslicing setup, which pointed at the IRQ
entry path: `take_irq` wiped PSTATE.PAN on every timer interrupt.  Fixed as
described above and re-verified with P1/P2 parity.

Run 2 (00:34, QEMU `ba7537b1`, fresh t145 varstore copy `b5d61568…`, serial
`/data3/xlt-logs/t189/serial-7g2.log`, 2700 s): **passed `pcb.c:172`** — no PAN
panic, no engine trap, stderr empty.  The kernel printed Darwin 22.5.0,
`VM bootstrap done: 90 maps, 163 entries and 501 holes left`, Firehose, OSLog,
log queues and the timeslicing quanta, ending at `mig_table_max_displ = 54
mach_kobj_count = 371` (29,761 B, mtime 00:51:54).  The QEMU process then ended
without a panic line or stderr output (silent host-side exit; exit status was
not captured in this run).

Run 3 (01:07, same build, fresh varstore copy) hit the known flaky DXE
`Pool.c(484): Offset == MaxOffset` assert at 10,995 B (pre-existing boot
flakiness, unrelated to PAN); killed.

Run 4 (01:18, same build, fresh varstore copy `vars-7g4.fd`, exit status
captured): **passed `pcb.c:172`** and ran to `mig_table_max_displ = 54
mach_kobj_count = 371` (29,761 B), then stopped with exit code 70 on a new
instruction class:
`xlt: unsupported P2 instruction 48207d00 at fffffff0072fe918` (kernel
+0x2FA918).  The word decodes as `casp x0, x1, x0, x1, [x8]` — the 128-bit
LSE compare-and-swap pair, which decode_lse deliberately leaves as a host trap
(bit23 clear = CASP).  So PAN is validated end-to-end; the next ladder item is
CASP/CASPA/CASPL/CASPAL 32/64-bit.

Run 2's silent exit at the same serial offset was reproducible as run 4's
CASP stop only after the exit path was captured: run 2 was presumably the same
`48207d00` host exit whose stderr went to a log that was emptied by the
harness restart; run 4 with `rc-7g4.txt` proves the stop is a clean engine
exit (70), not a guest power-off.

## Next kernel stop

Run 4 stop: `casp x0, x1, x0, x1, [x8]` (word 0x48207d00) at kernel +0x2FA918,
exit 70.  CASP/CASPA/CASPL/CASPAL (32- and 64-bit pairs) are the next LSE forms
to implement; they need 128-bit atomicity with the pair compare and two
register results.

## Known gaps

* Flat JIT has no PSTATE/exception model: `MRS PAN` returns 0 via the CLI host
  callback and `MSR PAN` is accepted/ignored; only P2 models PAN.  Documented, not
  used as a parity reference for this class.
* PAN checks data accesses (and AT walks) only; instruction fetch is unaffected,
  matching the architecture.
* Stage-2/EPAN and `MSR PAN` from EL0 (undefined) are not modeled.
