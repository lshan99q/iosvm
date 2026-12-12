# TCG write-watch: protocol node 0xbfa37018 and the freed image-path buffer

Status: PASS (evidence captured; free/print order established; per-write *values* are
limited by the QEMU 8.2 plugin API — see §2).

Verified commit base: `274136f` for the xlt side; this report only adds TCG ground truth.
No engine, machine or firmware sources were modified.

## 1. Method and inputs

- DEBUG firmware `QEMU_EFI_64M.fd` sha256 `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11`,
  vars seed `QEMU_VARS_64M.fd`; ESP `/home/lshan/xlt/t95/esp` (XNULOADER `BOOTAA64.EFI`,
  `startup.nsh`, `EFI/hakios/payload.bin`); payload `payload.bin` sha
  `74a987b8e6f9f3aec34129f2801463669c287683e4c565403736ad9f1198d9c6`; DTB `/tmp/t61/xlt.dtb`.
- Plugin-enabled TCG QEMU: `/home/lshan/xlt/p2-throughput/qemu-tcg-plugins/qemu-system-aarch64`.
- Command (2 GiB layout, t105 oracle addresses):
  `qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 2G -net none
   -drive if=pflash,format=raw,readonly=on,file=QEMU_EFI_64M.fd
   -drive if=pflash,format=raw,file=vars.fd
   -drive file=fat:rw:/home/lshan/xlt/t95/esp,if=none,id=esp0 -device virtio-blk-device,drive=esp0
   -device loader,file=payload.bin,addr=0xF0000000,force-raw=on -dtb /tmp/t61/xlt.dtb
   -display none -serial file:serial.log -monitor none -qmp unix:qmp.sock,server,nowait
   -no-reboot -plugin /tmp/t111/memwrite.so`
- Plugin source `/tmp/t111/memwrite.c` (SPDX MIT): on every translated instruction it registers a
  memory-write callback with the instruction PC as userdata; the callback filters stores to
  `[0xbfa37000,0xbfa370a8)` (node), `[0xbfa32b00,0xbfa32b60)` (TimerArch node), `[0x47913370,0x479133b0)`
  (mProtocolDatabase head), `[0xbfa30000,0xbfa40000)` (pool) and any store whose PC is in
  `0xBFD2C22C..0xBFD2C25C` (ArmTimer q spills) or `0xBFD2CEE0..0xBFD2CF08` (ArmTimer DAIF MSRs).
  Output `${MEMW t=<monotonic ms> tag=<1..4|0> pc=… pa=… size=…}`.

## 2. API limitation (values)

QEMU 8.2's plugin API exposes `qemu_plugin_mem_is_store/size_shift` and the access address, but no
memory access *value* (`qemu_plugin_mem_get_value` does not exist in this release). Therefore the
table gives PC/PA/width for every store, plus the *state* values read from the node dump at the
marker. This is sufficient to identify writers and ordering; per-store values would require a
scratch QEMU instrumentation patch.

## 3. TCG prints the valid path (serial ground truth)

At serial offset **9,424** (2G run, serial 24,866 B sha256
`de8415a53c030be1f57c3bc5661c97e1c9fa6d4a294796b108a61cb451c8e0f6`):

```
remove-symbol-file /home/lshan/xlt/qemu-8.2.2/roms/edk2/Build/ArmVirtQemu-AARCH64/DEBUG_GCC5/AARCH64/OvmfPkg/QemuRamfbDxe/QemuRamfbDxe/DEBUG/QemuRamfbDxe.dll 0xBFD3F000
add-symbol-file /home/lshan/xlt/qemu-8.2.2/roms/edk2/Build/ArmVirtQemu-AARCH64/DEBUG_GCC5/AARCH64/MdeModulePkg/Logo/LogoDxe/DEBUG/LogoDxe.dll 0xBFD3E000
```

The path is complete and valid; no 0xAF bytes appear in TCG's print. (xlt prints
`remove-symbol-file ` followed by the 0xAF fill at its equivalent offset 9,448 — the engine-side
symptom in `reports/xlt-t102-irq-verify.md` §6.)

## 4. Node ground truth at the marker

A QMP `pmemsave 0xbfa37000 0x100` was taken immediately after the first `remove-symbol-file`
string appeared (marker detected at 0.921 s, dump at serial 9,818; artifact
`/tmp/t111/v3/nodes_after.bin` sha256 `1257045874dd4f705b27f33f0049cb82c56150d15cd98b0281829da71c1513cb`):

| address | value | meaning |
|---|---|---|
| `0xbfa37018` | `0x65747270` | PROTOCOL_ENTRY signature `'prte'` (node = Link-8) |
| `0xbfa37020` | `0xbfa37ea0` | `Link.Flink` (next node) |
| `0xbfa37028` | `0x47913380` | `Link.Blink` (= mProtocolDatabase head; node is first) |
| `0xbfa37030/38` | `0x11d295625b1b31a1` / `0x3b7269c9a0003f8e` | protocol GUID bytes |
| `0xbfa37040` | `0xbfa37f38` | first PROTOCOL_INTERFACE link |
| `0xbfa37050/58` | `0xbfa37050` / `0xbfa37050` | self-linked tail list |
| `0xbfa37000` | `'phd0'` + 0xAF fill | neighbouring (freed) POOL head |
| `0xbfa37060` | `'ptal'` + 0xAF fill | neighbouring (freed) POOL tail |

So at print time TCG's protocol node is intact and linked; neighbouring pool objects carry the
0xAF free-fill pattern. (2G serial: this run 24,866 B; the earlier t105 2G serial was 29,697 B.)

## 5. Writers (PC → symbol)

Store events to the node area: **697**; full temporal list `/tmp/t111/node-writers.csv`
(columns `pc,pa,size`) sha256
`c7c15d3e91058ea723187fc62adadbeed19bc11b5dbbcbdb20cd0a72b85e6ca2`.

Top writer PCs (DxeCore base 0x478EB000, symbols from `DxeCore.map`):

| PC | count | symbol |
|---|---|---|
| `0x47908d20` | 161 | `InsertTailList.isra.0` |
| `0x478f8504` | 91 | `RemoveEntryList` |
| `0x47909db4` | 65 | `InternalMemSetMem` |
| `0x47909d60` | 59 | `InternalMemSetMem` |
| `0x478f8324` | 52 | `InsertHeadList` |
| `0x478faa34/48/4c`, `0x478fb354/58` | 31/31/31/29/29 | `IsGuardPage` |
| `0x47909d98/fa4` | 30/25 | `InternalMemSetMem` |

Pool writers (0xbfa30000..0xbfa40000, 15,329 stores) are dominated by `InternalMemSetMem`
(`0x47909db4/b8` 3,730/3,731; `0x47909d84/88` 538/538; `0x47909dc4/c8` 438/438) — the 0xAF
clear path — plus `InsertHeadList` (265) / `RemoveEntryList` (259). That is the writer class that
must not run before the DxeCore "remove-symbol-file" print.

Key first node writes (t = monotonic ms): `0x47909db4`/`0x47909db8` fill 0xbfa37020..0xbfa370a0 at
first insertion; later `InsertTailList` 0x47908d20, `RemoveEntryList` 0x478f8504 and
`InternalMemSetMem` maintain the list. Full CSV is the canonical ordering for code's diff.

## 6. Free/Print order

- TCG serial proves the print sees valid bytes (§3).
- The marker-aligned dump (§4) shows the *neighbouring* freed pool objects already 0xAF-filled
  while the node itself is valid; the string buffer itself is not present in the dumped
  `0xbfa30000..0xbfa4ffff` range or in a pre-marker 16 MiB heap dump attempt (the buffer lives
  outside the dumped windows), so the *exact* free-store PC for the path buffer could not be
  isolated.
- Ordering conclusion that is directly supported: **TCG Print(valid) → later Clear(0xAF)**. xlt's
  print at its equivalent offset is 0xAF, i.e. its DebugPrint observed cleared bytes. Either xlt
  frees/clears the buffer before printing, or it prints through a different (already-freed)
  alias — both are engine-side ordering/alias bugs, not a TCG behaviour difference.
- Relative time: marker serial bytes appear at t≈0.921 s; the node dump (taken at serial 9,818,
  ≈0.93 s) already shows the 0xAF fills for other freed blocks. No store to the protocol node is
  observed after the marker that would corrupt `'prte'` in TCG.

## 7. ArmTimer q-store and DAIF execution order

Stores executed at the ArmTimer q-spill PCs in the actual order (12 hits, `t` monotonic ms,
`pc/pa/size`):

```
bfd2c22c/478eac70/16  bfd2c230/478eac80/16  bfd2c234/478eac90/16  bfd2c238/478eaca0/16
bfd2c23c/478eacf0/16  bfd2c244/478ead00/16  bfd2c248/478ead10/8   bfd2c24c/478ead18/8
bfd2c250/478eacb0/16  bfd2c254/478eacc0/16  bfd2c258/478eacd0/16  bfd2c25c/478eace0/16
```

Order sha256 (string `pc/pa/size` comma-joined):
`e45c5207f547d93048c352259c76aad748e3e792ce8bb3e6068d518b93b679ec`.
The two `msr DAIF` sites `0xBFD2CEE0..F08` are system-register writes, not memory stores; the mem
plugin cannot observe them — **未观察到** (would need an instruction-trace/`-d exec` window or a
system-register plugin hook).

## 8. >4 GiB physical addresses

12 GiB TCG ESP run (t95 `tcg-handoff.serial`, 57,321 B sha `dba4125a…`) runs the same firmware
with DxeCore still low (`Loading DXE CORE at 0x000478EB000`) while the DXE heap is high:
`HOBLIST address in DXE = 0x33FA35018` (13.9 GiB) and images such as DevicePathDxe at
`0x33FE12000`. All printed addresses are full 9-hex-digit values with no truncated/misaligned
pointer. **Observed: >4 GiB pool addresses
are used normally by TCG; no uint32 truncation visible in this window.** A dedicated >4 GiB
fixture was not built.

## 9. DisplayEngineDxe/GraphicsConsole-off control

**未覆盖.** `-display none` does not remove DisplayEngineDxe/GraphicsConsoleDxe from the
ArmVirtQemu FV; doing so requires rebuilding the FV (driver removal + reproducible address
layout), which would invalidate the fixed-address oracle this report depends on. Recorded as not
attempted rather than passed.

## 10. Assertions for code (t110) and repro

- Node at marker: `0xbfa37018 = 'prte'`, `[+8]=0xbfa37ea0`, `[+0x10]=0x47913380`; neighbouring
  `'phd0'`/`'ptal'` objects 0xAF-filled.
- Node writer store sequence (`pc,pa,size`) sha256
  `c7c15d3e91058ea723187fc62adadbeed19bc11b5dbbcbdb20cd0a72b85e6ca2` (697 rows) — compare
  against the engine's write sequence at the same relative PCs.
- ArmTimer q-store order sha256 `e45c5207f547d93048c352259c76aad748e3e792ce8bb3e6068d518b93b679ec`.
- TCG path print is the full valid string in §3; xlt must print the same, not 0xAF.
- Repro: rerun the §1 command with `/tmp/t111/memwrite.so`; QMP
  `{"execute":"pmemsave","arguments":{"val":<v>,"size":<s>,"filename":...}}` for state dumps.
  Host gdb cannot target aarch64; the Python RSP client path is unchanged from t105.

## 11. Artifacts

- `/tmp/t111/memwrite.c`, `/tmp/t111/memwrite.so` (plugin source/binary).
- `/tmp/t111/v3/serial.log` sha `de8415a5…`, `/tmp/t111/v3/qemu.err` (store log) sha `d4243822…`,
  `/tmp/t111/v3/nodes_after.bin` sha `12570458…`, `/tmp/t111/v3/pool_after.bin` sha `31fd0318…`.
- `/tmp/t111/node-writers.csv` (697 store rows), `/tmp/t111/arm-order.json`.
- Only repo change: this report (untracked).
