# xlt P2.4: root cause of the 0x167F4 data abort (far=0x48000000)

Status: **engine bug upstream of the fault; the P2 page walker is correct.**
Commit under test: `714adcd` (worktree build `/home/lshan/xlt/qemu-8.2.2-xlt-build` 08:11, `xlt/build/xlt` 08:11).
Scratch: `/home/lshan/xlt/p2-fault/`. Repo changes: this report only.

## 1. Verdict

1. `0x48000000` is **genuinely unmapped** in the firmware page tables at the fault:
   `TTBR0_EL1 = 0x00ff000000006000` (base `0x6000`), `TCR_EL1 = 0x280803518`; the L2 table at
   `0x9000` maps `0x40000000..0x47ffffff` with 2 MiB blocks and has **L2[64] = 0**, so a walk
   of `0x48000000` ends in a translation fault at level 2 (`FSC=6`), exactly the reported
   `P2FAULT ... far=48000000 fsc=6`.
2. TCG does **not** fault at the instruction. With the same pflash/DTB inputs it boots to
   `Shell>` with zero `Synchronous Exception`, `-d int` logs no exception at `0x167f4` or with
   `far=0x48000000`, and a write watchpoint on `0x48000000` (watchpoint support verified on a
   known stack address) never fires.
3. The reason is that TCG's memset call has length `x1 = 0x10`, while xlt enters the same call
   with `x1 = 0`. xlt's own trace at the call site shows the length register `x19` is corrupted
   by the instruction `sbfiz x19, x19, #3, #0x20` at pc `0x17328`: xlt computes `0`, TCG/ARM
   computes `0x10`. With length 0, the firmware's memset loop at `0x167ec` computes
   `x4 = x3 - x2 = 0 - 8`, which underflows to `0xfffffff...f8 > 7`; the `b.hi` at `0x16800`
   keeps looping, walking the store pointer past the mapped 128 MiB window until the store at
   `0x48000000` faults.
4. Minimal fix hypothesis: the SBFM/SBFIZ bitfield alias is decoded/normalized into
   `(lsb, width)` operands but both consumers interpret them as raw `immr/imms`, so the insert
   form is executed as an extract. Fix in `xlt/src/decode.cpp:681-694`, `xlt/src/lift.cpp:936-966`
   and `xlt/src/p2.cpp:1926-1953` (details in section 6). The page walker
   (`xlt/src/p2.cpp:766-820`) does not need a change.

## 2. Reproduction

Inputs (identical for both engines): `images/efi64.fd` (pflash bank0, 64 MiB), a copy of
`images/vars-base.fd` (pflash bank1), and for TCG `-dtb /tmp/xlt.dtb`.

xlt (crashes, timeout kills qemu after the guest printed the exception):

    timeout 60 env XLT_P2_FAULT=1 XLT_TRACE=1 XLT_TRACE_LIMIT=2000000000 \
      XLT_TRACE_START=0x167c0 XLT_TRACE_END=0x16800 \
      /home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
      -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 12G \
      -drive if=pflash,format=raw,readonly=on,file=.../efi64.fd \
      -drive if=pflash,format=raw,file=/tmp/t56/vars2.fd \
      -display none -serial file:/tmp/t56/xlt-serial2.log -monitor none -no-reboot

Serial:

    UEFI firmware (version 2024.02-2ubuntu0.10 built at 15:40:28 on Sep 23 2026)
    Synchronous Exception at 0x167F4

stderr: `P2FAULT ec=25 pc=167f4 far=48000000 fsc=6 el=1 sctlr=30d0198d
ttbr0=ff000000006000 ttbr1=0 tcr=280803518 vbar=4800 sp=4007f870`.

TCG (boots; ~12 s to shell, no exception):

    /home/lshan/xlt/qemu-8.2.2-t56-build/qemu-system-aarch64 \
      -M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 12G \
      -drive if=pflash,format=raw,readonly=on,file=.../efi64.fd \
      -drive if=pflash,format=raw,file=/tmp/t56/tcg-vars6.fd \
      -dtb /tmp/xlt.dtb -display none -serial file:/tmp/t56/tcg-serial6.log \
      -monitor none -d int -D /tmp/t56/tcg-int.log -no-reboot

(The patched `qemu-8.2.2-t56` only adds TTBR0/TTBR1/TCR/SCTLR/MAIR/VBAR to
`aarch64_cpu_dump_state`; TCG execution is unchanged.)

## 3. TCG state at the instruction

`pc=0x167f4`, instruction `f900009f` = `str xzr, [x4]` (part of EDK2's memset loop at
`0x167dc`). QEMU monitor `info registers` at the first hit:

    PC=00000000000167f4 X00=0000000047fff000 X01=0000000000000010
    X02=0000000047fff008 X03=0000000047fff010 X04=0000000047fff000
    X19=0000000000000010
    PSTATE=400003c5 -Z-- EL1h TTBR0=00ff000000006000 TTBR1=0000000000000000
    TCR=0000000280803518 SCTLR=0000000030d0198d MAIR=00000000ffbb4400
    VBAR=0000000000004800

`TTBR0`, `TCR`, `SCTLR`, `VBAR` are identical to xlt's `P2FAULT` line, so both engines have the
same MMU configuration; the difference is the register state (`x1/x19/x3`).

A stepping breakpoint at `0x167f4` recorded 717 real hits (naive `c` without step-over loops on
the same PC). TCG's `x4` stays inside the mapped window (`0x4007cc98`, then `0x47fff000`,
`0x47fff008`, ...), never `0x48000000`; the free run reaches `Shell>` with no exception.

## 4. Page-table walk for 0x48000000

Walk with `TTBR0=0x6000`, `TCR=0x200003519` (T0SZ 24 -> 40-bit VA, 4 KiB, start level 0),
4 KiB granule, tables stored in pflash bank0 at file offsets:

    VA 0x48000000:
      L0 @0x6000[0] = 0x0000000000007003   table -> 0x7000
      L1 @0x7000[1] = 0x0000000000009003   table -> 0x9000
      L2 @0x9000[64] = 0x0000000000000000  invalid -> translation fault, FSC 6 (level 2)

For comparison, the same tables map RAM up to the 128 MiB boundary:

    VA 0x40000000: L0[0] -> 0x7000; L1[1] -> 0x9000; L2[0]  = 0x0060000040000f0d
                   (2 MiB block, PA 0x40000000, AttrIndx 3, AP=3, SH=3, AF=1)
    VA 0x47fff000: L2[63] = 0x0060000047e00f0d  (block, PA 0x47e00000)
    VA 0x48000000: L2[64] = 0                        (unmapped)

`0x48000000` is inside the 12 GiB RAM window (`0x40000000..0x13fffffff`) but outside the
firmware's initial 128 MiB identity mapping. It is not a `kRamSize`/window artifact: the
engine's 256 MiB `read_phys` limit covers this address; the fault comes from the guest's tables.

## 5. xlt: first-corrupt register and the SBFIZ bug

`XLT_TRACE` window `0x17300-0x17340` (caller of memset) shows, at pc `0x17328`
(`937d7e73` = `sbfiz x19, x19, #3, #0x20`):

    0x17324  asr  w19, w19, w1      pre: x19=0x200, x1=0x8   (w19 <- 2)
    0x17328  sbfiz x19, x19, #3, #32 pre: x19=2
    0x1732c  tst  w0, #0xff        pre: x19=0              <-- computed 0, expected 0x10

TCG at the same call has `x19=0x10`, and `0x1732c` disassembles/executed as
`2 << 3 = 0x10`. With `x19 = 0`, the call at `0x17358` (`mov x1, x19; mov x0, x20;
bl 0x167dc`) enters memset with length 0. The loop then underflows as described.

Isolated reproducer (`/home/lshan/xlt/p2-fault/repro/sbfiz.elf`, 2 instructions + semihosting):

    mov  w0, #2
    sbfiz x19, x0, #3, #0x20
    ... compare with 0x10, print sbfiz-ok/sbfiz-bad, SYS_EXIT

* TCG: `sbfiz-ok`
* `xlt run sbfiz.elf`: `sbfiz-bad`
* `-M xlt -accel xlt -kernel sbfiz.elf`: `sbfiz-bad`

ELF sha256 `c2f9d3afb390211e51d374035d14bb94c16be76275254d208590f74132cd841f`.

## 6. Root cause and minimal fix hypothesis

`xlt/src/decode.cpp:639-694` (`decode_bitfield_alias`) rewrites SBFM/UBFM insert aliases
(SBFIZ/UBFIZ) as operands `(lsb, width)`:

    immr > imms:  lsb = (bits - immr) & (bits - 1); width = imms + 1;   // SBFIZ form

Both consumers treat operands 2/3 as raw `immr/imms`:

* `xlt/src/p2.cpp:1926-1953` (P2 interpreter): for `kSbfm` it computes
  `imms >= immr ? (src >> immr) & mask(imms-immr+1) : ...`; for the normalized SBFIZ it sees
  `immr=3, imms=32`, takes the first branch and returns `(2 >> 3) = 0` instead of `2 << 3`.
* `xlt/src/lift.cpp:936-966` (JIT path): always computes `(a >> lsb) & mask(width)` and then
  sign-extends; for an insert alias this is an extract, so it also returns 0.

Minimal fix hypothesis (engine-side, either form):

* Option A (keep the `(lsb, width)` normalization, add the missing insert semantics):
  add an insert flag (or dedicated `kSbfiz`/`kUbfiz` opcodes) in `xlt/src/xlt_insn.h`; set it in
  `decode_bitfield_alias` for the `immr > imms` forms; in `lift.cpp` and `p2.cpp` implement
  insert as `sign_extend(src & mask(width), width) << lsb` (for SBFM) / zero-extend for UBFM.
* Option B (make the model raw `immr/imms` everywhere): stop normalizing in
  `decode_bitfield_alias` and pass raw `immr/imms`; then `p2.cpp:1937-1951` already implements
  both branches, except the SBFM insert branch must sign-extend **before** the shift:
  `sext(src & mask(imms+1), imms+1) << (bits - immr)`. `lift.cpp:951-961` needs the same
  two-branch logic.

Either fix makes `sbfiz x19, x19, #3, #0x20` produce `0x10`, the memset length stays `0x10`,
the loop stops at `0x47fffff8`, and the firmware continues on the TCG-equivalent path.

Note: this is not a P2.4/machine-RAM bug; the same instruction would corrupt any firmware using
SBFIZ/UBFIZ aliases. The page walker's L2-invalid fault is architecturally correct.

## 7. Evidence files

In `/home/lshan/xlt/p2-fault/`:

* `xlt-0x167f4-trace.log` - XLT_TRACE window, 2,778 lines (includes the `0x17328` sequence).
* `xlt-serial-crash.log` - `Synchronous Exception at 0x167F4`.
* `tcg-info-registers-at-0x167f4.txt` - monitor state (full GPRs + MMU regs) at TCG's hit.
* `tcg-d-int.log` - TCG `-d int`; no exception at `0x167f4`, no `far=0x48000000`.
* `tcg-breakpoint-hits.txt` - 717 real hits at `0x167f4` with `x4` values.
* `tcg_cross.py`, `gdbtrace.py`, `tcg_watchpoint.py`, `wp_test.py` - gdbstub RSP clients.
* `repro/` - sbfiz reproducer (start.S, link.ld, sbfiz.elf).

Not copied (large): full TCG serial (`/tmp/t56/tcg-serial6.log`), 67 MiB vars copies,
xlt stderr traces.
