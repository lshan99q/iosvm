# t123 — ArmTimerDxe first-IRQ window and RVA 0x2EF4

Date: 2026-12-05
Task: t123 (attempt 2a11d3df-247d-4880-8e0a-a80af17208d5)
Scope: TCG ground truth only; no engine or firmware changes.
Scratch: `/data2/xlt-work/t123/`; raw logs: `/data3/xlt-logs/t123/`.

## Verdict

1. **RVA 0x2EF4 in the actual M0 ArmTimerDxe image is code, not a string.** It is the `ret`
   of `ArmWriteCntvCtl` (`msr cntv_ctl_el0, x0` at 0x2EF0, `ret` at 0x2EF4). The call site
   `bl 0x2ef0` at 0x2D3C returns to 0x2D40, which is exactly the LR xlt reported
   (0xBFD2CD40 = base 0xBFD2A000 + 0x2D40). TCG executes 0xBFD2CEF4 once during
   ArmTimerDxe init as a normal return; it is neither an ERET target nor a jump into data.
2. **The first timer IRQ after ArmTimerDxe entry enters the EL1h IRQ vector at +0x280**
   (PC 0xBFD35A84 = VBAR 0xBFD35800 + 0x284), with `PSTATE 0x3c5`, a nonzero ELR on a code
   address, `SPSR` M=5 (EL1h), I=0, D=1, and an ERET that returns exactly to the ELR.
   10/10 sampled IRQs behave this way; TCG takes no synchronous exception and never reports
   ESR≠0 in this window.
3. **The ESR_EL1 in xlt's dump is not produced by the timer path.** `TimerInterruptHandler`
   never reads ESR_EL1; only `DefaultExceptionHandlerLib` reads and prints it, i.e. the dump
   proves a synchronous-exception path was entered, not a timer-IRQ-only path.
4. A correct engine IRQ delivery at this point must log/save a nonzero ELR (the interrupted
   code PC), SPSR M=5 with I reflecting the interrupted context, and enter VBAR+0x280.
   xlt's `P2IRQLIFE ... elr=0` and the `Synchronous Exception at 0xBFD2CEF4` therefore point
   to engine-side ELR/exception-vector bookkeeping, not to guest code.

## 1. Setup

TCG: pristine QEMU 8.2.2

```
/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
  -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/home/lshan/xlt/edk2-minimal/QEMU_VARS_64M.fd \
  -net none -nographic -monitor none \
  -serial file:/data3/xlt-logs/t123/serial-t123.log \
  -d int,guest_errors -D /data3/xlt-logs/t123/int-t123.log \
  -S -gdb tcp:127.0.0.1:12649
```

M0 firmware sha256 `39143b63e52bf91ba2d9ad1235b4c61ac678d911468de3cc76b897ab513bd725`.
The gdb sampler boots to ArmTimerDxe entry 0xBFD2C5B4, removes the entry breakpoint, installs
`Z0` at the EL1h IRQ vector (0xBFD35A84) and captures 10 entries/exits, plus one `Z0` at the
0xBFD2CEF4 code address to prove normal execution.

xlt symptom reference: `/data3/xlt-logs/t119-serial.log` (14,291 B), engine log
`/data3/xlt-logs/t119-err.log` (60,026 B).

## 2. Actual firmware image

The ArmTimerDxe image was read from the live guest at base 0xBFD2A000 (after the driver was
loaded) and parsed as PE32+:

| Item | Value |
|---|---|
| e_lfanew | 0xE58 |
| AddressOfEntryPoint | **0x25B4** (runtime 0xBFD2C5B4) |
| SizeOfImage | 0x6000 |
| .text | VA 0x1000, virtual size 0x3000, raw size 0x3000, raw offset 0x1000 |
| .data | VA 0x4000, virtual size 0x1000 |
| .reloc | VA 0x5000 |
| .text sha256 | `bb112ce40e0bd53ec3868edb79c2ef56fe7f4cd4a5ab2428f2af733eef46b47e` |
| .data sha256 | `fbfbeb6369af09bbedca0856706e2d9cd1a0bd8e24ab13fe109c30d3081c0301` |

**Warning: do not symbolize the M0 ArmTimerDxe with the current edk2 build tree.** The
`.../roms/edk2/Build/ArmVirtQemu-AARCH64/DEBUG_GCC5/AARCH64/ArmPkg/Drivers/TimerDxe/TimerDxe/DEBUG/ArmTimerDxe.dll`
and its `.efi` have entry RVA 0x24C4, while the M0 firmware contains entry RVA 0x25B4. At
RVA 0x2EF4 the build-tree file happens to contain the ASCII tail of
`Length < _gPcd_FixedAtBuild_PcdMaximumAsciiStringLength` ("gth < _g..."), which is what
produced the earlier string hypothesis. In the actual firmware image the same address is code.
The only safe symbolization source is the runtime image dump (or the FV that produced it).

## 3. RVA 0x2EF4 — bytes and disassembly

32 bytes at RVA 0x2EF4 from the loaded image:

```
c0 03 5f d6  40 e0 3b d5  c0 03 5f d6  40 e3 3b d5
c0 03 5f d6  40 e3 1b d5  c0 03 5f d6  00 00 40 39
```

Disassembly of the surrounding library helpers:

```
0x2ee0  mrs x0, cntfrq_el0        ; ArmReadCntFrq
0x2ee4  ret
0x2ee8  mrs x0, cntv_ctl_el0      ; ArmReadCntvCtl
0x2eec  ret
0x2ef0  msr cntv_ctl_el0, x0      ; ArmWriteCntvCtl
0x2ef4  ret                       <-- xlt's PC
0x2ef8  mrs x0, cntvct_el0        ; ArmReadCntvCt
0x2efc  ret
0x2f00  mrs x0, cntv_cval_el0     ; ArmReadCntvCval
0x2f04  ret
0x2f08  msr cntv_cval_el0, x0     ; ArmWriteCntvCval
0x2f0c  ret
0x2f10  ldrb w0, [x0]; dmb ld; ret
```

Call site (in the timer driver setup path):

```
0x2d38  mov x0, #1
0x2d3c  bl 0x2ef0          ; ArmWriteCntvCtl(1)
0x2d40  ldr x0, [x20, #0x100]   ; LR xlt reported = 0xBFD2CD40 = base+0x2D40
```

So xlt's exception context (`PC 0xBFD2CEF4`, `LR 0xBFD2CD40`) is the ordinary return from
`ArmWriteCntvCtl` during timer setup. TCG, on the other hand, executes this PC once as normal
code (breakpoint hit before the first IRQ) and returns to 0x2D40 without any exception.

## 4. TimerInterruptHandler (actual image)

The handler body in the actual image starts at RVA **0x10FC** (runtime 0xBFD2B0FC):

```
0x10fc  stp x29, x30, [sp, #-0x30]!
0x1100  mov x29, sp
0x1104  str x21, [sp, #0x20]
0x1108  adrp x21, #0x4000
0x110c  stp x19, x20, [sp, #0x10]
0x1110  mov x20, x0
0x1114  ldr x0, [x21, #0x100]     ; gBS
0x1118  ldr x1, [x0, #0x18]       ; gBS->RaiseTPL
0x111c  mov x0, #0x1f
0x1120  blr x1
...     ; save old TPL in x19
0x1128  adrp x0, #0x4000
0x112c  mov x1, x20
0x1130  ldr x0, [x0, #0xf8]       ; gInterrupt (hardware interrupt protocol)
0x1134  ldr x2, [x0, #0x20]       ; gInterrupt->EndOfInterrupt
0x1138  blr x2                    ; early EOI (see note)
0x113c  bl 0x2ee8                 ; ArmReadCntvCtl
0x1140  tbz w0, #2, 0x11a4        ; CNTV_CTL.ISTATUS
...     ; notify callback (mTimerNotifyFunction)
0x1168  bl 0x2ef8                 ; ArmReadCntvCt
0x1170  bl 0x2f00                 ; ArmReadCntvCval
0x1180  add x0, x0, x3            ; CVAL += mTimerTicks
0x1188  add x1, x1, #1            ; mElapsedPeriod++
0x118c  cmp x0, x20               ; CVAL vs current
0x1190  b.lo 0x1180
0x1198  str x2, [x1, #0x88]       ; store mElapsedPeriod
0x119c  bl 0x2f08                 ; ArmWriteCntvCval
0x11a0  bl 0x2eb0                 ; ISB
0x11a4  ... RestoreTPL tail-call via br x16
```

The handler never reads ESR_EL1, never touches CNTP_*, and never writes DAIF directly.
Consistent with EDK2 `TimerDxe.c:306`, the EOI is issued **inside** the registered handler
via `gInterrupt->EndOfInterrupt`; `GicV3IrqInterruptHandler` acks with IAR, calls the
registered handler, and does not issue a second EOI (it only EOI's spurious/unregistered
IDs). One EOI per timer window is therefore expected.

## 5. TCG first-10 timer IRQ entries/exits

Vector entry PC 0xBFD35A84 = VBAR 0xBFD35800 + 0x284, i.e. VBAR offset +0x280 (IRQ, EL1h).
Handler PSTATE 0x3c5 (I=1) for all entries. SP_EL0 constant 0xBFD3B180. ERET returns exactly
to the recorded ELR for all 10.

| # | ELR (interrupted PC) | SPSR_EL1 | SP_EL1 | exit PC |
|---|---|---|---|---|
| 1 | 0x000000004787DE68 | 0x80000205 | 0x4785E8B0 | 0x4787DE68 |
| 2 | 0x00000000BFD34E80 | 0x80000205 | 0x4785E9D0 | 0xBFD34E80 |
| 3 | 0x00000000BFDE6F38 | 0x80000205 | 0x4785EAC0 | 0xBFDE6F38 |
| 4 | 0x0000000047878CA4 | 0x80000205 | 0x4785E9A0 | 0x47878CA4 |
| 5 | 0x000000004787F038 | 0x40000205 | 0x4785E850 | 0x4787F038 |
| 6 | 0x000000004786DDA4 | 0x40000205 | 0x4785E9E0 | 0x4786DDA4 |
| 7 | 0x00000000478643B4 | 0x60000205 | 0x4785ECB0 | 0x478643B4 |
| 8 | 0x00000000BFD33328 | 0x60000205 | 0x4785EA70 | 0xBFD33328 |
| 9 | 0x00000000BFD310E0 | 0x80000205 | 0x4785E9D0 | 0xBFD310E0 |
| 10 | 0x00000000BFDDDF84 | 0x80000205 | 0x4785EAA0 | 0xBFDDBF84 |

SPSR M[3:0] = 0x5 (EL1h) for all; I=0 (bit 7 clear) for all; D=1 (bit 9 set); the differing
bits are NZCV from the interrupted context. TCG's `-d int` log for this run contains 10
`Taking exception 5 [IRQ]`, 10 `Exception return ... EL1 to EL1`, 0 synchronous exceptions,
0 exceptions with ELR 0xBFD2CEF4, and 0 with nonzero ESR.

## 6. ESR_EL1 and the dump

`DefaultExceptionHandlerLib/AArch64/DefaultExceptionHandler.c:316-320` reads ESR_EL1 and
prints `ESR`, `ESR : EC/IL/ISS`, then `DescribeExceptionSyndrome(ESR)`. The timer handler
never reads ESR. xlt's dump (`ESR 0x0`, `EC 0x00`, `IL 0x0`) is therefore the synchronous
handler reporting a vector/ELR state that the timer path does not produce on TCG — a data
point about the engine's exception entry, not about the timer's own state.

## 7. What a correct first-IRQ log should look like

For an IRQ taken while the guest is in EL1h with the timer line asserted:

| Field | Expected TCG value |
|---|---|
| vector | VBAR+0x280 (EL1h IRQ), PC = VBAR+0x284 |
| handler PSTATE | 0x3c5 (I=1) |
| ELR_EL1 / saved ELR | the interrupted guest code PC, nonzero |
| SPSR_EL1 | 0x80000205 / 0x40000205 / 0x60000205: M=5 (EL1h), I=0, D=1 |
| SP_EL0 | constant 0xBFD3B180 in this firmware |
| SP_EL1 | 0x4785E380-0x4785EE20 in the sampled window |
| ERET | returns exactly to the saved ELR |

xlt's observed `P2IRQLIFE seq=1 event=deliver id=27 ... elr=0 pstate=205 sp=4795dd20` does not
match this: ELR is zero, and the guest then reports a synchronous exception at 0xBFD2CEF4
with ESR 0. A correct engine must, at timer-IRQ entry, save the current PC (nonzero code
address), set SPSR M=5 and the interrupted DAIF bits, route through +0x280, and return to the
same PC.

## 8. Artifacts

| File | sha256 |
|---|---|
| `/data2/xlt-work/t123/image.json` | `2004c053808f7fbeb0b3139a68dad4dd3c9a93ea60a38ad32b9e48c7d283cc58` |
| `/data2/xlt-work/t123/t123.json` | `64a5fd2a1a7b92f0a6436bfbcd3f31553ca52561d16e08cecb78c4bb46fc42f0` |
| `/data3/xlt-logs/t123/int-t123.log` | `2fdf531ff624eaae4fcf473426b3d0478175063afc31cf3ea99fbc15a161f488` |
| `/data3/xlt-logs/t123/serial-t123.log` | `9c10a5dd8ee62a879b574fb6cce0d92a8dfad224f34c1fd98958ce2894872d25` |
| `/data3/xlt-logs/t123/serial-t123-image.log` | `50d737756f805f45ad02b332796bdd672b5df94502a24549a0d0148e813c3871` |

Scripts: `/data2/xlt-work/t123/collect.py`, `collect_image.py`. Raw image bytes are embedded
in `image.json` (`.text` 0x3000 bytes, `.data` 0x1000 bytes) and `t123.json`
(`bytes_2ef4_hex`, `handler_hex`, IRQ entries/exits, PE header attempt).

## 9. Gates

- `python3 tools/provenance-check.py --root .` (planned re-run before delivery)
- `python3 tools/check-links.py` (planned re-run before delivery)

No repository code or firmware was modified by this task; only this report is added.
