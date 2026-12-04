# xlt DEBUG-firmware early failure: guest PC and host-read trace

Status: diagnostic only. No engine fix, no commit. Temporary `XLT_READLOG`
instrumentation was added to `xlt/src/libxlt.cpp` for this run and reverted
after the trace; the repository has no readlog patch.

## Reproduction

Firmware: `/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd` (64 MiB padded copy;
the 2 MiB `QEMU_EFI.fd` is rejected by the 64 MiB CFI01 geometry with
`device requires 67108864 bytes, block backend provides 2097152 bytes`).
Vars: fresh copy of `QEMU_VARS_64M.fd`.

```
qemu-system-aarch64 -M xlt -cpu cortex-a76 -smp 1 -m 7G -accel xlt \
  -drive if=pflash,format=raw,unit=0,file=.../QEMU_EFI_64M.fd,readonly=on \
  -drive if=pflash,format=raw,unit=1,file=/tmp/.../vars.fd \
  -display none -serial file:/tmp/.../serial -monitor none -no-reboot
```

Result: rc 70, 0-byte serial,
`xlt: guest MMIO read failed addr=ffffffff14000400 size=1`.

## Host-read trace (last 5)

```
READ addr=00000000000045d0 size=4 pc=00000000000042d0 ...
READ addr=0000000000000000 size=8 pc=00000000000042d0 ...
READ addr=ffffffff14000400 size=1 pc=00000000000042d0 ...
```

PC is the **JIT block start** `0x42d0`; the JIT does not update the register
snapshot per instruction, so `pc=` is not the exact instruction PC. The
block-entry registers at the last read were:

```
x0=0x40fc x1=0x42d0 x2=0x6c0f x3=0x20 x4=1 x5=1 x6=0 x7=0x4007fce2
x8=0 x9=0 x10=1 x11=0 x12=1 x13=1 x14=2 x15=0xffff x16=0 x17=0
x18=0 x19=0 x20=0 x21=0x4007ff67 x22=0 x23=0x4007ffb3 x24=0
x25=0 x26=0x4007ff50 x27=0 x28=0x6c10 x29=0x4007fd20
x30=0x4818 sp=0x4007fc80 nzcv=0x80000000
```

`x0` at block entry is not the null base: the block's first instruction is
`bl 0xa1d98`; that call returns `x0=0`. The subsequent `ldr x7,[x0]` therefore
reads guest VA 0, not 0x40fc. The 8 bytes at VA 0 are the FD reset vector:

```
00000000: 00 04 00 14 ff ff ff ff   => 0xffffffff14000400 (little endian)
```

The next access uses that value as a byte pointer, producing the wild
`0xffffffff14000400` read. So the wild address is the reset-vector word, but
the **root cause is the call returning NULL**, not pflash geometry.

## Reconstructed instruction

From the 64 MiB FD at 0x42d0:

```
42d0: bl   0xa1d98          ; returns x0 = 0 (HOB/FV-list getter)
42e4: ldr  x7,[x0]          ; x0 == 0 -> loads 8 bytes at guest VA 0
42e8: cbnz x7, ...
```

The target `0xa1d98` is a boot-services/HOB-list getter in the PEI/DXE
handoff area; the exact symbol is not resolved because the EDK2 map currently
available is for DxeCore and the caller is in the earlier PEI/FV image. The
null return is the primary fact.

## Pflash analysis

`hw/arm/xltm.c` hardcodes flash0 at 0x0, 64 MiB, 256 KiB sectors; flash1 at
0x04000000, 64 MiB. The 2 MiB unpadded FD is **not accepted** by this geometry
(QEMU refuses the block backend), so the 64 MiB padded image is required. With
the padded image the bytes at VA 0 are the expected reset vector and the
8-byte read is an intentional guest load. The pflash mismatch is therefore not
the cause of the 0xffffffff14000400 address. Using the 64 MiB vars and FD is
correct for this machine model.

## Last-16 PC limit

The failure occurs inside the JIT path, before P2 is enabled, so there is no
XLTTRACE ring for these instructions; the readlog identifies the block start
only. Exact last-16 instruction PCs require a JIT-level PC ring or running the
same image with P2 forced from reset; neither is added here.

## Verdict

The early DEBUG-firmware failure is a **NULL HOB/FV handoff pointer**: the
call at 0x42d0 returns 0, the following `ldr x7,[x0]` reads the reset vector at
VA 0, and the firmware then dereferences the reset-vector word. It is not a
pflash-size over-read and not the old BDS-arch path. Next step: resolve
`0xa1d98` from the DEBUG PEI/FV map and compare its return (HOB list) under TCG;
fix the HOB/FV handoff, not the host read.
