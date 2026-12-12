# xlt P2.4 DMA writer listener and corruption status (t130)

Status: **corruption not reproducible at HEAD 3298307**; DMA listener prototype is **not boot-safe** and was not used for the final parity run. The listener gap remains instrumentation-only and is documented below.

Baseline: commit `32983079f39eaaddd10a9bf52ec409d5b4c14b51` (EL1t SP-bank/JIT/IRQ-boundary fix). Tests 5/5; P1/P2 259/19/419/316/26; distro 78 B.

## Baseline DEBUG M0 2G (QEMU without RAM watch)

`qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 2G`,
pflash pair (`edk2-minimal/QEMU_EFI_64M.fd` + fresh `QEMU_VARS_64M.fd`), no ESP, 520 s timeout.

| run | serial bytes | sha256 | last line |
|---|---:|---|---|
| 1 | 23,649 | `0303faa7d12ac40f991ce73585952a83ed2c6adb3bb6ea32fdbac0cea98d28c9` | `ASSERT [BdsDxe] BmBoot.c(2581): EfiBootManagerFindLoadOption ... == -1` |
| 2 | 24,974 | `bf13dfcfb209b5e84dcb51bbd342d4ae225a0cfbc917cb6664c78ed3aea0ef6d` | `Shell>` |

Independent t129 verification reproduced the 24,974 B `bf13dfcf…` `Shell>` result twice; it also reports 77 `Loading driver` lines and zero ASSERT/STACK FAULT/Synchronous Exception, with 0xBFD2CEF4 count 0 and P2EXC/P2FAULT 0.

The t125 failures (10,238 B `LinkedList.c(594)` and 10,165 B `STACK FAULT 0x4796979C`) do not reproduce. In four M0 2G attempts after the EL1t/JIT SP fix, no pool/handle metadata assert appeared; the only Bds failure is the separate `BmBoot.c(2581)` load-option assert. Conclusion: **with 3298307 as baseline the pool/handle corruption is no longer reproducible**; the remaining frozen Bds assert is separate.

## M2 (timer-off) and IRQ-check controls

A timer-off M2 minimal image run reached 9,823 B, stopping at `Loading driver ... ArmTimerDxe.efi` under the 520 s timeout. No pool/handle assert occurred; with timer delivery disabled the firmware cannot complete its normal wait path.

The t126 `XLT_IRQ_CHECK`/checked-store tooling was reverted before 3298307. No supported `XLT_IRQ_CHECK` mode exists at this HEAD; a M0 `XLT_IRQ_CHECK=1` control is therefore not meaningful. The closest replacement is the RAM listener below, which covers DMA/host writes but not P2/JIT stores.

## RAM MemoryRegionOps listener prototype

Patch: `/home/lshan/xlt/t130-ram-watch.patch` (113 lines against the patched `hw/arm/xltm.c`; not committed).

- `XLT_RAM_WATCH=1` wraps a window of guest RAM in an IO `MemoryRegionOps` region with read/write callbacks.
- `XLT_RAM_WATCH_LOG=<file>` writes `XRAMW addr/size/old/new/val/ra/ra1` lines when the qword around the write contains a pool signature (`pool`, `ptal`, `prte`, `hndl`, `phd0`, `phd1`, `plst`).
- Window is `0xBF000000..0xC0000000` (16 MiB), the DxeCore pool/handle region seen in t115/t126. `ram_watch_base = 0x7F000000` relative to RAM base `0x40000000`.
- The full-RAM wrapper variant (2 GiB IO region) gives serial 0 bytes and no guest progress; it was abandoned.
- 16 MiB window wrapper: firmware progresses to `Loading DXE CORE at 0x4795E000` (1,860 B) and then stalls, versus 24,974 B `Shell>` without the watch. This listener changes behavior and is **not boot-safe** for the full-path acceptance test.
- No `XRAMW` lines appeared in the early boot; P2/JIT guest stores write `ram_ptr` directly and bypass the QEMU ops, and the QEMU `loader`/ROM path also bypasses the ops for its writes. Thus the prototype does **not** provide full DMA/guest coverage.

Conclusion: the DMA/listener gap is **not closed** by this prototype. Implementing it safely needs either (a) a QEMU RAM `MemoryRegionOps` that preserves the RAM fast path and ROM/loader semantics, or (b) engine-side signature/epoch checks after every IRQ and every P2/JIT/MMIO store. Because the corruption no longer reproduces at 3298307, this is now optional instrumentation rather than a blocker for P2.4.

## Recommendation

Close t126 as overtaken by 3298307: the corruption it targeted is not reproducible after the EL1t/JIT/IRQ-boundary fix. Keep the RAM-watch patch outside the repo as a starting point for a future DMA-aware instrumentation task; do not land it without a boot-safe RAM fast-path design.
