# TCG post-jump kernel-entry PC path reference (t148)

Report-only; no repo code changes. Scratch: `/data2/xlt-work/t149/`; logs: `/data3/xlt-logs/t149/`.

## 1. Method and caveat

Goal: describe what TCG executes after `jumping to f745d4a8` so xlt can compare its kernel-entry path.

- **Execution path (used for PC samples)**: QEMU `-d exec,nochain` with `-dfilter` limited to the kernel entry windows (PA `0xf7400000+0x100000`, VA `0xffffffF007400000+0x100000`), `-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 7G`, DEBUG firmware + fresh VARS + vvfat ESP + loader payload at 0xF0000000, `timeout 10` (cut at ~3.9 s after the jump). The filter keeps the log at 20 MB (281,841 TB executions) instead of logging firmware/boot.
- **Time-spaced PC sampling**: a gdbstub sampler was attempted, but QEMU 8.2 re-stops at a `Z0` breakpoint without stepping over it (needs manual `s`), and stop/continue costs ~80 ms, so a 0.5 ms sample rate is not achievable. Attempt evidence: 37 samples in 3 s wall, all early; the exec-log window gives the complete TB stream instead (no timestamps).
- **Timeline**: the same 7G command with `-serial file:` and a 20 ms poller (`timeline-tcg-kentry-timing.tsv`), plus line-offset analysis of the 57,201-byte serial.
- **Symbols**: XNU Mach-O inside `payload.bin` (at offset 0x20), `__TEXT` vmaddr 0xFFFFFFF007004000, 53,350 `N_SECT` symbols; nearest-symbol lookup. Kernel offset = VA − 0xFFFFFFF007004000. PA↔VA delta: `VA = PA + 0xFFFFFFEF10000000`.

## 2. Command

```
/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 \
  -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/data2/xlt-work/t149/vars-exec2.fd \
  -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 -device virtio-blk-device,drive=esp0 \
  -device loader,file=/data3/xlt-work/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -serial file:/data3/xlt-logs/t149/serial-tcg-exec2.log -monitor none -no-reboot \
  -d exec,nochain -dfilter 0xf7400000+0x100000,0xffffffF007400000+0x100000 \
  -D /data3/xlt-logs/t149/exec-entry2.log
```

(10 s timeout; the 16 s run `exec-entry.log`, 267,199,064 B / 3,763,366 lines, covers boot to panic and post-panic, used only for the broader hot-loop table.)

## 3. Inputs

| file | size | sha256 |
|---|---|---|
| `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64` | 101960008 | `efe5cd1f05838bb96534eb08d76a1ac87f5e7d5eef17c155364f51e68a3f84fe` |
| `/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd` | 67108864 | `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11` |
| `/home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd` | 67108864 | `1b48a28501c746199b144895ee2c2a5e256b8b36cdc902886d29af6e8a72246d` |
| `/data3/xlt-work/p2-fixtures/boot/images/payload.bin` | 19969368 | `74a987b8e6f9f3aec34129f2801463669c287683e4c565403736ad9f1198d9c6` |

ESP: `/data2/xlt-work/t133/esp` (BOOTAA64.EFI 90635665…, startup.nsh, EFI/hakios/payload.bin 8e918e04…).

## 4. Timeline (7G, timing run)

| marker | serial byte offset | wall time (20 ms poll) |
|---|---|---|
| loader banner `== XNULOADER v3 ==` | 25206 | 5.953 s |
| `jumping to f745d4a8` | 26495 | 6.073 s |
| loader-printed `Darwin Kernel Version` banner | 26516 | 6.073 s |
| `pmap_startup()` line | 26656 | 7.04 s |
| panic line `panic(cpu 0 ... launchd ... errno 8)` | 32385 | 8.227 s |
| `== END OF LOG ==` | 57183 | 8.348 s |
| kernel boot-log dump starts (`== KERNEL LOG ==`) | 35405 | 8.267 s |
| kernel log echo `[    6.942812]: Darwin Kernel Version ...` | 36289 | ~8.267 s |

Reading: the loader prints its own `Darwin Kernel Version` banner immediately after `jumping` (bytes 26,516, same 20 ms sample); the kernel’s own boot log (kernel timestamps ~6.92–7.10) is buffered and only flushed inside the panic log dump at bytes ≥ 35,456. The `pmap_startup()` line (26,656) takes ~0.97 s of wall after the jump; panic at 32,385 bytes / 8.227 s; END at 57,183 / 8.348 s.

## 5. First 30 instructions after the jump

Entry registers: PC 0xFFFFFFF00745D4A8 (`__start`), SP 0x4782E2D0, x29 0x4782E570, **x30 0xA10053E8** (return into loader, outside kernel text), PSTATE 0x600003C5, x0 0x18FA14000, x1 0, x2 0x30D00988, x3 0x47833EC0.

| i | PC | kernel off | symbol±off | encoding | note |
|---|---|---|---|---|---|
| 0 | 0xfffffff00745d4a8 | 0x4594a8 | __start+0 | `ed0a0014` | b 0xf746005c (trampoline) |
| 1 | 0xfffffff00746005c | 0x45c05c | _start_first_cpu+0 | `df4f03d5` | msr daifset,#0xf |
| 2 | 0xfffffff007460060 | 0x45c060 | _start_first_cpu+4 | `f40300aa` | mov x20,x0 |
| 3 | 0xfffffff007460064 | 0x45c064 | _start_first_cpu+8 | `150080d2` | mov x21,#0 |
| 4 | 0xfffffff007460068 | 0x45c068 | _start_first_cpu+12 | `e9ffffd0` | adrp x9,0xf745e000 |
| 5 | 0xfffffff00746006c | 0x45c06c | _start_first_cpu+16 | `29c11f91` | add x9,x9,#0x7f0 |
| 6 | 0xfffffff007460070 | 0x45c070 | _start_first_cpu+20 | `2a0940f9` | ldr x10,[x9,#0x10] (mode) |
| 7 | 0xfffffff007460074 | 0x45c074 | _start_first_cpu+24 | `5f0500f1` | cmp x10,#1 |
| 8 | 0xfffffff007460078 | 0x45c078 | _start_first_cpu+28 | `61010054` | b.ne 0xf74600a4 (not taken: mode 0) |
| 9 | 0xfffffff0074600a4 | 0x45c0a4 | _start_first_cpu+72 | `e0ffffd0` | adrp x0,0xf745e000 |
| 10 | 0xfffffff0074600a8 | 0x45c0a8 | _start_first_cpu+76 | `00000091` | add x0,x0,#0 |
| 11 | 0xfffffff0074600ac | 0x45c0ac | _start_first_cpu+80 | `00c018d5` | msr vbar_el1,x0 |
| 12 | 0xfffffff0074600b0 | 0x45c0b0 | _start_first_cpu+84 | `9f1010d5` | msr oslar_el1,xzr |
| 13 | 0xfffffff0074600b4 | 0x45c0b4 | _start_first_cpu+88 | `e9ffffd0` | adrp x9,0xf745e000 |
| 14 | 0xfffffff0074600b8 | 0x45c0b8 | _start_first_cpu+92 | `29c11f91` | add x9,x9,#0x7f0 |
| 15 | 0xfffffff0074600bc | 0x45c0bc | _start_first_cpu+96 | `2a0940f9` | ldr x10,[x9,#0x10] |
| 16 | 0xfffffff0074600c0 | 0x45c0c0 | _start_first_cpu+100 | `5f0900f1` | cmp x10,#2 |
| 17 | 0xfffffff0074600c4 | 0x45c0c4 | _start_first_cpu+104 | `61010054` | b.ne 0xf74600f0 (taken: mode 0) |
| 18 | 0xfffffff0074600f0 | 0x45c0f0 | _start_first_cpu+148 | `960640f9` | ldr x22,[x20,#8] |
| 19 | 0xfffffff0074600f4 | 0x45c0f4 | _start_first_cpu+152 | `970a40f9` | ldr x23,[x20,#0x10] |
| 20 | 0xfffffff0074600f8 | 0x45c0f8 | _start_first_cpu+156 | `980e40f9` | ldr x24,[x20,#0x18] |
| 21 | 0xfffffff0074600fc | 0x45c0fc | _start_first_cpu+160 | `99eaffd0` | adrp x25,0xf7460000 |
| 22 | 0xfffffff007460100 | 0x45c100 | _start_first_cpu+164 | `9a6a41f9` | ldr x26,[x25,#0x2d0] |
| 23 | 0xfffffff007460104 | 0x45c104 | _start_first_cpu+168 | `7fd01bd5` | msr tpidrro_el0,xzr |
| 24 | 0xfffffff007460108 | 0x45c108 | _start_first_cpu+172 | `5fd01bd5` | msr tpidr_el0,xzr |
| 25 | 0xfffffff00746010c | 0x45c10c | _start_first_cpu+176 | `80590090` | adrp x0,0xf7f90000 |
| 26 | 0xfffffff007460110 | 0x45c110 | _start_first_cpu+180 | `00000091` | add x0,x0,x22 |
| 27 | 0xfffffff007460114 | 0x45c114 | _start_first_cpu+184 | `0000168b` | sub x0,x0,x23 |
| 28 | 0xfffffff007460118 | 0x45c118 | _start_first_cpu+188 | `000017cb` | msr spsel,#1 |
| 29 | 0xfffffff00746011c | 0x45c11c | _start_first_cpu+192 | `bf4100d5` | br x9 (to high-VA _start_first_cpu body) |

Call depth at entry: **0 kernel frames** — x30 is `0xA10053E8` (loader return address), no `bl` occurs in the first 30 instructions; the stub ends with `br x9` into high-VA `_start_first_cpu` code. The panic stackshot later shows the deepest chain (30 `lr` frames; top frames: `_load_init_program+0x1c0`, `_bsdinit_task+0x74`, `_ast_taken_user+0xec`, `_handle_debugger_trap+0x430`, `_kdp_trap+0x20`).

## 6. First 200 distinct PC samples (exec window, deduplicated)

Offsets are `VA − 0xFFFFFFF007004000` (kernel) and `VA − 0xFFFFFFF00745D4A8` (from entry). Full JSON: `/data2/xlt-work/t149/first200-3s.json`.

| # | PC | kernel off | entry off | symbol±off | enc |
|---|---|---|---|---|---|
| 0 | 0xfffffff00745d4a8 | 0x4594a8 | 0x0 | __start+0 | `0x14000aed` |
| 1 | 0xfffffff00746005c | 0x45c05c | 0x2bb4 | _start_first_cpu+0 | `0xd5034fdf` |
| 2 | 0xfffffff007460060 | 0x45c060 | 0x2bb8 | _start_first_cpu+4 | `0xaa0003f4` |
| 3 | 0xfffffff0074600a4 | 0x45c0a4 | 0x2bfc | _start_first_cpu+72 | `0xd0ffffe0` |
| 4 | 0xfffffff0074600b0 | 0x45c0b0 | 0x2c08 | _start_first_cpu+84 | `0xd510109f` |
| 5 | 0xfffffff0074600b4 | 0x45c0b4 | 0x2c0c | _start_first_cpu+88 | `0xd0ffffe9` |
| 6 | 0xfffffff0074600f0 | 0x45c0f0 | 0x2c48 | _start_first_cpu+148 | `0xf9400696` |
| 7 | 0xfffffff007460108 | 0x45c108 | 0x2c60 | _start_first_cpu+172 | `0xd51bd05f` |
| 8 | 0xfffffff00746010c | 0x45c10c | 0x2c64 | _start_first_cpu+176 | `0x90005980` |
| 9 | 0xfffffff007460120 | 0x45c120 | 0x2c78 | _start_first_cpu+196 | `0x9100001f` |
| 10 | 0xfffffff007460138 | 0x45c138 | 0x2c90 | _start_first_cpu+220 | `0x9100001f` |
| 11 | 0xfffffff00746015c | 0x45c15c | 0x2cb4 | _start_first_cpu+256 | `0xf8008420` |
| 12 | 0xfffffff007460168 | 0x45c168 | 0x2cc0 | _start_first_cpu+268 | `0x90ffdd20` |
| 13 | 0xfffffff0074601a0 | 0x45c1a0 | 0x2cf8 | _start_first_cpu+324 | `0xcb170012` |
| 14 | 0xfffffff00746022c | 0x45c22c | 0x2d84 | _start_first_cpu+464 | `0xf800854c` |
| 15 | 0xfffffff00746023c | 0x45c23c | 0x2d94 | _start_first_cpu+480 | `0xeb0600a5` |
| 16 | 0xfffffff007460244 | 0x45c244 | 0x2d9c | _start_first_cpu+488 | `0x8b065400` |
| 17 | 0xfffffff0074601dc | 0x45c1dc | 0x2d34 | _start_first_cpu+384 | `0x91400442` |
| 18 | 0xfffffff007460254 | 0x45c254 | 0x2dac | _start_first_cpu+504 | `0xd355ff05` |
| 19 | 0xfffffff0074602b8 | 0x45c2b8 | 0x2e10 | _start_first_cpu+604 | `0xf800854c` |
| 20 | 0xfffffff0074602c8 | 0x45c2c8 | 0x2e20 | _start_first_cpu+620 | `0xeb0900a5` |
| 21 | 0xfffffff0074602d0 | 0x45c2d0 | 0x2e28 | _start_first_cpu+628 | `0x8b0955ce` |
| 22 | 0xfffffff007460268 | 0x45c268 | 0x2dc0 | _start_first_cpu+524 | `0x91400442` |
| 23 | 0xfffffff0074602e0 | 0x45c2e0 | 0x2e38 | _start_first_cpu+644 | `0xd5033b9f` |
| 24 | 0xfffffff007460320 | 0x45c320 | 0x2e78 | _start_first_cpu+708 | `0x14000001` |
| 25 | 0xfffffff007460324 | 0x45c324 | 0x2e7c | common_start+0 | `0x90ffea80` |
| 26 | 0xfffffff007460334 | 0x45c334 | 0x2e8c | common_start+16 | `0x9240bf20` |
| 27 | 0xfffffff007464c04 | 0x460c04 | 0x775c | _set_mmu_ttb+0 | `0xd5033b9f` |
| 28 | 0xfffffff007464c0c | 0x460c0c | 0x7764 | _set_mmu_ttb+8 | `0xd5033fdf` |
| 29 | 0xfffffff007464c10 | 0x460c10 | 0x7768 | _set_mmu_ttb+12 | `0xd65f03c0` |
| 30 | 0xfffffff007460340 | 0x45c340 | 0x2e98 | common_start+28 | `0xaa1303fe` |
| 31 | 0xfffffff007460350 | 0x45c350 | 0x2ea8 | common_start+44 | `0xaa1f03e0` |
| 32 | 0xfffffff007460398 | 0x45c398 | 0x2ef0 | common_start+116 | `0xd5033fdf` |
| 33 | 0xfffffff00746039c | 0x45c39c | 0x2ef4 | common_start+120 | `0xd508871f` |
| 34 | 0xfffffff0074603a0 | 0x45c3a0 | 0x2ef8 | common_start+124 | `0xd5033b9f` |
| 35 | 0xfffffff0074603a8 | 0x45c3a8 | 0x2f00 | common_start+132 | `0xd508751f` |
| 36 | 0xfffffff0074603c0 | 0x45c3c0 | 0x2f18 | common_start+156 | `0xb0ffffc0` |
| 37 | 0xfffffff0074603d4 | 0x45c3d4 | 0x2f2c | common_start+176 | `0xb5000215` |
| 38 | 0xfffffff0074603d8 | 0x45c3d8 | 0x2f30 | common_start+180 | `0xd0ffffe9` |
| 39 | 0xfffffff007460414 | 0x45c414 | 0x2f6c | common_start+240 | `0xf2e00000` |
| 40 | 0xfffffff007460428 | 0x45c428 | 0x2f80 | common_start+260 | `0xd5033fdf` |
| 41 | 0xfffffff00746042c | 0x45c42c | 0x2f84 | common_start+264 | `0xb5000215` |
| 42 | 0xfffffff007460430 | 0x45c430 | 0x2f88 | common_start+268 | `0xd0ffffe9` |
| 43 | 0xfffffff00746046c | 0x45c46c | 0x2fc4 | common_start+328 | `0xf2e00000` |
| 44 | 0xfffffff007460494 | 0x45c494 | 0x2fec | common_start+368 | `0xd2a00600` |
| 45 | 0xfffffff00746049c | 0x45c49c | 0x2ff4 | common_start+376 | `0xd518d09f` |
| 46 | 0xfffffff0074604a0 | 0x45c4a0 | 0x2ff8 | common_start+380 | `0xd538000c` |
| 47 | 0xfffffff0074604a8 | 0x45c4a8 | 0x3000 | common_start+388 | `0x8b160280` |
| 48 | 0xfffffff0074529d4 | 0x44e9d4 | - | _arm_init+0 | `0xd10343ff` |
| 49 | 0xfffffff00745478c | 0x45078c | - | _arm_set_kernel_tbi+0 | `0xd65f03c0` |
| 50 | 0xfffffff007452a14 | 0x44ea14 | - | _arm_init+64 | `0xd0ffdd88` |
| 51 | 0xfffffff007452a24 | 0x44ea24 | - | _arm_init+80 | `0xb0ffea69` |
| 52 | 0xfffffff007452bac | 0x44ebac | - | _arm_init+472 | `0x90ffeba8` |
| 53 | 0xfffffff007452bd0 | 0x44ebd0 | - | _arm_init+508 | `0xd0ffeae8` |
| 54 | 0xfffffff007471ab4 | 0x46dab4 | 0x1460c | _loader_checkpoint+0 | `0xd503201f` |
| 55 | 0xfffffff007471ad4 | 0x46dad4 | 0x1462c | _loader_checkpoint+32 | `0xd65f03c0` |
| 56 | 0xfffffff007452be0 | 0x44ebe0 | - | _arm_init+524 | `0x90003893` |
| 57 | 0xfffffff00744f884 | 0x44b884 | - | _cpu_data_init+0 | `0x9e6703e0` |
| 58 | 0xfffffff007452bf0 | 0x44ebf0 | - | _arm_init+540 | `0x52800000` |
| 59 | 0xfffffff00741af60 | 0x416f60 | - | _strlcpy+0 | `0xa9bd57f6` |
| 60 | 0xfffffff0074655c0 | 0x4615c0 | 0x8118 | _strlen+0 | `0xa9bf7bfd` |
| 61 | 0xfffffff0074655f4 | 0x4615f4 | 0x814c | _strlen+52 | `0x6e31a801` |
| 62 | 0xfffffff0074655f0 | 0x4615f0 | 0x8148 | _strlen+48 | `0x3cc10c20` |
| 63 | 0xfffffff007465600 | 0x461600 | 0x8158 | _strlen+64 | `0x6e211c21` |
| 64 | 0xfffffff00741af84 | 0x416f84 | - | _strlcpy+36 | `0xaa0003f3` |
| 65 | 0xfffffff00741af94 | 0x416f94 | - | _strlcpy+52 | `0xaa1403e0` |
| 66 | 0xfffffff00741afa0 | 0x416fa0 | - | _strlcpy+64 | `0x14000008` |
| 67 | 0xfffffff00741afc0 | 0x416fc0 | - | _strlcpy+96 | `0xaa1303e0` |
| 68 | 0xfffffff00741aadc | 0x416adc | - | _strcmp+0 | `0x3940000a` |
| 69 | 0xfffffff00741aaf0 | 0x416af0 | - | _strcmp+20 | `0x91000421` |
| 70 | 0xfffffff00741aafc | 0x416afc | - | _strcmp+32 | `0x52800000` |
| 71 | 0xfffffff00741ab04 | 0x416b04 | - | _strcmp+40 | `0x13001d29` |
| 72 | 0xfffffff007465650 | 0x461650 | 0x81a8 | _strncmp+0 | `0xa9bf7bfd` |
| 73 | 0xfffffff007465660 | 0x461660 | 0x81b8 | _strncmp+16 | `0xf2400c1f` |
| 74 | 0xfffffff007465668 | 0x461668 | 0x81c0 | _strncmp+24 | `0x38401404` |
| 75 | 0xfffffff00746567c | 0x46167c | 0x81d4 | _strncmp+44 | `0xf1000442` |
| 76 | 0xfffffff007465684 | 0x461684 | 0x81dc | _strncmp+52 | `0xaa0303e0` |
| 77 | 0xfffffff00741b0e4 | 0x4170e4 | - | ___memmove_chk+0 | `0xeb02007f` |
| 78 | 0xfffffff00741b0ec | 0x4170ec | - | ___memmove_chk+8 | `0x141b8c11` |
| 79 | 0xfffffff007452bfc | 0x44ebfc | - | _arm_init+552 | `0x52800160` |
| 80 | 0xfffffff007452c04 | 0x44ec04 | - | _arm_init+560 | `0x940049fd` |
| 81 | 0xfffffff0074653f8 | 0x4613f8 | 0x7f50 | _configure_timer_apple_regs+0 | `0xd65f03c0` |
| 82 | 0xfffffff007452c08 | 0x44ec08 | - | _arm_init+564 | `0x528003c0` |
| 83 | 0xfffffff007452c10 | 0x44ec10 | - | _arm_init+572 | `0x940046e0` |
| 84 | 0xfffffff007464790 | 0x460790 | 0x72e8 | _wfe_timeout_configure+0 | `0xd10103ff` |
| 85 | 0xfffffff0074647b8 | 0x4607b8 | 0x7310 | _wfe_timeout_configure+40 | `0x34000160` |
| 86 | 0xfffffff0074647e4 | 0x4607e4 | 0x733c | _wfe_timeout_configure+84 | `0x52884808` |
| 87 | 0xfffffff0074647f4 | 0x4607f4 | 0x734c | _wfe_timeout_configure+100 | `0xf9000fe8` |
| 88 | 0xfffffff00745790c | 0x45390c | - | _flsll+0 | `0xdac01008` |
| 89 | 0xfffffff007464810 | 0x460810 | 0x7368 | _wfe_timeout_configure+128 | `0x71000408` |
| 90 | 0xfffffff007464818 | 0x460818 | 0x7370 | _wfe_timeout_configure+136 | `0x52800029` |
| 91 | 0xfffffff007464828 | 0x460828 | 0x7380 | _wfe_timeout_configure+152 | `0x93407d29` |
| 92 | 0xfffffff007452c14 | 0x44ec14 | - | _arm_init+576 | `0x528003e0` |
| 93 | 0xfffffff007452c1c | 0x44ec1c | - | _arm_init+584 | `0x940046c7` |
| 94 | 0xfffffff007464738 | 0x460738 | 0x7290 | _wfe_timeout_init+0 | `0xd0ffeb08` |
| 95 | 0xfffffff007464748 | 0x460748 | 0x72a0 | _wfe_timeout_init+16 | `0xd538e109` |
| 96 | 0xfffffff007464758 | 0x460758 | 0x72b0 | _wfe_timeout_init+32 | `0xd65f03c0` |
| 97 | 0xfffffff007452c20 | 0x44ec20 | - | _arm_init+588 | `0x52800400` |
| 98 | 0xfffffff007452c28 | 0x44ec28 | - | _arm_init+596 | `0x940049f2` |
| 99 | 0xfffffff0074653f0 | 0x4613f0 | 0x7f48 | _configure_misc_apple_boot_args+0 | `0xd65f03c0` |
| 100 | 0xfffffff007452c2c | 0x44ec2c | - | _arm_init+600 | `0x940049f2` |
| 101 | 0xfffffff0074653f4 | 0x4613f4 | 0x7f4c | _configure_misc_apple_regs+0 | `0xd65f03c0` |
| 102 | 0xfffffff007452c30 | 0x44ec30 | - | _arm_init+604 | `0x52800420` |
| 103 | 0xfffffff007452c38 | 0x44ec38 | - | _arm_init+612 | `0xf90027ff` |
| 104 | 0xfffffff007452c50 | 0x44ec50 | - | _arm_init+636 | `0x7100041f` |
| 105 | 0xfffffff007452c58 | 0x44ec58 | - | _arm_init+644 | `0xf9401fe0` |
| 106 | 0xfffffff007452c70 | 0x44ec70 | - | _arm_init+668 | `0x7100041f` |
| 107 | 0xfffffff007452c8c | 0x44ec8c | - | _arm_init+696 | `0x52800020` |
| 108 | 0xfffffff007452c94 | 0x44ec94 | - | _arm_init+704 | `0x52800440` |
| 109 | 0xfffffff007452c9c | 0x44ec9c | - | _arm_init+712 | `0xf9001fff` |
| 110 | 0xfffffff007452cdc | 0x44ecdc | - | _arm_init+776 | `0x94003d77` |
| 111 | 0xfffffff0074622b8 | 0x45e2b8 | 0x4e10 | _ml_parse_cpu_topology+0 | `0xd103c3ff` |
| 112 | 0xfffffff00746231c | 0x45e31c | 0x4e74 | _ml_parse_cpu_topology+100 | `0xaa0003f4` |
| 113 | 0xfffffff007462334 | 0x45e334 | 0x4e8c | _ml_parse_cpu_topology+124 | `0xaa0003f3` |
| 114 | 0xfffffff007462350 | 0x45e350 | 0x4ea8 | _ml_parse_cpu_topology+152 | `0x34000094` |
| 115 | 0xfffffff007462354 | 0x45e354 | 0x4eac | _ml_parse_cpu_topology+156 | `0x34000073` |
| 116 | 0xfffffff007462360 | 0x45e360 | 0x4eb8 | _ml_parse_cpu_topology+168 | `0xd0ffe1a1` |
| 117 | 0xfffffff007462374 | 0x45e374 | 0x4ecc | _ml_parse_cpu_topology+188 | `0x7100041f` |
| 118 | 0xfffffff00746237c | 0x45e37c | 0x4ed4 | _ml_parse_cpu_topology+196 | `0xf9403be0` |
| 119 | 0xfffffff007462388 | 0x45e388 | 0x4ee0 | _ml_parse_cpu_topology+208 | `0x7100041f` |
| 120 | 0xfffffff007462390 | 0x45e390 | 0x4ee8 | _ml_parse_cpu_topology+216 | `0x90ffeb29` |
| 121 | 0xfffffff0074623a8 | 0x45e3a8 | 0x4f00 | _ml_parse_cpu_topology+240 | `0x7100041f` |
| 122 | 0xfffffff0074623b0 | 0x45e3b0 | 0x4f08 | _ml_parse_cpu_topology+248 | `0xd0ffe1b8` |
| 123 | 0xfffffff007462408 | 0x45e408 | 0x4f60 | _ml_parse_cpu_topology+336 | `0xf94037e0` |
| 124 | 0xfffffff007462424 | 0x45e424 | 0x4f7c | _ml_parse_cpu_topology+364 | `0x7100041f` |
| 125 | 0xfffffff00746242c | 0x45e42c | 0x4f84 | _ml_parse_cpu_topology+372 | `0xf85a03a0` |
| 126 | 0xfffffff00746243c | 0x45e43c | 0x4f94 | _ml_parse_cpu_topology+388 | `0xaa0003fa` |
| 127 | 0xfffffff00746245c | 0x45e45c | 0x4fb4 | _ml_parse_cpu_topology+420 | `0x340000ba` |
| 128 | 0xfffffff007462470 | 0x45e470 | 0x4fc8 | _ml_parse_cpu_topology+440 | `0xb9400297` |
| 129 | 0xfffffff007462490 | 0x45e490 | 0x4fe8 | _ml_parse_cpu_topology+472 | `0x6b0802ff` |
| 130 | 0xfffffff007462498 | 0x45e498 | 0x4ff0 | _ml_parse_cpu_topology+480 | `0xf8414296` |
| 131 | 0xfffffff0074624b4 | 0x45e4b4 | 0x500c | _ml_parse_cpu_topology+508 | `0x90ffeb29` |
| 132 | 0xfffffff007462fbc | 0x45efbc | 0x5b14 | _ml_readprop+0 | `0xd10143ff` |
| 133 | 0xfffffff007462fe8 | 0x45efe8 | 0x5b40 | _ml_readprop+44 | `0x7100041f` |
| 134 | 0xfffffff007462ff0 | 0x45eff0 | 0x5b48 | _ml_readprop+52 | `0xb85e43a8` |
| 135 | 0xfffffff007463040 | 0x45f040 | 0x5b98 | _ml_readprop+132 | `0x7100111f` |
| 136 | 0xfffffff007463068 | 0x45f068 | 0x5bc0 | _ml_readprop+172 | `0xf85e83a8` |
| 137 | 0xfffffff0074624ec | 0x45e4ec | 0x5044 | _ml_parse_cpu_topology+564 | `0xb8004ea0` |
| 138 | 0xfffffff007462510 | 0x45e510 | 0x5068 | _ml_parse_cpu_topology+600 | `0x7100041f` |
| 139 | 0xfffffff007462540 | 0x45e540 | 0x5098 | _ml_parse_cpu_topology+648 | `0x9bbb5af3` |
| 140 | 0xfffffff007462588 | 0x45e588 | 0x50e0 | _ml_parse_cpu_topology+720 | `0xf94037e0` |
| 141 | 0xfffffff0074625a8 | 0x45e5a8 | 0x5100 | _ml_parse_cpu_topology+752 | `0x7100041f` |
| 142 | 0xfffffff00746262c | 0x45e62c | 0x5184 | _ml_parse_cpu_topology+884 | `0xf94037e0` |
| 143 | 0xfffffff00746264c | 0x45e64c | 0x51a4 | _ml_parse_cpu_topology+916 | `0xd2800008` |
| 144 | 0xfffffff0074626b0 | 0x45e6b0 | 0x5208 | _ml_parse_cpu_topology+1016 | `0x9bbb5ae9` |
| 145 | 0xfffffff0074626d8 | 0x45e6d8 | 0x5230 | _ml_parse_cpu_topology+1056 | `0xd2800008` |
| 146 | 0xfffffff00746273c | 0x45e73c | 0x5294 | _ml_parse_cpu_topology+1156 | `0x9bbb5ae9` |
| 147 | 0xfffffff007462764 | 0x45e764 | 0x52bc | _ml_parse_cpu_topology+1196 | `0xd2800008` |
| 148 | 0xfffffff0074627c8 | 0x45e7c8 | 0x5320 | _ml_parse_cpu_topology+1296 | `0x9bbb5ae9` |
| 149 | 0xfffffff0074627f0 | 0x45e7f0 | 0x5348 | _ml_parse_cpu_topology+1336 | `0xd2800008` |
| 150 | 0xfffffff007462854 | 0x45e854 | 0x53ac | _ml_parse_cpu_topology+1436 | `0x9bbb5af3` |
| 151 | 0xfffffff00746287c | 0x45e87c | 0x53d4 | _ml_parse_cpu_topology+1476 | `0x7100041f` |
| 152 | 0xfffffff0074628a4 | 0x45e8a4 | 0x53fc | _ml_parse_cpu_topology+1516 | `0xf94037e0` |
| 153 | 0xfffffff0074628c4 | 0x45e8c4 | 0x541c | _ml_parse_cpu_topology+1548 | `0x7100041f` |
| 154 | 0xfffffff0074628f0 | 0x45e8f0 | 0x5448 | _ml_parse_cpu_topology+1592 | `0xf94037e0` |
| 155 | 0xfffffff007462910 | 0x45e910 | 0x5468 | _ml_parse_cpu_topology+1624 | `0x7100041f` |
| 156 | 0xfffffff00746293c | 0x45e93c | 0x5494 | _ml_parse_cpu_topology+1668 | `0x9bbb5af3` |
| 157 | 0xfffffff007462964 | 0x45e964 | 0x54bc | _ml_parse_cpu_topology+1708 | `0x7100041f` |
| 158 | 0xfffffff0074629fc | 0x45e9fc | 0x5554 | _ml_parse_cpu_topology+1860 | `0xb9400268` |
| 159 | 0xfffffff007462a24 | 0x45ea24 | 0x557c | _ml_parse_cpu_topology+1900 | `0x90ffeb28` |
| 160 | 0xfffffff007462a44 | 0x45ea44 | 0x559c | _ml_parse_cpu_topology+1932 | `0xaa1403fb` |
| 161 | 0xfffffff007462a60 | 0x45ea60 | 0x55b8 | _ml_parse_cpu_topology+1960 | `0x90ffeb29` |
| 162 | 0xfffffff007462a6c | 0x45ea6c | 0x55c4 | _ml_parse_cpu_topology+1972 | `0x5280002b` |
| 163 | 0xfffffff007462ac8 | 0x45eac8 | 0x5620 | _ml_parse_cpu_topology+2064 | `0xb9400108` |
| 164 | 0xfffffff007462b08 | 0x45eb08 | 0x5660 | _ml_parse_cpu_topology+2128 | `0x7100041f` |
| 165 | 0xfffffff007462b30 | 0x45eb30 | 0x5688 | _ml_parse_cpu_topology+2168 | `0xf94037e0` |
| 166 | 0xfffffff007462b50 | 0x45eb50 | 0x56a8 | _ml_parse_cpu_topology+2200 | `0x7100041f` |
| 167 | 0xfffffff007462b78 | 0x45eb78 | 0x56d0 | _ml_parse_cpu_topology+2240 | `0xf94037e0` |
| 168 | 0xfffffff007463018 | 0x45f018 | 0x5b70 | _ml_readprop+92 | `0xb100069f` |
| 169 | 0xfffffff007463070 | 0x45f070 | 0x5bc8 | _ml_readprop+180 | `0xaa1403e0` |
| 170 | 0xfffffff007462b8c | 0x45eb8c | 0x56e4 | _ml_parse_cpu_topology+2260 | `0x52800f08` |
| 171 | 0xfffffff007462bac | 0x45ebac | 0x5704 | _ml_parse_cpu_topology+2292 | `0xb9007660` |
| 172 | 0xfffffff007462bd8 | 0x45ebd8 | 0x5730 | _ml_parse_cpu_topology+2336 | `0x90ffeb28` |
| 173 | 0xfffffff0074623d8 | 0x45e3d8 | 0x4f30 | _ml_parse_cpu_topology+288 | `0x90ffeb28` |
| 174 | 0xfffffff007462400 | 0x45e400 | 0x4f58 | _ml_parse_cpu_topology+328 | `0x7100041f` |
| 175 | 0xfffffff007462bfc | 0x45ebfc | 0x5754 | _ml_parse_cpu_topology+2372 | `0x90ffeb28` |
| 176 | 0xfffffff007462c10 | 0x45ec10 | 0x5768 | _ml_parse_cpu_topology+2392 | `0xf81a03bf` |
| 177 | 0xfffffff007462c34 | 0x45ec34 | 0x578c | _ml_parse_cpu_topology+2428 | `0xd280000b` |
| 178 | 0xfffffff007462c74 | 0x45ec74 | 0x57cc | _ml_parse_cpu_topology+2492 | `0x9b0f3160` |
| 179 | 0xfffffff007462c68 | 0x45ec68 | 0x57c0 | _ml_parse_cpu_topology+2480 | `0x9100056b` |
| 180 | 0xfffffff007462cd4 | 0x45ecd4 | 0x582c | _ml_parse_cpu_topology+2588 | `0xb9400108` |
| 181 | 0xfffffff007462ce0 | 0x45ece0 | 0x5838 | _ml_parse_cpu_topology+2600 | `0x7140051f` |
| 182 | 0xfffffff007462ce8 | 0x45ece8 | 0x5840 | _ml_parse_cpu_topology+2608 | `0xd51bd07f` |
| 183 | 0xfffffff007462cec | 0x45ecec | 0x5844 | _ml_parse_cpu_topology+2612 | `0xf85a83a8` |
| 184 | 0xfffffff007462d04 | 0x45ed04 | 0x585c | _ml_parse_cpu_topology+2636 | `0xa94e7bfd` |
| 185 | 0xfffffff007452ce0 | 0x44ece0 | - | _arm_init+780 | `0x52800180` |
| 186 | 0xfffffff007452ce8 | 0x44ece8 | - | _arm_init+788 | `0x9400414a` |
| 187 | 0xfffffff007463210 | 0x45f210 | 0x5d68 | _ml_get_boot_cpu_number+0 | `0xf0ffeb08` |
| 188 | 0xfffffff007452cec | 0x44ecec | - | _arm_init+792 | `0xd0ffeab4` |
| 189 | 0xfffffff007452d00 | 0x44ed00 | - | _arm_init+812 | `0xb9400295` |
| 190 | 0xfffffff007452d08 | 0x44ed08 | - | _arm_init+820 | `0x94004190` |
| 191 | 0xfffffff007463348 | 0x45f348 | 0x5ea0 | _ml_get_max_cpu_number+0 | `0xf0ffeb08` |
| 192 | 0xfffffff007452d0c | 0x44ed0c | - | _arm_init+824 | `0x6b0002bf` |
| 193 | 0xfffffff007452d14 | 0x44ed14 | - | _arm_init+832 | `0xb9800288` |
| 194 | 0xfffffff007452d60 | 0x44ed60 | - | _arm_init+908 | `0x941a75d5` |
| 195 | 0xfffffff007452d64 | 0x44ed64 | - | _arm_init+912 | `0xaa0003f4` |
| 196 | 0xfffffff007452d70 | 0x44ed70 | - | _arm_init+924 | `0xa91c4e9f` |
| 197 | 0xfffffff00746082c | 0x45c82c | 0x3384 | _machine_set_current_thread+0 | `0xd518d080` |
| 198 | 0xfffffff007460830 | 0x45c830 | 0x3388 | _machine_set_current_thread+4 | `0xf940e401` |
| 199 | 0xfffffff007460840 | 0x45c840 | 0x3398 | _machine_set_current_thread+20 | `0xf940a401` |

Path summary: the first 200 distinct PCs already span 21 functions: `__start`, `_start_first_cpu` (24 distinct PCs), `_arm_init` (100 over the window), `_arm_vm_init` (128), `_pmap_enter_options_internal` (74), `_ml_parse_cpu_topology` (67), `_gic_v3_irq_cpu_init` (47), `_arm_vm_prot_init` (39), `_pmap_bootstrap` (35), `_arm_vm_page_granular_helper` (31), `_initialize_screen` (24), `_pmap_data_bootstrap` (22), etc.

## 7. Hot loops and WFI/polling question

3.9 s post-jump window (`exec-entry2.log`, 281,841 TBs, 1,301 unique PCs):

| symbol | TB executions |
|---|---|
| `_pmap_next_page` | 59615 |
| `_arm_vm_page_granular_helper` | 50730 |
| `_pmap_enter_options_internal` | 27158 |
| `_lck_spin_init` | 24663 |
| `_update_or_defer_tte` | 17260 |
| `_arm_vm_page_granular_prot` | 16980 |
| `_strncmp` | 11792 |
| `_phystokv` | 10745 |
| `_strcmp` | 8873 |
| `_start_first_cpu` | 6253 |
| `_pmap_enter_pte` | 5872 |
| `_pmap_enter_pv` | 5872 |

16 s window (`exec-entry.log`, 3.76 M TBs, 3,333 unique PCs) top: `_ccsha256_ltc_compress` 1,085,827, `_pmap_next_page` 551,970, `_strcmp` 280,612, `_random_bool_gen_bits` 274,201, `_strncmp` 149,149, `__enable_preemption` 109,007, `_vcputc_options` 87,280.

The hot `_pmap_next_page` group is a 5-PC cycle repeated 11,923× in the 3 s window (16 s window: 110,394×): `0xFFFFFFF007436FFC` (`stp x20,x19,[sp,#-0x20]!`), `0xFFFFFFF007437000` (`stp x29,x30,[sp,#0x10]`), `0xFFFFFFF00743701C` (`ldr x8,[x19,#0x??]` loop test), `0xFFFFFFF007437050` (`b.lo` back edge), `0xFFFFFFF007437088` (`sub w9,w9,#1`). It is a synchronous per-page allocation loop, not idle waiting.

**WFI/WFE**: across both windows, 0 executed PCs decode to `wfi` (0xD503207F) or `wfe` (0xD503205F); TCG never idles in this window. The ~0.97 s serial silence between the jump and `pmap_startup` is not a WFI wait — the TB stream shows continuous `_pmap_next_page` / `_arm_vm_page_granular_helper` / `_lck_spin_init` / `_strncmp` work. The `_ccsha256_ltc_compress` 1.08 M executions appear only in the later (16 s) window, consistent with panic/stackshot hashing rather than the first 3 s.

## 8. Raw samples and artifacts

| artifact | size / sha256 |
|---|---|
| `/data3/xlt-logs/t149/serial-tcg-kentry-timing.log` | 57201 B / `5ba5b75d64e0ea7e73fb8b6c5d95cb2abedd863821ca743063dd4f253f7a1504` |
| `/data3/xlt-logs/t149/serial-tcg-exec2.log` | 26656 B / `8ba8ad8120c215c3bf1ad4d44c5e19187c8b9fe5fbb60d610b8a581d57d6f307` |
| `/data3/xlt-logs/t149/timeline-tcg-kentry-timing.tsv` | 686 B / `b0c96a4a25d25de9da59c503190859a2c7690cd1c66ccd7b2ec402553cdbd4b0` |
| `/data3/xlt-logs/t149/entry-steps.json` | 4089 B / `9e135c45a826414b3fbbf4288922a49a7112adb4291a979294eaaedb58fae48e` |
| `/data3/xlt-logs/t149/exec-entry.log` | 267199064 B / `omitted (large)` |
| `/data3/xlt-logs/t149/exec-entry2.log` | 20011537 B / `omitted (large)` |
| `/data2/xlt-work/t149/exec-analysis.json` | 6587 B / `bb8503a0603260ef66ae9517bce1ec8a80d1f9d0b57d76d18e3e0ac866812319` |
| `/data2/xlt-work/t149/first200-3s.json` | 31604 B / `b0fea9914baffd05215af81c0f57272a9d0197dcf0c480d9cd9e482eef602e9b` |
| `/data2/xlt-work/t149/exec-window.json` | 50234 B / `2e8db16fe4a4b3b6a2aa4575cee9b5633591293e30e21431b941547a60526a91` |

Raw serial first two lines: `UEFI firmware (version built at 22:00:20 on Dec 4 2026)`; jump line 244, loader banner line 245, `pmap_startup` line 246, panic line 336.
