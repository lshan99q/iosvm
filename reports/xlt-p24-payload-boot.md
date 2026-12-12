# P2.4 payload boot on `-M xlt` (t132)

## Construction

- Engine HEAD: `32983079f39eaaddd10a9bf52ec409d5b4c14b51`.
- QEMU rebuilt from pristine `qemu-8.2.2` + committed patches under
  `/data2/xlt-work/t132`:
  - `0001` 5,289 B `8494ec14dc6f410dee3fdb36878bcebeb39ca0be17e8319ac66c7cfdc6811ab8`
  - `0002` 22,747 B `82f760b54a6fe08ddcd399650e33e263317c19ab2d68dd001e49dc14c01f95c1`
  - `qemu-system-aarch64` `/data2/xlt-work/t132/qemu-8.2.2-xlt-build/qemu-system-aarch64`.
- Firmware: DEBUG `QEMU_EFI_64M.fd` + fresh copy of `QEMU_VARS_64M.fd`.
- ESP: `/home/lshan/xlt/p2-fixtures/boot/esp` as virtio-mmio block.
- Loader: `/home/lshan/xlt/p2-fixtures/boot/images/payload.bin` (19,969,368 B) at
  `0xF0000000`, `force-raw=on`.
- One guest vCPU, `-smp 1`, 900 s. `xlt/qemu/p2/boot.sh` serial-stall stop is
  disabled for `-M xlt` because release firmware is silent for minutes; this
  script edit is uncommitted.

Commands (the 2G/7G runs differ only in `--mem` and `--out`):

```sh
P25_QEMU_XLT=/data2/xlt-work/t132/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
  bash xlt/qemu/p2/boot.sh --machine xlt --mem 7G --smp 1 --timeout 900 \
  --out /data3/xlt-logs/t132/dbg7g --vars-fresh \
  --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  --vars /home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd
```

## 7G DEBUG result

- Serial: 26,628 bytes, sha256
  `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`.
- 82 `Loading driver` lines.
- `[Bds]Booting UEFI Misc Device` at byte 24,947.
- `== XNULOADER v3 ==` at byte 25,318.
- XNULOADER loads the kernel, prints boot args, then stops:

```
kernel loaded at pa f7004000..f82f8000
device tree 18fa04000 len 39d8, boot_args 18fa14000, top 18fa18000
cmdline: debug=0x8 serial=3 rd=md0 hakios_kver=2.1.13-hakios-darwin22.5-g65fcd7e7-dirty loader_return_after=1440 epoch=1795883523 virtio_input=1 cpus=4 fb_beat=0
jumping to f745d4a8
```

- Last line `jumping to f745d4a8`; no Darwin/XNU output, no panic, no host
  exception. The run was stopped by the 900 s timeout (serial static).
- First stop: guest PC after the loader handoff (`0xF745D4A8`); boot-chain
  firmware/ESP/XNULOADER all work, but the kernel entry does not produce serial
  progress.

TCG t133 authoritative prefix is 26,656 bytes to the Darwin line, sha256
`6723e21de7726f9312fd1d76d4bf9c5bcf5b70fa3b925e9737ca05b21a25afb4`. The xlt
7G run necessarily differs in RAM/guest addresses and stops before Darwin, so
the prefix hash does **not** match.

## 2G DEBUG result

- Serial: 29,697 bytes, sha256
  `dc328c6e1c767c43b840cfedc93234d402458733b641ae3859e904d9779eede2`.
- 82 `Loading driver` lines; `[Bds]Booting` at byte 24,866.
- Stops before XNULOADER with `Synchronous Exception at 0xA10021A8`, then
  `ASSERT [ArmCpuDxe] DefaultExceptionHandler.c(343)`.
- The 2G configuration cannot serve the loader/kernel placement used by the
  payload; 7G is the minimum working diagnostic RAM size here.

## Gates

- `make -C xlt test`: 5/5 binaries PASS.
- `xlt/qemu/p2/run.sh --engine xlt`: PASS 259/19/419/316/26 bytes.
- `xlt/qemu/p1/run.sh` (QEMU override): PASS.
- No commit; only `xlt/qemu/p2/boot.sh` stall-guard edit and this report are
  uncommitted.

## Conclusion

The remaining blocker is **after XNULOADER**, at the kernel jump
`0xF745D4A8`; it is not ESP, virtio-mmio, pflash, DTB or loader coverage.
2G fails earlier due payload placement. Next step is to instrument the PC after
the loader's final branch (P2/JIT and kernel translation) rather than continue
device work.
