# xlt P2.4 — TCG IRQ entry/return oracle (t103)

Date: 2026-12-05. Engine context: commit `447b6f9` + t100 build
(`xlt/build/xlt` 10,672,248 B @05:46, `qemu-system-aarch64` 112,269,968 B @05:47).
This report is TCG ground truth only; no engine or machine sources were changed.

## 1. Why

t100 changed exception/IRQ handling (save interrupted SP bank on EL1 IRQ, ERET no
longer calls save_active_sp, `mov sp` syncs the shadow bank) and P2.2 recovered, but
the DEBUG boot now stops at 10,406 B (`ASSERT LinkedList.c(594) !IsListEmpty`) —
before the fix it stopped at 14,223 B with `Synchronous Exception PC=0x74707572`
(SPSR=0, ESR 0x8200000E). We need architectural ground truth for IRQ entry/return:

1. EL1→EL1 IRQ: does it switch SP bank? what are SPSR/ELR/PSTATE, stack behaviour?
2. EL0→EL1 IRQ: same, with the interrupted SP being SP_EL0.
3. A real firmware IRQ in the ArmTimerDxe window: vector, SP_EL1, ELR/SPSR, stack,
   and PPI27/CNTV → IAR/EOIR.

## 2. Fixture A — EL1 IRQ (TCG oracle)

Sources (scratch, not in repo): `/home/lshan/xlt/t103/el1/{start.S,main.c,link.ld,build.sh}`.
ELF: `irqel1.elf`, 73,648 B, sha256
`ddc236c043c3496f8726be8b4328e0276869e1bd8306c389847a5a64a75c91e2`.

Setup: vector table at 0x40080800 with IRQ slot 0x280; GICv3 no-security init
(GICD_CTLR RMW keep DS + ARE|Grp1; GICR_WAKER=0; GICR_IGROUPR0=0xffffffff;
ISENABLER0 bit27; PPI27 priority 0x80; ICC_SRE=7/PMR=0xF0/IGRPEN1=1);
CNTV_TVAL=625000 (~10 ms at 62.5 MHz), CNTV_CTL=1; canary words at 0x40100000;
IRQ enabled only around a push/pop loop; handler records SPSR/ELR/SP_EL0/SP,
checks canary, EOIR1.

Command:

```
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 256M \
  -accel tcg -kernel irqel1.elf -display none -serial stdio -monitor none \
  -no-reboot -net none
```

TCG output (3 runs identical), stdout sha256
`b15834aed9956911b550e8eaec2d7ac7265e1db7f0522958aa1ea6aaf4e0efe1`:

```
irqel1-start
sp_main=0x0000000040091a40
gic: ok
count=0x0000000000000003
canary_ok=0x0000000000000001
bad_spsr=0x0000000000000000
sp_el0=0x00000000400ff000
sp_ok=0x0000000000000001
rec0 spsr=0x0000000080000345
rec1 spsr=0x0000000080000345
rec2 spsr=0x0000000080000345
irqel1-ok
```

Evidence / interpretation:

- `SPSR=0x80000345`: M=0x5 (EL1h), D/A/F=1, I=0. IRQ is taken from EL1h and returns
  to EL1h; ELR is the interrupted loop PC (asserted inside the 0x4008xxxx range).
- `sp_ok=1`: for every IRQ, `interrupted_SP = handler_SP + 0x100` (the handler frame)
  lies in `[base_SP-0x100, base_SP]` and `SPSR.M = EL1h`. **EL1→EL1 IRQ does not
  switch the stack bank**: the interrupted SP is SP_EL1 and the handler runs on the
  same SP_EL1; SP_EL0 is untouched (`sp_el0=0x400ff000`).
- Canary + pushed x19–x30 restore verifies the stack contents survive the interrupt
  (canary_ok=1; the loop's push/pop area is inside the same 64 KiB stack).
- Interrupts may land inside the push/pop sequence; then the interrupted SP is a few
  words lower. This is architecture-legal sampling, so the fixture asserts a
  `[base-0x100, base]` range instead of one exact value. (An earlier variant that
  compared exact SP saw a 0x60 difference between TCG and xlt purely because the
  three IRQs landed at different points of the push sequence.)

Current engine (t100 build): `xlt/build/xlt run irqel1.elf` produces **the same
stdout bytes** (sha256 `b15834ae…`, rc 0). So the EL1→EL1 path (SP bank, SPSR,
ERET, canned stack preservation) already matches TCG after t100.

## 3. Fixture B — EL0 IRQ (TCG oracle)

Sources: `/home/lshan/xlt/t103/el0/{start.S,main.c,link.ld,build.sh}`. ELF:
`irqel0.elf`, 74,176 B, sha256
`582761b86b284ca2e03018a24e8298f29e6e8b04b0de9aa27e499aeb6e7fcf76`.

Setup: stage-1 MMU with 1 GiB identity for RAM/UART and 4 KiB pages
(0x40200000 user RO+X 0x7C3, stack/data 0x743); vector 0x400 (lower-EL sync) and
0x480 (lower-EL IRQ); user code copied into 0x40200000
(`svc #0x10`, then a load/add/store loop); GIC/timer identical to fixture A; ERET to
EL0t with SPSR=0x340 (IRQ unmasked); after 3 IRQs the handler rewrites
SPSR_EL1/ELR_EL1 to EL1h/report, so ERET returns to EL1 for printing.

Command: same as A with `irqel0.elf`. TCG output (2 runs identical), stdout sha256
`87f0569bf3edfa70d409f1396e0d8718ea1f93c783f862e64a2eabbf10dc5b22`:

```
irqel0-start
gic: ok
count=0x0000000000000003
canary_ok=0x0000000000000001
bad_mode=0x0000000000000000
sp_el0=0x0000000040201000
sp_ok=0x0000000000000001
rec0 spsr=0x0000000000000340
rec1 spsr=0x0000000000000340
rec2 spsr=0x0000000000000340
irqel0-ok
```

- `SPSR=0x340`: M=0 (EL0t), D/A/F=1, I=0 — IRQ is taken from EL0 to EL1.
- handler SP is SP_EL1 (0x4009xxxx); `sp_el0` remains `0x40201000` (user stack
  untouched); SP_EL0/SP_EL1 banking verified; canary intact.
- Current engine: `xlt run irqel0.elf` → rc 1,
  `xlt: unsupported P2 instruction d4000220 at 40200000` — the engine cannot yet
  execute `svc` from EL0 in this path (the first user instruction). Therefore t102
  must additionally cover EL0 SVC → EL1 (lower-EL sync) followed by IRQ at EL0;
  the expected post-fix output is exactly the TCG stdout above.

## 4. Real firmware IRQ in the ArmTimerDxe window (TCG, DEBUG firmware)

Command (same inputs as t95; 12 GiB, ESP with XNULOADER + startup.nsh, xlt FDT):

```
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 \
 -smp 1 -m 12G -net none \
 -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
 -drive if=pflash,format=raw,file=vars.fd \
 -drive file=fat:rw:/home/lshan/xlt/t95/esp,if=none,id=esp0 -device virtio-blk-device,drive=esp0 \
 -device loader,file=/home/lshan/xlt/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
 -dtb /tmp/t61/xlt.dtb -display none -serial file:serial.log -monitor none -no-reboot \
 -d int -D int.log
```

- `-d int` recorded **729 IRQ exceptions**; first entry:

```
Taking exception 5 [IRQ] on CPU 0
...from EL1 to EL1
...with ESR 0x0/0x3010000
...with ELR 0x33fdd45e0
...to EL1 PC 0x33fd35a80 PSTATE 0x3c5
```

  So TCG takes IRQs from EL1 to EL1, PSTATE=0x3c5, returns to ELR in the interrupted
  firmware code, and vectors to a *relocated* VBAR+0x280: VBAR_EL1=0x33fd35800
  (0x33fd35a80-0x280), not the fixed 0x4800 used before relocation.
- ICC trace (`-trace enable=gicv3_icc_*`, 793 reads): every IAR1 read returns
  `0x1b` (=27) and every EOIR1 write is `0x1b` — the firmware's IRQ is CNTV PPI27,
  acknowledged and EOI'd through ICC_IAR1/EOIR1 (Group1, PMR 0xff).
- gdbstub breakpoint at the vector 0x33fd35a80 (RSP client; host gdb lacks aarch64),
  captured while serial was ~10.5 KiB (ArmTimerDxe window):

| hit | PC | SP (SP_EL1) | x30 (=ELR) | stack top 32 B |
| --- | --- | --- | --- | --- |
| 1 | 0x33fd35a80 | 0x478eaab0 | 0x33fdd45e0 | `60ab8e4700000000 24c3dd3f03000000 bca2293f03000000 a402000000000000` |
| 2 | 0x33fd35a80 | 0x478eacc0 | 0x33fd6a2ec | `d0ac8e4700000000 24e7d53f03000000 50ad8e4700000000 bc55d13f03000000` |

  `GICR_ISPENDR0=0x08000000` (bit 27) at entry; x30 equals the ELR reported by
  `-d int` for the first hit, confirming the same exception.

Expected invariants for xlt at the ArmTimerDxe window after t102: IRQ vector
= VBAR_EL1+0x280 (relocated), PSTATE=0x3c5, SP=SP_EL1 (bank not switched),
ELR inside interrupted firmware code, GICR_ISPENDR0 bit27 (or IAR=0x1b/EOIR=0x1b),
and serial resumes at the t95 ladder (24,935 clears → 24,947 `[Bds]Booting` →
`BdsDxe:` → `== XNULOADER v3 ==`).

## 4b. boot.sh --machine xlt comparison (current engine)
`xlt/qemu/p2/boot.sh --machine xlt --qemu /home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64 --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd --vars /home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd --payload /home/lshan/xlt/p2-fixtures/boot/images/payload.bin --esp /home/lshan/xlt/t95/esp --timeout 90 --out /tmp/t103/bootsh-xlt --keep`
result: FAIL, serial 1,574 B sha256
`0d6337348d8a27284726035ea1d58ec337f2ee0f014c8b07997cda518f0f4fa0`, stop=timeout at 90 s, all five markers FAIL, qemu.err only the SIGTERM line. At the engine's measured ~0.78 MIPS the 10,406 B ArmTimerDxe window needs several minutes (t89's 2G run reached 24,866 B only after ~12 min), so a 90 s diagnostic cannot reach it; the long-run stop at 10,406 B (`ASSERT LinkedList.c(594) !IsListEmpty`) is reproduced by the captain's longer run, not by this short probe.

## 5. Acceptance assertions for t102

1. `irqel1.elf` on xlt: stdout sha256 `b15834ae…`, rc 0, and per-line:
   count=3, canary_ok=1, bad_spsr=0, sp_el0=0x400ff000, sp_ok=1, three
   `spsr=0x80000345`. (Already true with the t100 build.)
2. `irqel0.elf` on xlt: stdout sha256 `87f0569b…`, rc 0, and per-line: count=3,
   canary_ok=1, bad_mode=0, sp_el0=0x40201000, sp_ok=1, three `spsr=0x340`; no
   `unsupported P2 instruction` diagnostic. (Currently FAIL: first `svc` from EL0.)
3. Real IRQ window: vector VBAR_EL1+0x280, EL1→EL1, PSTATE 0x3c5, SP_EL1 unchanged,
   ELR in interrupted code; IAR1/EOIR1 0x1b for PPI27; GICR_ISPENDR0 bit27 at entry.
4. Boot: after t102, DEBUG `-M xlt` serial must pass 10,406 B without the
   LinkedList ASSERT and reach the t95 ladder (>=24,947 B `[Bds]Booting`, then
   `BdsDxe:` and XNULOADER); distro 60 s 78 B unchanged is not sufficient.
5. Regressions: `xlt/qemu/p2/run.sh` (p2-mmu 259 B, semihost 19 B, exc 419 B,
   irq 316 B, exc-off 26 B) and `xlt/qemu/p1/run.sh` must stay PASS.

## 6. Notes / deviations

- Host gdb (x86 build) rejects the aarch64 target description, so captures use raw
  RSP clients (`/tmp/t103/rspvec.py`, `/tmp/t103/rspcap.py`); software breakpoints
  need a single-step before `c` or QEMU re-hits the same PC.
- QEMU's `-serial file:` buffers; for window correlation use hit order/serial at
  entry rather than file size mid-run.
- `-d int` gives ELR/PSTATE/ESR; cpregs (ELR_EL1/SPSR_EL1) are not in `g`, so the
  fixture numbers above are the authoritative register ground truth.
- Fixtures live in `/home/lshan/xlt/t103/{el1,el0}/` (scratch, not committed).
- Artifacts: `irqel1.elf`, `irqel0.elf`, `/tmp/t103/{tcg-el1.out,tcg-el0.out,
  xlt-el1.out,xlt-el0.out,int.log,trace2.log,gdb-serial.log}`.
