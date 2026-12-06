# t136 — TCG kernel-entry reference (XNULOADER → XNU/HakiOS)

Scratch-only reference for code's t132/t124 console work. No repo code changed; this file is inside
`reports/` per the task's write scope. All addresses are the 7G `-m 7G` TCG reference unless noted.

## 1. Exact command and inputs

```
/usr/bin/timeout 900 /home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
  -M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=<fresh copy of QEMU_VARS_64M.fd> \
  -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=/data3/xlt-work/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -serial file:serial.log -monitor none -no-reboot
```

| input | sha256 | size |
|---|---|---|
| `QEMU_EFI_64M.fd` (DEBUG, pflash) | `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11` | 64 MiB |
| `QEMU_VARS_64M.fd` seed (fresh copy per run) | `1b48a28501c746199b144895ee2c2a5e256b8b36cdc902886d29af6e8a72246d` | 64 MiB |
| ESP `EFI/BOOT/BOOTAA64.EFI` (XNULOADER) | `90635665281d979de65cc178bb20b409a54ab395d1a0ac0f6d533090b489643a` | 70,656 B |
| ESP `EFI/hakios/payload.bin` | `8e918e04dc9bf0e719915ae367d5b4fecee0d82dbbc6714bebdbb4a3dc555ff9` | 25,601,640 B |
| ESP `startup.nsh` (`fs0:\EFI\BOOT\BOOTAA64.EFI`) | `7da73d5c619b7bbcbbc9d20b894b62fae55ef5dabe9f4775911cd753fe38e3c8` | 29 B |
| `-device loader` payload (`EFL` image, 0xF0000000) | `74a987b8e6f9f3aec34129f2801463669c287683e4c565403736ad9f1198d9c6` | 19,969,368 B |
| QEMU 8.2.2 TCG binary | (built tree) | 101,960,008 B |

The 12G reference used the same command with `-m 12G` (t133); payload `-device loader` content is
the same (embedded cmdline `loader_return_after=1440 epoch=1795883523 virtio_input=1 cpus=4 fb_beat=0`).
The ESP payload (25,601,640 B) has `loader_return_after=40 epoch=1794830459 virtio_input=1 virtio_gpu=2`.

## 2. Serial ladder (TCG 7G)

Run `t136-7g-r1`: rc 0, wall 8.929 s, serial 57,174 B,
sha256 `a6bd8ed0e74f7f14d6aca5d40d810952ec097b44cae311a1c6ca66e7921b40f5`.

| marker | byte offset | elapsed (20 ms poll) |
|---|---|---|
| first `Loading driver at` | 3,474 | 0.484 s |
| `== XNULOADER v3 ==` | 25,206 | 6.014 s |
| `kernel loaded at pa f7004000..f82f8000` | 25,961 | — |
| `jumping to f745d4a8` (line) | 26,495 | 6.135 s |
| **`Darwin Kernel Version`** (first kernel output) | **26,516** | ~7.06 s (first bytes after the 6.135→7.059 gap) |
| `pmap_startup()` | 26,656 | 7.059 s |
| `vm_page_bootstrap` | 26,754 | 7.099 s |
| `MAC Framework successfully` | 31,045 | 7.421 s |
| `panic(cpu` (launchd exec errno 8) | 32,385 | 8.266 s |
| `** Stackshot Succeeded **` | 35,271 | 8.306 s |
| `== END OF LOG ==` | 57,156 | 8.386 s |

There are 84 `Loading driver at` lines. Between the jump line (ends 26,516) and the Darwin banner the
serial does not grow (timeline: 26,516 B at 6.135 s, next growth 26,656 B at 7.059 s), i.e. the kernel
is silent for ~0.92 s while it enables the MMU, switches to the high VA and starts `_start`.

12G (t133) for comparison: `== XNULOADER v3 ==` at 25,206, `jumping` at 26,495, Darwin at 26,516,
pmap 26,656, panic 32,391, END 57,175; the deterministic prefix through the Darwin line is
26,656 B, sha256 `6723e21de7726f9312fd1d76d4bf9c5bcf5b70fa3b925e9737ca05b21a25afb4` (3/3 identical).
So 7G and 12G differ only after the first kernel prints; neither the jump target nor the first-output
offset changes.

## 3. Entry state at 0xF745D4A8 (XNULOADER jump target)

| reg | value | notes |
|---|---|---|
| PC | `0x00000000F745D4A8` | physical; MMU off |
| SP | `0x000000004782E2D0` | |
| PSTATE | `0x600003C5` | EL1h, D/A/I/F masked, NZCV Z=1 C=1 |
| x0 | `0x000000018FA14000` | boot-args pointer |
| x1 | `0` | |
| x2 | `0x0000000030D00988` | equals SCTLR_EL1 at entry; loader likely passes SCTLR in x2 |
| x3 | `0x0000000047831EC0` | points at code-like bytes (`38050036…`) |
| SCTLR (alias `SCTLR`) | `0x30D00988` | **M=0 (MMU off)**, C=0, I=0 |
| TTBR0_EL1 | `0x0000000047FFF000` | loader identity tables |
| TTBR1_EL1 | `0` | |
| TCR_EL1 | `0x00000280803518` | loader config (not yet the kernel's) |
| MAIR_EL1 | `0x00000000FFBB4400` | |
| VBAR (alias) | `0x00000001FFD35800` | |
| ELR_EL1 / SPSR_EL1 | `0xA1005504` / `0x0000000080000205` | leftover from EL0→EL1 transition |
| SP_EL0 / SP_EL1 | `0x1FFD3B180` / `0x4782E2D0` | |
| ESR_EL1 / FAR_EL1 / MDSCR_EL1 | 0 / 0 / 0 | |

Boot args at x0 (`0x18FA14000`, first 512 B): Revision=2, Version=2; u64 words
`0000000000020002, fffffff004000000, 00000000f4000000, 0000000108000000, 000000018fa18000, 0, 0, 0`.
`0x18FA18000` reads all-zero at this breakpoint, so it is not (yet) an FDT (`d00dfeed`); x1 is 0, so
this loader passes boot args in x0, the SCTLR-like value in x2, and does not deliver a DTB pointer in
x0..x3 at entry. Note this is the XNULOADER→XNU handoff; the kernel may relocate/construct its device
tree later. (Observation, not a gate.)

## 4. Entry bytes and the executed trampoline

```
### entry bytes 0xF745D4A8 (32 B)
0000f745d4a8: ed0a0014 b #0xf746005c
0000f745d4ac: 1f2003d5 nop
0000f745d4b0: 1f2003d5 nop
0000f745d4b4: 1f2003d5 nop
0000f745d4b8: 1f2003d5 nop
0000f745d4bc: 1f2003d5 nop
0000f745d4c0: 1f2003d5 nop
0000f745d4c4: 1f2003d5 nop

### executed trampoline stream 0xF746005C..0xF7460130
0000f746005c: df4f03d5 msr daifset, #0xf
0000f7460060: f40300aa mov x20, x0
0000f7460064: 150080d2 mov x21, #0
0000f7460068: e9ffffd0 adrp x9, #0xf745e000
0000f746006c: 29c11f91 add x9, x9, #0x7f0
0000f7460070: 2a0940f9 ldr x10, [x9, #0x10]
0000f7460074: 5f0500f1 cmp x10, #1
0000f7460078: 61010054 b.ne #0xf74600a4
0000f746007c: 000080d2 mov x0, #0
0000f7460080: 010080d2 mov x1, #0
0000f7460084: 420080d2 mov x2, #2
0000f7460088: 230080d2 mov x3, #1
0000f746008c: 0b1038d5 mrs x11, sctlr_el1
0000f7460090: 6bf97f92 and x11, x11, #0xfffffffffffffffe
0000f7460094: 0b1018d5 msr sctlr_el1, x11
0000f7460098: df3f03d5 isb
0000f746009c: 290540f9 ldr x9, [x9, #8]
0000f74600a0: 20011fd6 br x9
0000f74600a4: e0ffffd0 adrp x0, #0xf745e000
0000f74600a8: 00000091 add x0, x0, #0
0000f74600ac: 00c018d5 msr vbar_el1, x0
0000f74600b0: 9f1010d5 msr oslar_el1, xzr
0000f74600b4: e9ffffd0 adrp x9, #0xf745e000
0000f74600b8: 29c11f91 add x9, x9, #0x7f0
0000f74600bc: 2a0940f9 ldr x10, [x9, #0x10]
0000f74600c0: 5f0900f1 cmp x10, #2
0000f74600c4: 61010054 b.ne #0xf74600f0
0000f74600c8: 000080d2 mov x0, #0
0000f74600cc: 010080d2 mov x1, #0
0000f74600d0: 420080d2 mov x2, #2
0000f74600d4: 430080d2 mov x3, #2
0000f74600d8: 0b1038d5 mrs x11, sctlr_el1
0000f74600dc: 6bf97f92 and x11, x11, #0xfffffffffffffffe
0000f74600e0: 0b1018d5 msr sctlr_el1, x11
0000f74600e4: df3f03d5 isb
0000f74600e8: 290540f9 ldr x9, [x9, #8]
0000f74600ec: 20011fd6 br x9
0000f74600f0: 960640f9 ldr x22, [x20, #8]
0000f74600f4: 970a40f9 ldr x23, [x20, #0x10]
0000f74600f8: 980e40f9 ldr x24, [x20, #0x18]
0000f74600fc: 99eaffd0 adrp x25, #0xf71b2000
0000f7460100: 9a6a41f9 ldr x26, [x20, #0x2d0]
0000f7460104: 7fd01bd5 msr tpidrro_el0, xzr
0000f7460108: 5fd01bd5 msr tpidr_el0, xzr
0000f746010c: 80590090 adrp x0, #0xf7f90000
0000f7460110: 00000091 add x0, x0, #0
0000f7460114: 0000168b add x0, x0, x22
0000f7460118: 000017cb sub x0, x0, x23
0000f746011c: bf4100d5 msr spsel, #1
0000f7460120: 1f000091 mov sp, x0
0000f7460124: 40590090 adrp x0, #0xf7f88000
0000f7460128: 00000091 add x0, x0, #0
0000f746012c: 0000168b add x0, x0, x22
(53 instructions)

```

The 32 bytes at 0xF745D4A8 are `b 0xF746005C` followed by NOP padding; the entry is a branch
trampoline. The mode word is at `0xF745E7F0` (`"XNULDRST"` signature; `[+0x10]` = 0 → mode 0, boot
CPU cold boot), which selects the third path at 0xF74600F0: build EL1 stack, zero a 16 KiB block
(0xF746015C-164, 0x800 qwords), then run the MMU setup at 0xF7460324.

## 5. First MMU-enabling sysreg writes (single-step + breakpoint capture)

| PC | instruction | register -> value | notes |
|---|---|---|---|
| `0xF7460330` | `msr tcr_el1, x1` | **TCR_EL1 = 0x00000022A51A251A** | x1 loaded from `[0xF71B04E0]` (config data) |
| `0xF7464C08` | `msr ttbr0_el1, x0` | **TTBR0_EL1 = 0x00000000F71B2000** | inside the function called by `bl 0xF7464C04` at 0xF746033C |
| `0xF746034C` | `msr ttbr1_el1, x0` | **TTBR1_EL1 = 0x00000000F71B3000** | `(x25 + 0x1000) & 0xffffffffffff` |
| `0xF7460394` | `msr mair_el1, x0` | **MAIR_EL1 = 0xC08044F00BB44FF** | built by the movk/orr sequence at 0xF7460350-390 |
| `0xF74603D0` | `msr vbar_el1, x0` | VBAR_EL1 = `0xFFFFFFF007459000` | high VA while MMU still off |
| `0xF7460424` | `msr sctlr_el1, x0` | **SCTLR_EL1 = 0x3454593D** | x0 built by movk at 0xF7460414-420; M=1, C=1, I=1, SA=1 |
| `0xF7460428` | `isb` | — | MMU on after this |

TCR_EL1 decode (`0x22A51A251A`):

| field | value | meaning |
|---|---|---|
| T0SZ | 26 | 64−26 = 38-bit low VA |
| TG0 | 0 | **4 KiB granule for TTBR0** |
| T1SZ | 26 | 38-bit high VA |
| TG1 | 2 | **16 KiB granule for TTBR1** |
| IPS | 2 | 40-bit PA |
| ASID | 2 | |

So the hypothesis "16 KiB granule + TTBR1" is only half right: TTBR1 uses the 16 KiB granule (TG1=2)
but TTBR0 uses 4 KiB (TG0=0); both halves are 38-bit VA (T0SZ=T1SZ=26), IPS 40-bit. The 16 KiB block
zeroed at 0xF746015C is page zeroing, not proof of a 16 KiB TTBR0 granule.

Address translation seen by the kernel: `virtBase − physBase` = `0xFFFFFFF004000000 − 0xF4000000`
= **`0xFFFFFFEF10000000`** (x22/x23 from boot args at 0xF74600F0-118). Therefore:
- kernel PA base `0xF7004000` → VA `0xFFFFFFF007004000`;
- entry PA `0xF745D4A8` → VA `0xFFFFFFF00745D4A8`;
- **first high-VA fetch** after the SCTLR write: PC `0xFFFFFFF0074529D4`
  (= PA `0xF74529D4`, first instruction `sub sp, sp, #0xD0`, reached via `ret` at 0xF74604B0 with
  x30 already `0xFFFFFFF0074529D4`).

First kernel serial output is the Darwin banner at offset 26,516; there is no earlier kernel write
between the jump line and it.

## 6. What xlt must match to get past the current silent stop

1. At PA 0xF745D4A8, execute `b 0xF746005C` and the mode-0 trampoline (DAIF set, stack build, 16 KiB
   zeroing) — bytes are in firmware RAM and equal to the payload image.
2. Load the kernel page tables: TTBR0_EL1 `0xF71B2000` (4 KiB granule identity map), TTBR1_EL1
   `0xF71B3000` (**16 KiB granule** high map), TCR_EL1 `0x22A51A251A`, MAIR_EL1
   `0xC08044F00BB44FF`, VBAR_EL1 `0xFFFFFFF007459000`.
3. Set SCTLR_EL1 to `0x3454593D` (M=1) and ISB, then fetch the first high VA
   `0xFFFFFFF0074529D4` and continue; the first visible effect is the Darwin banner on the serial
   port at offset 26,516.
4. The engine currently stops silently after printing `jumping to f745d4a8`; the most likely missing
   piece is the high-VA TTBR1 walk with **16 KiB granule** (TG1=2) while TTBR0 stays 4 KiB (TG0=0),
   plus the SCTLR.M transition. That is the exact configuration to add/verify in the P2 MMU model.

t132 (xlt, 7G) serial is 26,628 B: `XNULOADER` at 25,321 (+115 vs TCG 25,206), `jumping` line at
26,607 (+112), then silence. The +112 B delta before the jump is two extra BdsDxe
`Driver … was discovered but not loaded!!` lines from xlt StartImage failures (`SmbiosPlatformDxe`
at `0x1FFD03000`, `PciHostBridgeDxe` at `0x1FFCE3000` "Unsupported"); TCG has two StartImage failures
(`0x1FFD3E000`, `QemuKernelLoaderFsDxe` at `0x1FFC1C000`) and zero "discovered but not loaded" lines.
All other prefix lines differ only in module load addresses (same byte lengths). Inputs (firmware,
vars, ESP, payload, cmdline `loader_return_after=1440`) are identical between t132/t133/t136; the only
reference variable is RAM size 7G vs 12G, which does not change the jump target or first-output offset.

## 7. Artifacts

| file | sha256 |
|---|---|
| `/data3/xlt-logs/t136/serial-t136-7g-r1.log` | `a6bd8ed0e74f7f14d6aca5d40d810952ec097b44cae311a1c6ca66e7921b40f5` |
| `/data3/xlt-logs/t136/entry-gdb7g.json` | `a769053bc01136ac63c6151bafe4627b3b276b0bf812e2957157d89493c0e849` |
| `/data3/xlt-logs/t136/switch-7g.json` | `628d021b21204652477c6300102260b84823d666a9fdd7e95984f11912112b75` |
| `/data3/xlt-logs/t136/mmu-hits.json` | `e98c9e99bd0eef7ea9dcc4c73ab24842ca80805f90efed79cec7b041eb59eb95` |
| `/data2/xlt-work/t136/switch_trace.py` | `9837c40e7640ec4f700e9b6e1061cbf7e7040849f187c391ba6c130bed40020b` |
| `/data2/xlt-work/t136/hit_trace.py` | `9dea69c13397228cd2d90a4485193abc6352da491b2e4f5cf4105f4d0e29d8f0` |
| `/data2/xlt-work/t136/rsp_capture.py` | `d53ffccced1ccb543e21f5333df53f8831767c306454238174033ca616e49928` |
| `/data2/xlt-work/t136/run_switch.sh` | `d28047ecfe1f363bd8376027db57eef1aa95a8eb92aa6ebcce012d9a5555e4d7` |

Gates: `python3 tools/provenance-check.py --root .` clean (617 tracked files); `python3
tools/check-links.py` reports the same 57 pre-existing problems over 415 references as on main
(none in this report's commands).
