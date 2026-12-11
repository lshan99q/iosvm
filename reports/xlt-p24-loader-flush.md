# XNULOADER cache-flush loop diagnosis (t149)

## Verdict

The `dc civac` loop at `0xA1005504` is **finite and progressing correctly**. It does
not exit within the 780/800 s harness budget because P2 executes the loop at roughly
0.14 M iterations/s, and the loop needs 40,797,695 iterations. The loop starts with
`x8=0x40`, `x9=0xF4000040`, `x17=0x18FA18000`; `x9` advances by 0x40 on every
iteration and `x17` is unchanged. No register or condition-code corruption was found.

This is a runtime/performance gap, not a semantic hang. Reaching `pmap_startup`
within the current budget requires either a longer wall-clock budget or a faster path
for flat/identity-mapped loader code (JIT); the interpreter alone cannot finish inside
780 s together with the preceding firmware boot.

## Reproduction

QEMU: `/data2/xlt-work/t124/qemu-8.2.2-xlt-build/qemu-system-aarch64` (t124 patch
tree, rebuilt with the current xlt libxlt archive).

```
truncate -s 12G /tmp/t149ram12.img
XLT_LOOP_LOG=1 xlt/qemu/p2/boot.sh --machine xlt \
  --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  --esp /tmp/t149esp --ram-img /tmp/t149ram12.img \
  --mem 7G --allow-single-cpu --timeout 780 \
  --out /data3/xlt-logs/t149/... --vars-fresh
```

The loader reached:

```
phys window f4000000 size 108000000, claim status 0
device tree 18fa04000 len 39d8, boot_args 18fa14000, top 18fa18000
jumping to f745d4a8
```

A first attempt with a stale `ram.img` stopped earlier with
`ASSERT [DxeCore] Mem/Pool.c(484): Offset == MaxOffset`; a freshly truncated sparse
12G image avoids that stale state.

## Loop disassembly

XNULOADER/BOOTAA64.EFI base `0xA1000000`:

```
A10054D8  mrs  x8, ctr_el0
A10054DC  mov  w9, #4
A10054E0  ubfx x8, x8, #16, #4
A10054E4  ldr  x10, [sp, #32]
A10054F0  neg  x9, x8
A10054F4  and  x9, x10, x9
A10054F8  ldr  x10, [sp, #120]
A10054FC  cmp  x9, x17
A1005500  b.cs A1005514          ; skip loop when already past end
A1005504  dc   civac, x9
A1005508  add  x9, x9, x8
A100550C  cmp  x9, x17
A1005510  b.lo A1005504
A1005514  cmp  x10, #0x3e7
```

The loop body is four instructions and the range is 2.68 GB:
`(0x18FA18000 - 0xF4000040) / 0x40 = 40,797,695` iterations.

## Loop trace

`XLT_LOOP_LOG=1` (temporary) logged the first 24 hits and every 1,000,000 hits:

```
P2LOOP n=0 pc=a1005504 x8=40 x9=f4000000 x17=18fa18000 x30=a10053e8 pstate=205
P2LOOP n=1 pc=a1005510 x8=40 x9=f4000040 ... pstate=205
P2LOOP n=3 pc=a1005510 x8=40 x9=f4000080 ... pstate=205
P2LOOP n=1000000  x9=f5e84800
P2LOOP n=10000000 x9=10712d000
P2LOOP n=20000000 x9=11a25a000
P2LOOP n=40000000 x9=1404b4000
P2LOOP n=49000000 x9=15175c800   (timeout)
```

`n` counts two hits per iteration (`0xA1005504` and `0xA1005510`), so the trace
reached 24.5 M iterations, with `x9` advancing exactly 0x40 each iteration,
`x8=0x40`, `x17=0x18FA18000`, `x30=0xA10053E8`, `pstate=0x205`. Measured throughput
is roughly 0.13–0.14 M iterations/s (about 0.55 M guest instructions/s), consistent
with the P2 interpreter and the preceding boot time. At that rate the loop alone
needs about 300 s.

## `dc civac` implementation

`xlt/src/p2.cpp` handles `kDc`/`kIc` as a cache-maintenance no-op. `dc zva` is the
only form that writes (64 bytes at the register operand), using the same
register-operand fix as the earlier `dc zva` bug. For `dc civac, x9`, the instruction
neither changes `x9` nor NZCV nor PC.

An experiment removed the `invalidate_tlb()` call from the generic `kDc`/`kIc`
handler (cache maintenance by VA should not invalidate the TLB). It was rebuilt and
run with the same fresh RAM; the loop rate did not materially change and the harness
still timed out before completion. That experiment was reverted before finishing this
report; the current source again calls `invalidate_tlb()` for the generic handler.

## Conclusion and next step

- No infinite loop, no corrupt `x9`/`x17`/`x8`, no wrong `b.lo` condition.
- The 780/800 s budget is too short: boot reaches the loader after several minutes,
  then the 40.8 M-iteration flush needs another ~300 s at P2 speed.
- Reaching `pmap_startup`/Darwin in a practical harness requires a faster flat-code
  path (e.g. JIT the identity-mapped loader loop) or a larger timeout (about 900 s
  total on this host), not another functional `dc` fix.
- Report only; no commit. Temporary `XLT_LOOP_LOG` was removed and the generic TLB
  invalidation restored. The t144 FP/INS and t147 sampling changes remain uncommitted.
