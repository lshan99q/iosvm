# t315 — TCG truth for `_skmem_sysctl_init+0x18`

Task: t315 (exp), 2026-12-09. TCG ground truth at the first `_skmem_sysctl_init`
store, compared with xlt's IRQ-2281 / sync-fault scene. Scratch only, no repo
source changes.

## TL;DR

- TCG executes the store `str w8,[x0]` at `fffffff0076f76c8`
  (`_skmem_sysctl_init+0x18`) with `x0` = a **valid, mapped kernel heap VA**
  returned by `_skmem_get_sysctls_obj(0)`; three boots returned
  `0xfffffff1d4000000`, `0xfffffff9cc030000`, `0xfffffff295f2c000` (16 KiB
  aligned, different every boot). The breakpoint at `+0x1c` (after the store)
  was hit with `x8 = 3`, so the store itself succeeded (page translated).
- xlt faults at the same store with `x0 = 0xfffffff2ea01c000`
  (16 KiB aligned, same heap family), `x8 = 3`, and its page-table walk shows
  **`L2 desc = 0`** for that VA. `x0` is therefore a plausible heap pointer,
  not a corrupted register: the page **was not mapped in xlt's page tables at
  fault time** ("页从未映射" branch), not "IRQ restore lost x0".
- The IRQ/ERET mismatch is real but is an engine bookkeeping defect:
  `irq=2186/eret=2185/ex=1`. The nested dump's `elr` is the **interrupted
  thread's PC**, not the handler PC (`_ml_...`/`_lck_mtx_lock` symbols), and
  the interrupting IRQ was an **EL1t** timer IRQ (PSTATE 0x400204 = EL1t,
  D+V set), vector = VBAR+0x80 (EL1t IRQ), handler on SP_EL1.

## 1. TCG setup (pristine QEMU, gdbstub)

```
qemu-8.2.2-build/qemu-system-aarch64 \
 -M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 4 -m 7G -net none \
 -drive if=pflash,format=raw,readonly=on,file=.../boot/images/efi64.fd \
 -drive if=pflash,format=raw,file=<fresh copy of vars-base.fd> \
 -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 \
 -device virtio-blk-device,drive=esp0 \
 -device loader,file=.../boot/images/payload.bin,addr=0xF0000000,force-raw=on \
 -display none -monitor none -no-reboot -serial file:... -gdb tcp::1238 -S
```

Notes:
- `-M virt` **without** `gic-version=3` makes the release firmware/kernel shut
  down immediately after `jumping to f745d4a8` (serial ~2.97 KB, no kernel
  log). GICv3 is required.
- High kernel VAs need hardware breakpoints; `hbreak` worked. Software
  breakpoints cannot be inserted while the kernel runs with its own MMU on.

## 2. TCG observations at `_skmem_sysctl_init`

Disassembly (kernel.macho, VA):

```
fffffff0076f76b0 <_skmem_sysctl_init>:
  stp x29, x30, [sp,#-0x10]!
  mov x29, sp
  mov x0, #0
  bl  _skmem_get_sysctls_obj          // returns the object pointer in x0
  cbz x0, +0x670
  mov w8, #3
  str w8, [x0]                        // +0x18, the xlt faulting store
```

`hbreak *0xfffffff0076f76c4` (after the call) and `hbreak *0xfffffff0076f76cc`
(after the store) results:

| boot | x0 at +0x14 | SP | LR / caller | hit +0x1c |
|---|---|---|---|---|
| A | `0xfffffff1d4000000` | `0xfffffffbc932bc20` | `0xfffffff007ac3ba4` (`_PE_parse_boot_argn_internal+0xf0`), frame `_skywalk_init+0x5e4` | n/a |
| B | `0xfffffff9cc030000` | `0xfffffff9d2037c10` | `0xfffffff0076f76c0` / `+0x10` | n/a |
| C | `0xfffffff295f2c000` | `0xfffffff5c60e3c10` | `__skmem_sysctl_init+0x10` frame `0xfffffff0079103dc` | **hit, x8=3** |

- Serial at the hit: ~8.1 KB, last lines `dlil_init: ... scheduled at least once.`
- In boot C the post-store breakpoint was reached with `x0` unchanged and
  `x8 = 3`, proving the TCG page for `x0` is mapped and the store completes.
- QEMU's gdbstub cannot read arbitrary guest VAs (`x/4gx $x0` reports
  `Cannot access memory` even for the mapped object in boot B), so the
  post-store breakpoint is the mapping evidence.

## 3. xlt side (e032bee, RELEASE 7G, `-smp 1`)

Run `XLT_IRQ_LIFE=1 XLT_FAULT_LOG=1 XLT_P2_EXC=1`, rc=70, wall 68.2 s, serial
7,983 B. Engine counters: `irq=2186/eret=2185/ex=1` (this run; the count is
boot-dependent — 2280/2281 in the t313 runs), i.e. exactly one IRQ taken
without a matching ERET before the sync abort.

```
xlt: nested exception cpu=0 ec=25 iss=46 pc=fffffff0076f76c8
     far=fffffff2ea01c000 vbar=fffffff007459000 sctlr=3454593d
     elr=fffffff0072e5aa0 sp=fffffffbcaa9bc10 x0=fffffff2ea01c000 x8=3 halted
xlt: walk ... ttbr1=000000018fa19000 tcr=00000022a51a251a
     L1 pa=... index=0cb desc=380000018fa2c003
     L2 pa=... index=150 desc=0000000000000000
```

- `pc = +0x18` = the same store as TCG; `x8 = 3` = TCG's stored value;
  `x0 = far = 0xfffffff2ea01c000` = 16 KiB aligned heap-family VA.
- The walk finds a valid L1 descriptor and an **empty L2 descriptor** for the
  VA → the page is absent from xlt's guest page tables at the fault.

## 4. IRQ / ERET bookkeeping

- Last logged delivery: `seq=2186 event=deliver id=27 ... elr=fffffff0079ccd18
  pstate=400204 sp=fffffffbcab13e60`. Note the logger prints `elr` *before*
  `take_irq` overwrites it, so `elr` in a deliver line is the previous
  exception's ELR; the interrupted PC of IRQ 2186 is the nested dump's
  `elr = 0xfffffff0072e5aa0` (kernel thread, `_lck_mtx_lock`-ish, not a
  handler).
- `pstate=0x400204` = EL1t (M=0b0100 = EL1t), D=1, V=1, I=0. An EL1t IRQ
  enters at `VBAR + 0x80` = `0xfffffff007459080` (ARM IRQ vector for EL1t),
  handler runs on SP_EL1 (`sp=fffffffbcab13e60` while interrupted SP_EL0 is
  the kernel thread stack). The engine does not print SPSR; from `take_irq`
  the saved SPSR is the packed interrupted PSTATE = `0x400204` class.
- So the nested dump's ELR/SPSR describe the **interrupted thread**, not the
  handler; the "nested" label is produced because `in_exception` is still 1
  (one missing ERET), and it suppresses the normal `XLT_P2_EXC`/`XLT_FAULT_LOG`
  output.

## 5. Judgment

1. **"Page never mapped" is the leading explanation**, not a lost `x0`: the
   pointer value is a plausible, 16 KiB aligned heap address in the same
   family as TCG's, `x8` is already 3, and xlt's own walk of that VA finds an
   empty L2 entry. TCG's equivalent store succeeds.
2. The IRQ/ERET mismatch (`irq = eret + 1`) is independent evidence of an
   engine defect: one timer IRQ was taken while the previous IRQ frame was
   still "in flight" (in_exception not cleared) — this matches the t313
   advice to clear `in_exception` on kernel thread/continuation switches and
   to log the first IRQ delivery unconditionally.
3. Residual uncertainty (honest limits): (a) x0 cannot be compared with the
   same boot's expected object; (b) gdbstub cannot read guest VAs, so TCG
   mapping proof is the post-store breakpoint, not a page-table dump; (c) the
   debug firmware is unusable (ArmCpuDxe stack fault), so the RELEASE image
   is the only 7G vehicle.

## 6. Artifacts

- TCG runs: `/data3/xlt-logs/t315/tcg{4,5,7,8}/`, gdb scripts
  `gdb{4,7,8}.cmd`, gdb output `tcg7gdb.out`.
- xlt run: `/data3/xlt-logs/t313/irq2281/` (`qemu.err`, `serial.log`).
- Scratch: `/data3/xlt-work/t313/verify` (instrumented snapshot, build sha
  `9fe65c24…`), report `reports/xlt-p25-skolem-tcg-truth.md`.
