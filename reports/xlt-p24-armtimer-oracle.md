# P2.4 ArmTimerDxe load/start window — TCG oracle

- Date: 2026-12-05
- Task: t105 (attempt f48c93ea-beae-4ef8-a666-554f6b21e10f)
- Repo: HEAD 447b6f9 (not modified; this report is the only added file)
- Engine under test (by code): xlt build 10,672,248 B @05:46
- Question: after ArmTimerDxe.efi loads, `-M xlt` hits `ASSERT [DxeCore] Hand/Handle.c(112): CR has Bad Signature` at 10,406 B, with no IRQ before the assert. Characterise the same window on TCG.

## 1. Assert site

`Hand/Handle.c:112` is the `CR (Link, PROTOCOL_ENTRY, AllEntries, PROTOCOL_ENTRY_SIGNATURE)` check inside `CoreFindProtocolEntry()` while it walks `mProtocolDatabase`:

```c
for (Link = mProtocolDatabase.ForwardLink; Link != &mProtocolDatabase; Link = Link->ForwardLink) {
  Item = CR (Link, PROTOCOL_ENTRY, AllEntries, PROTOCOL_ENTRY_SIGNATURE);
  ...
}
```

`PROTOCOL_ENTRY` layout (AArch64, 64-bit): `Signature` at +0 (`'prte'` = 0x65747270), `AllEntries` at +0x08 (so `CR` computes node = Link-8), `ProtocolID` at +0x18, `Protocols` at +0x28, `Notify` at +0x38.

`CR has Bad Signature` therefore means: the link currently in the `mProtocolDatabase` list does not point at a `PROTOCOL_ENTRY` whose first word is 0x65747270. Expected vs actual node address, `flink/blink`, and the computed signature are the values to compare.

## 2. Load/start window (TCG, 2 GiB + ESP recipe)

Inputs: `QEMU_EFI_64M.fd` sha256 `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11`, vars seed `QEMU_VARS_64M.fd`, ESP `/home/lshan/xlt/t95/esp`, payload `images/payload.bin`, `-dtb /tmp/t61/xlt.dtb`.

```
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 2G -net none \
  -drive if=pflash,format=raw,readonly=on,file=QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:/home/lshan/xlt/t95/esp,if=none,id=esp0 -device virtio-blk-device,drive=esp0 \
  -device loader,file=payload.bin,addr=0xF0000000,force-raw=on -dtb /tmp/t61/xlt.dtb \
  -display none -serial file:serial.log -monitor none -no-reboot
```

Deterministic addresses and serial anchors (2 GiB run, serial 29,697 B):

| Marker | Value |
| --- | --- |
| `Loading DXE CORE at` | `0x000478EB000` (entry `0x478F38F8`) |
| `ArmTimerDxe.efi` text/symbol base | `0xBFD2B000` (`add-symbol-file ... 0xBFD2B000`) |
| `Loading driver at ... ArmTimerDxe.efi` | image base `0xBFD2A000`, entry `0xBFD2C5B4` |
| `BdsDxe:` banner / `UEFI Misc Device` | serial lines 213/216 |

Relative points usable for xlt comparison (DxeCore base 0x478EB000):

- `CoreLoadImageCommon` = 0x47904E84 (RVA 0x19E84)
- `CoreStartImage` = 0x478F5B84 (RVA 0xAB84)
- `CoreFindProtocolEntry` = 0x478ECDD0 (RVA 0x1DD0)
- `CoreInstallProtocolInterface` = 0x478F269C (RVA 0x769C)
- `mProtocolDatabase` = 0x47913380 (RVA 0x28380)

Observed call flow around the driver: `CoreLoadImageCommon` (image load/relocate) → `CoreStartImage` → ArmTimer entry `0xBFD2C5B4`; `CoreInstallProtocolInterface` calls appear before StartImage; the protocol list is stable and valid at the Bds phase. TCG takes no exception in this window.

## 3. TCG protocol/handle state at the Bds phase (ground truth)

RAM dump at 20 s (`/tmp/t105/ram-dxecore.bin` base 0x47800000; `/tmp/t105/ram-heap.bin` base 0xBF000000):

- `mProtocolDatabase` @ `0x47913380`: `Flink = 0xbfa37020`, `Blink = 0xbf2578a0`.
- Walk from Flink (node = link-8): ≥30 nodes, **every node signature = 0x65747270 (`prte`)**. Sample nodes/GUIDs:
  - `0xbfa37018` guid a1311b5b-6295-d211-8e3f-00a0c969723b
  - `0xbfa37e98` guid 5361f496-a797-9347-acc1-fa19bf78ea97
  - `0xbfa32f18` guid b1ccba26-426f-d411-bce7-0080c73c8881
  - `0xbfa32b18` guid b2ccba26-426f-d411-bce7-0080c73c8881 (TimerArch)
  - `0xbfa37618` guid fe7c11d8-a694-d411-9a3a-0090273fc14d
  - `0xbfa32a98` guid f63f5e66-46cc-11d4-9a38-0090273fc14d
- TimerArch `PROTOCOL_ENTRY` @ `0xbfa32b18`: signature `0x65747270`, `Protocols.f/B = 0xbfa32b40` (one entry).
- Its `PROTOCOL_INTERFACE` @ `0xbf309818`: signature `0x63666970` (`pifc`), `Handle = 0xbf309898`, `Interface = 0xbfdf6038`.
- That `IHANDLE` @ `0xbf309898`: signature `0x6c646e68` (`hndl`), `AllHandles.f/B = 0xbf3096a0`, `Protocols.f/B = 0xbf309820`, `LocateRequest = 0x291`, `Key = 0x17`.

Expected xlt values at the same logical point: the list node for the driver's protocol entry must have first word `0x65747270`, `Link` must equal node+8, and walk must terminate at `&mProtocolDatabase`; the driver handle must have `0x6c646e68` at +0.

## 4. ArmTimerDxe PE structure (image at 0xBFD2A000)

- PE32+ (`0x20b`), machine `0xaa64`, image base `0xbfd2a000`, entry RVA `0x25b4` (`0xBFD2C5B4`).
- Sections: `.text` RVA/VA 0x1000, vsize/rsize 0x3000; `.data` 0x4000/0x1000; `.reloc` 0x5000/0x1000.
- `.reloc`: 2044 entries (first block page 0x4000, size 0x1000). Entry patterns start `0xa058,0xa060,0xa068,0xa070` (AArch64 page-base/add-lo12 style relocations; DxeCore applies them during load).
- Special-instruction scan of `.text` (0xBFD2B000..0xBFD2E000):
  - No `dc/ic/at`, no `smc/hvc`, no `ldxr/stxr/ldaxr/stlxr`, no self-modifying sequences.
  - SIMD `q` register traffic *is* present in the image (`stp q0,q1`, `str qN` around 0xbfd2c22c..0xbfd2c25c, part of the driver's DEBUG print/format path).
  - `mrs/msr daif` at 0xbfd2cee0..0xbfd2cf08 (timer enable/disable critical section).
- Conclusion: the image itself uses ordinary integer code plus `q` stores and DAIF masking; there is no cache-maintenance/atomic/self-modifying requirement beyond SIMD q stores.

## 5. Loader-chain regression fixture

Built from the same instruction classes the image loader uses: 4 KiB memcpy, 8 R_AARCH64_RELATIVE-style adds, insert/remove of `prte` list nodes with CR signature checks, unaligned u32/u64 accesses.

- Source: `/home/lshan/xlt/t105/fixture/{start.S,main.c,link.ld,build.sh}`
- ELF: `image-load-chain.elf`, sha256 `3e6079a3665b36346679e392a4b7ca7a9530a0e489d46c40be447ea431035b11`
- TCG (`-M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 256M -net none -kernel ...`) and xlt (`xlt run ...`) both rc0 and byte-identical:
  ```
  ilc-start
  memcpy=af65244002c49800
  reloc=b4400f4de551d960
  list=000000000000000e
  unaligned=0000000000000001
  image-load-chain-ok
  ```
  (`list=0xe` = order1|order2|cr_ok bits.)

## 6. xlt-vs-TCG assertions

1. At the same relative point (after `CoreStartImage` of ArmTimer returns), `mProtocolDatabase` head must be non-empty and every walked node must have `[node] == 0x65747270`; node `Link` == node+8; walk terminates at head.
2. The TimerArch `PROTOCOL_ENTRY` must be present with GUID bytes `b2ccba26 426f d411 bce7 0080c73c8881`; its `Protocols` list must point to a `pifc` interface whose `Handle` has `'hndl'` at +0.
3. Before the assert, no IRQ is expected: PSTATE.D=1/I=0 etc.; the corruption must be from image load/relocate/start writes, not interrupt delivery (matches XLT_TIMER/EXCLOG empty).
4. The `image-load-chain.elf` fixture must produce the exact stdout above on both engines (it does at HEAD 447b6f9 + current xlt build) — use it as a fast loader-semantics regression.

## 7. Limitations / next reference step

- The intended per-store write list (store PC + target PA + value for the handle/protocol fields) was **not** captured: the gdbstub RSP client could stop at load/start entry points but repeated watchpoint/step handling did not produce a reliable write stream in the time available, and the QMP path cannot set data watchpoints. The list/handle state dump above gives the expected end state; a follow-up can add a QEMU TCG plugin mem-write callback filtered to `mProtocolDatabase`/IHANDLE addresses if a writer-PC table is still needed.
- Addresses are stable for the 2G+ESP recipe; the 12G recipe shifts DxeCore/driver bases (e.g. ArmTimer 0x33FD2A000), so compare by relative PC (module base + RVA) or re-run this recipe.

## 8. Artifacts

- `/tmp/t105/tcg2g.log` (29,697 B serial), `/tmp/t105/ram-dxecore.bin`, `/tmp/t105/ram-heap.bin`, `/tmp/t105/ram-dxe-img.bin`, scripts `ramdump.py`, `trace2.py`/`trace3.py`, `fixture/`, `ilc-*.out`.
