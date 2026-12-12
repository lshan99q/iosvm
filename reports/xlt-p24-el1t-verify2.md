# xlt P2.4 — verification round 2: EL1t SP-bank fix (`3298307`)

- **Task:** t129 (independent verification of `32983079f39eaaddd10a9bf52ec409d5b4c14b51`)
- **Commit:** `fix(xlt): preserve EL1t SP bank across JIT regions`, 6 files +55/−4
  (`xlt/src/{jit.cpp,libxlt.cpp,lift.cpp,lift.h,p2.cpp,p2.h}`)
- **Snapshot:** `git archive 3298307 | tar -x -C /data2/xlt-work/t129/verify` (615 files)
- **Scratch:** `/data2/xlt-work/t129/`; logs `/data3/xlt-logs/t129/`
- **Verdict: PASS** — the guest-visible EL1t bank now matches TCG in every channel,
  and the DEBUG M0 boot no longer stops at the t119/t125 corruption asserts; it
  reaches the UEFI shell prompt (`Shell> `) at 24,974 B.

## 1. Build (clean tree)

xlt (from the snapshot):

```
make -C xlt -j16          rc 0   xlt/build/xlt 10,691,664 B
sha256 xlt/build/xlt      aab65cc147a9aade3f8baa48861fde3ecdd56e68e57c65efb24b13b0224ccc21
warnings                  159 total, all from /usr/lib/llvm-18 headers; 0 non-LLVM
```

QEMU (pristine 8.2.2 + in-tree patches, disposable source copy):

```
QEMU_WORK_DIR=/data2/xlt-work/t129/qemu bash xlt/qemu/build-xlt.sh   rc 0
build: [1971/1971] Linking target qemu-system-aarch64
binary: 112,298,424 B  sha256 472d0665c956e9921e1195d7c56472b1effb3e71721440094758edbf1d033714
--version: QEMU emulator version 8.2.2
-M help:  xlt   xlt AArch64-to-x86-64 translator (P2.4)
-accel help: xlt, tcg
```

Patch hashes: `0001-accel-add-xlt-accelerator.patch`
`8494ec14dc6f410dee3fdb36878bcebeb39ca0be17e8319ac66c7cfdc6811ab8`,
`0002-hw-arm-add-xlt-machine.patch`
`82f760b54a6fe08ddcd399650e33e263317c19ab2d68dd001e49dc14c01f95c1`.
The `tests/tcg/tests/tcg/config-host.mak` line in the build log is a benign
upstream configure warning; configure and ninja completed with rc 0.

## 2. In-tree tests

```
make -C xlt test   rc 0
  decode_test: 654 checks passed
  exclusive_test: 36 checks passed
  p2_idregs_test: 66 checks passed
  p2_irq_test: 79 checks passed
  vector_engine_test: q load/store smoke passed
  xlt tests: pass (5 test binary(ies))
```

## 3. P1/P2 parity (TCG reference = pristine 8.2.2 build)

```
XLT_TCG_QEMU=/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
XLT_XLT_QEMU=/data2/xlt-work/t129/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
bash xlt/qemu/p2/run.sh
  ok: p2-mmu       259 bytes
  ok: p2-semihost   19 bytes
  ok: p2-exc       419 bytes
  ok: p2-irq       316 bytes
  ok: p2-exc-off    26 bytes
  run.sh: PASS

QEMU=/data2/xlt-work/t129/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
bash xlt/qemu/p1/run.sh
  ok: fixture1/fixture2/qemu-smoke: TCG/xlt identical twice
  ok: no-kernel / unknown-accel / machine-needs-accel / accel-needs-machine (rc=1)
  run.sh: PASS
```

Logs: `/data3/xlt-logs/t129/p2-parity.log`, `p1-parity.log`.

## 4. EL1t SP-bank reproducer

The fixture is the same scratch one used for t125 (t124/t128 ship no standalone
ELF; the in-tree regression is `p2_irq_test`): vector table with the EL1t IRQ
slot at +0x80 and the EL1h slot at +0x280, handler entered on SP_EL1, main sets
`SP_EL0=0x400ff000`, `msr spsel,#0`, one timer IRQ, then prints
`sp_after_switch`/`sp_after`/`sp_ok`/`mode_ok`/`rec0` and `el1t-ok`/`el1t-fail`.

Sources `/data2/xlt-work/t129/el1t/`; rebuilt ELF `el1t.elf` 75,640 B
sha256 `c4c2f737148ece70b37946f97a77264a8f15b29af8307ca3698ef833b1ddfd11`
(byte-identical to the t125 build).

| channel | runs | stdout sha256 | result |
|---|---|---|---|
| TCG pristine (`-M virt,gic-version=3 -accel tcg`) | 3/3 | `233c4977ea5510160487ac37eb7f14f82e04cfcbf0b7be79cf54316907992df5` | `sp_after=0x400ff000`, `sp_ok=1`, `mode_ok=1`, `el1t-ok` |
| `xlt run el1t.elf` (XLT_OPT=0,1,2,3) | 4/4 | `233c4977…` | identical to TCG |
| `qemu -M xlt -accel xlt -kernel el1t.elf` | 3/3 | `233c4977…` | identical to TCG |

The previous failure mode (xlt `sp_after=0x40092270`, `sp_ok=0`, `el1t-fail`,
sha `aea12162…`) is gone; the EL1t SP bank survives the JIT regions and the IRQ
round trip at every optimization level.

## 5. Distro AAVMF baseline (60 s)

```
timeout 60 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=efi.fd \
  -drive if=pflash,format=raw,file=vars.fd -net none \
  -drive file=fat:rw:/home/lshan/xlt/t98/distro/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 -display none -serial file:serial.log \
  -monitor none -no-reboot
rc=124  serial 78 B  sha256 b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954
```

Unchanged from the accepted baseline (AAVMF banner only).

## 6. DEBUG M0 boot, 2G, two scans

Command per run (fresh vars copy; DEBUG ArmVirtQemu firmware
`/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd`, sha256 `39143b63…`; 2G):

```
XLT_P2_EXC=1 XLT_P2_FAULT=1 timeout 600 qemu-system-aarch64 -M xlt -accel xlt \
  -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=vars.fd -net none \
  -nographic -monitor none -serial file:serial.log
```

| run | serial bytes | sha256 | last line | asserts / sync |
|---|---|---|---|---|
| A | **24,974** | `bf13dfcfb209b5e84dcb51bbd342d4ae225a0cfbc917cb6664c78ed3aea0ef6d` | `Shell> ` (after `UEFI Interactive Shell`, startup.nsh countdown) | 0 |
| B | **24,974** | `bf13dfcfb209b5e84dcb51bbd342d4ae225a0cfbc917cb6664c78ed3aea0ef6d` | `Shell> ` (same as A) | 0 |

The two scans are **byte-identical** (24,974 B, same sha256), so this
milestone is deterministic. Both runs: rc=124 (bounded run), `Loading driver`
× 77, `BdsDxe:` boot messages, `UEFI Interactive Shell`, startup.nsh
countdown, ends at the `Shell> ` prompt; **no** `ASSERT`, **no**
`STACK FAULT`, **no** `Synchronous Exception`, and **no** `0xBFD2CEF4`
anywhere.

Answers to the acceptance questions:

- The t119 **14,291 B stop no longer occurs**; the boot now continues to the
  UEFI shell (`Shell> `) at 24,974 B.
- `0xBFD2CEF4` **does not appear** in either scan (grep count 0).
- The t125 corruption sites (`LinkedList.c(594)` at 10,238 B, `STACK FAULT
  0x4796979C` at 10,165 B) **do not reproduce** in these scans.
- Diagnostics: `P2EXC` = 0 and `P2FAULT` = 0 lines on stderr for both runs (no
  synchronous exception or fault was taken during the boot). `XLT_IRQ_CHECK`
  does not exist in commit `3298307` (only `XLT_P2_EXC` / `XLT_P2_FAULT`), and
  the engine has no pool/handle signature checker in this snapshot, so a
  first-corruption tuple (IRQ seq/addr/old/new) cannot be produced from it.
  EDK2's own pool/handle asserts are absent in both scans — no pool/handle
  signature mismatch was observed.
- The only remaining caveat is the host-contention stall at the second
  `DxeIpl` load (1,574 B) seen when several xlt QEMUs run concurrently; a
  solo run always progressed past it (both scans did).

## 7. Artifacts

| artifact | sha256 |
|---|---|
| `xlt/build/xlt` | `aab65cc147a9aade3f8baa48861fde3ecdd56e68e57c65efb24b13b0224ccc21` |
| QEMU xlt build | `472d0665c956e9921e1195d7c56472b1effb3e71721440094758edbf1d033714` |
| `el1t.elf` | `c4c2f737148ece70b37946f97a77264a8f15b29af8307ca3698ef833b1ddfd11` |
| TCG oracle stdout ×3 | `233c4977ea5510160487ac37eb7f14f82e04cfcbf0b7be79cf54316907992df5` |
| xlt CLI stdout (opt0..3) | `233c4977…` |
| xlt QEMU stdout ×3 | `233c4977…` |
| distro serial | `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` |
| DEBUG serial A | `bf13dfcfb209b5e84dcb51bbd342d4ae225a0cfbc917cb6664c78ed3aea0ef6d` |
| DEBUG serial B | `bf13dfcfb209b5e84dcb51bbd342d4ae225a0cfbc917cb6664c78ed3aea0ef6d` (identical to A) |

Logs: `/data3/xlt-logs/t129/{xlt-build.log,qemu-build.log,make-test.log,p1-parity.log,p2-parity.log,distro/,debug/}`.
Nothing outside `reports/` was added to the repository.

## 8. Recommendation

Accept `3298307` for the EL1t SP-bank fix: the guest-visible bank now matches
TCG in `xlt run`, `-M xlt` and at all four `XLT_OPT` levels, and the DEBUG boot
progresses to the UEFI shell with no synchronous exception and no pool/handle
assert. The remaining P2.4 work is the BdsDxe-to-XNULOADER gate on the full
distro/ESP recipe, not this bug.
