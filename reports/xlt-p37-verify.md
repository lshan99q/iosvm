<!-- SPDX-License-Identifier: MIT -->
# t275 — independent verification: 2 KiB root-table alignment fix (p37)

**Verdict: PASS.** On a clean `2ea6fa6` snapshot with only
`p37-root-align.patch` (sha256 `7a34c83f…`) applied, the 7G guest reaches
`BSD root: md0` → `hakios: exec pid=1 /sbin/launchd` → the TCG-identical
`errno 8` panic, in 3/3 fresh-RAM runs, with **exactly one** `far=0x4000`
store fault at `__bcopyout+0x1c`. The unpatched 2ea6fa6 engine on the same
recipe reproduces the livelock (`load_init_program` stop, **27,719** `far=0x4000`
faults, rc=124). The patch is the only variable.

## 1. Inputs and patch

- Base: `git archive 2ea6fa6` (branch HEAD `docs(xlt): record the 7G userland
  milestone and SP-bank fix`) → `/data3/xlt-work/t275/verify`; snapshot base
  commit `f820a6a`.
- Patch: `/data2/xlt-work/t272/p37-root-align.patch`, sha256
  `7a34c83f6c6e16ccca979460e84997ba961c5f2c967441adf755dcb3f062acb9`.
  Applies cleanly (`git apply --check` rc=0); result commit `4556087`.
- Files touched (only these two, `+296/−1`):
  - `xlt/src/p2.cpp` (+21/−1): adds `root_table_base(va_bits, first)`
    (xlt/src/p2.cpp:1052) and replaces the 4 KiB TTBR mask in `translate()`
    (xlt/src/p2.cpp:1088). Alignment is `2^(va_bits - 9*(4-first))`, clamped to
    the 48-bit TTBR base after clearing ASID/high bits.
  - `xlt/tests/translate_root_test.cpp` (+276): new 5-case test binary.
- No binaries, no diagnostics, no other files in the patch.

## 2. Build and tests

- `make -C xlt clean && make -C xlt -j4`: **20.17 s**, `xlt/build/xlt`
  15,125,608 B sha256 `aed116d954112780e2802f877d83364a2848b7fa978b0259386897a18f86108a`.
  Warnings: 187, **all from LLVM headers; 0 from `xlt/src/*`** (same as the
  `2ea6fa6` baseline).
- `make -C xlt test`: **`xlt tests: pass (33 test binary(ies))`** (32 before +
  `translate_root_test`).
- `xlt/build/tests/translate_root_test`: **`4026 checks passed`** (rc=0).
  Cases (`xlt/tests/translate_root_test.cpp`): `test_two_kib_root_at_page_offset_0x800`,
  `test_two_kib_root_ignores_decoy_half`, `test_ttbr0_with_asid_high_bits`,
  `test_four_kib_aligned_root_regression`, `test_phys_write_read_roundtrip`
  (1000× `mmu_write`→`mmu_read` against host RAM).

## 3. QEMU and 7G recipe

- QEMU rebuilt from pristine 8.2.2 + repo patches with the patched engine:
  `xlt/qemu/build-xlt.sh` → 1971/1971, **609.72 s**,
  `/data3/xlt-work/t275/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  116,681,504 B sha256 `21e4381a…` (saved as `qemu-p37`). Control binary
  (`qemu-base`, sha256 `36c2a5e8…`) was relinked with the unpatched
  `2ea6fa6` `libxlt.a` (sha256 `ba6017bf…`) in the same build tree; the only
  difference is `p2.cpp`/`translate_root_test.cpp`.
- 7G recipe is exactly t272-final's `run.sh`: `-M xlt -accel xlt -cpu cortex-a76
  -smp 1 -m 7G`, ESP `fat:rw` via `virtio-blk-device` + `startup.nsh`
  (`@echo -off / fs0: / \EFI\BOOT\BOOTAA64.EFI`), pflash `efi64.fd` (ro) + fresh
  `vars-base.fd` copy, payload at `0xF0000000`, `virtio-tablet/keyboard`, `ramfb`,
  `-object memory-backend-file,id=ram,size=7516192768,mem-path=<fresh>.img,share=on`
  + `-machine memory-backend=ram`, `-no-reboot`, `timeout 420`.
  RAM images are **new `truncate -s 7516192768` sparse files per run**
  (`ram-1..4.img`), never reused.
- Script: `/data3/xlt-logs/t275/run.sh <tag> <qemu> <img> [ENV=…]`; logs under
  `/data3/xlt-logs/t275/<tag>/`.

## 4. Patched runs (3/3 PASS)

| run | engine env | rc | wall | serial B | serial sha256 | markers |
|---|---|---|---|---|---|---|
| p37-r1 | `XLT_P2_FAULT=1` | 0 | 116 s | 34,572 | `2d4c73de…` | BSD root md0 → exec launchd.development → exec /sbin/launchd → panic(errno 8) → Stackshot → END OF LOG |
| p37-r2 | clean (`XLTHB=1` only) | 0 | 115 s | 34,378 | `db0f85b4…` | same ladder |
| p37-r3 | `XLT_P2_FAULT=1`, explicit `qemu-p37` | 0 | 115 s | 34,022 | `0de9cf4e…` | same ladder |

- All three print
  `panic(cpu 0 caller 0xfffffff007831858): Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`
  and `** Stackshot Succeeded **`, then `== END OF LOG ==` — **byte-for-byte the
  same ladder as TCG** (reference serial `/data3/xlt-logs/t248/serial-tcg.log`,
  sha256 `15dfc0df…`: identical `hakios: exec` lines and identical panic
  caller/errno). No `Synchronous Exception` in any patched run.
- Fault accounting (r1/r3, `XLT_P2_FAULT=1`): **4 `P2FAULT` lines total, exactly 1
  with `far=0x4000`**: `pc=fffffff007464eb0 fsc=5 el=1 ttbr0=100019055f800`
  (`__bcopyout+0x1c`, the PID1 execve copyout target). The other three are
  unrelated translation faults (one `far=fffffff1b6000000` fsc=7, two JIT
  high-VA `iss=47`). This matches t272's "0x4000 fault 1, not 17k".

## 5. Unpatched control (same recipe, fresh RAM)

| run | engine | rc | wall | serial B | `P2FAULT` | `far=0x4000` | stop |
|---|---|---|---|---|---|---|---|
| base-r1 | `qemu-base` (`2ea6fa6` p2.cpp) | **124 (timeout)** | 420 s | 9,717 (`276d1642…`) | **27,720** | **27,719** | stops at `load_init_program: attempting to load /usr/appleinternal/sbin/launchd.development`; no `hakios: exec`, no panic, no END OF LOG |

The livelock reproduces on the unpatched engine (even more faults than the
~17k seen in t270 diag2), with identical ESP/RAM/vars/QEMU tree and only
`libxlt.a` differing. So the p37 change is the sole variable between stall and
PID1 exec.

## 6. Patch semantics checked

- 38-bit VA, root at level 1: `bits = 38 - 27 = 11` → 2 KiB align
  (`0x…3800` stays, `0x…3000` no longer picked). 39-bit → 4 KiB; 48-bit →
  48-bit base mask; level 2/3 roots use the same formula.
- The failing geometry (`TTBR0=0x100019055f800`, 38-bit VA) now keeps the base
  at page offset `0x800` (2 KiB table), matching QEMU `ptw.c`'s subpage root
  behaviour and the t272 `XLTPTE3` evidence (root-table writes to
  `0x190563800`, not `0x190563000`).
- ASID/high bits are cleared by `base_mask = 0x0000ffffffffffff` before the
  alignment, and `test_ttbr0_with_asid_high_bits` covers `0xff…` ASID forms;
  `test_four_kib_aligned_root_regression` guards the old 4 KiB behaviour.

## 7. Limitations / notes

- The t272-final serial was 34,399 B; my three are 34,022–34,572 B, i.e. the
  same ladder with KASLR/swap-timestamp variation.
- `p37-r2` started from the build-dir binary (sha `21e4381a`); that file was
  replaced later during the run only on disk (`ninja` relink to the control
  binary), never in the running process. `p37-r3` re-ran explicitly from the
  saved `qemu-p37` copy and reproduced the result.
- Warnings are the pre-existing 187 LLVM-header warnings; "zero warning" holds
  for `xlt/src`.
- No engine code was changed or committed by this verification; the patch was
  applied only inside the disposable snapshot. Repository worktree was not
  touched.

## 8. Artifacts and reproduction

```
/data3/xlt-work/t275/verify            # 2ea6fa6 + p37 (commit 4556087)
/data3/xlt-work/t275/qemu/qemu-p37     # sha256 21e4381a…  (patched)
/data3/xlt-work/t275/qemu/qemu-base    # sha256 36c2a5e8…  (unpatched control)
/data3/xlt-logs/t275/{p37-r1,p37-r2,p37-r3,base-r1}/
/data3/xlt-logs/t275/{build.log,qemu-build.log,run.sh}
```

```sh
git -C /home/lshan/iosvm\&o archive 2ea6fa6 | tar -x -C /data3/xlt-work/t275/verify
cd /data3/xlt-work/t275/verify && git apply /data2/xlt-work/t272/p37-root-align.patch
make -C xlt clean && make -C xlt -j4 && make -C xlt test
QEMU_WORK_DIR=/data3/xlt-work/t275/qemu bash xlt/qemu/build-xlt.sh
truncate -s 7516192768 /data3/xlt-work/t275/ram-1.img
bash /data3/xlt-logs/t275/run.sh p37-r1 /data3/xlt-work/t275/qemu/qemu-p37 /data3/xlt-work/t275/ram-1.img XLT_P2_FAULT=1
# control:
bash /data3/xlt-logs/t275/run.sh base-r1 /data3/xlt-work/t275/qemu/qemu-base /data3/xlt-work/t275/ram-3.img XLT_P2_FAULT=1
```
