# xlt P2.4 — mnemonic aliases (MNEG / NGC / NGCS) and SBC carry semantics

Task: t177 (deps t173). Branch `feat/xlt-translator`, worktree includes t165/t169/t171/t173
changes (uncommitted). No commit was made by this task.

## 1. Scope

The 7G kernel ladder stopped at `mneg x11, x1, x3` (word `0x9b03fc2b`) at kernel
`+0x39B328`. MNEG is an alias of `MSUB Rd, Rn, Rm, XZR`; capstone 4.0.2 reports
`ARM64_INS_MNEG` (id 417) with three operands and omits the `XZR` accumulator, so the
decoder marked it unsupported. The same omission applies to `NGC`/`NGCS`
(`SBC`/`SBCS` with `Rn = XZR`). This batch covers:

| alias | canonical form | capstone id | operands reported |
|---|---|---|---|
| `MNEG Rd, Rn, Rm` | `MSUB Rd, Rn, Rm, XZR` | 417 (MNEG) | 3 (Rd, Rn, Rm) |
| `NGC Rd, Rm` | `SBC Rd, XZR, Rm` | 426 (NGC) | 2 (Rd, Rm) |
| `NGCS Rd, Rm` | `SBCS Rd, XZR, Rm` | 453 (NGCS) | 2 (Rd, Rm) |

`MADD/MSUB/MUL/NEG` with an explicit `XZR` operand (`madd x0,x1,x2,xzr`,
`msub x0,x1,x2,xzr`, `neg`) already decoded correctly and are kept as regression cases.

## 2. Encoding facts

| instruction | word |
|---|---|
| `mneg x11, x1, x3` | `0x9b03fc2b` |
| `mneg w11, w1, w3` | `0x1b03fc2b` |
| `msub x0, x1, x2, xzr` | `0x9b02fc20` (same wire form as MNEG; capstone id 417) |
| `madd x0, x1, x2, xzr` | `0x9b027c20` (capstone reports MUL, id 195) |
| `ngc x0, x1` | `0xda0103e0` (id 426) |
| `ngcs x0, x1` | `0xfa0103e0` (id 453) |
| `sbc x0, x1, x2` | `0xda020020` (id 232, `update_flags=0`) |
| `sbcs x0, x1, x2` | `0xfa020020` (id 232, `update_flags=1`) |
| `adc x0, x1, x2` | `0x9a020020` (id 2, `update_flags=0`) |
| `adcs x0, x1, x2` | `0xba020020` (id 2, `update_flags=1`) |

ADC/SBC/ADCS/SBCS share capstone ids and are distinguished only by
`detail.arm64.update_flags`.

## 3. Implementation

### 3.1 Decoder (`xlt/src/decode.cpp`)

* `map_opcode`: `ARM64_INS_MSUB` and `ARM64_INS_MNEG` → `kMsub`;
  `ARM64_INS_NGC`/`ARM64_INS_NGCS` → `kSbc`.
* After the capstone operand loop, missing architectural operands are synthesised:
  * `kMsub && id == MNEG` (3 operands): append `Operand{kReg, XZR, width = Rd.width}`;
  * `kSbc && (id == NGC || id == NGCS)` (2 operands): move `Rm` to slot 2 and insert
    `XZR` in slot 1 (same width as `Rd`).
  * Malformed operand lists are marked `unsupported`.
* `set_flag_usage()` previously forced `sets_flags = true` for the whole `kAdc`/`kSbc`
  class. That was wrong for the non-flag spellings: `ADC`, `SBC` and `NGC` must leave
  NZCV untouched, and capstone already reports `update_flags` correctly (see table).
  The forced cases were removed, so `sets_flags` follows `detail.update_flags`:
  `ADCS`/`SBCS`/`NGCS` update flags, `ADC`/`SBC`/`NGC` do not.

### 3.2 P2 carry bug (`xlt/src/p2.cpp`)

While validating NGC/NGCS the P2 engine was found to invert the borrow: its `kSbc`
case passed `carry()` as the `carry_in` argument of `add_flags()`, but `add_flags()`
subtracts that argument, so it wants the *borrow* (`!C`). With `C = 1` the old code
computed `0 - Rm - 1` (`Z` wrong for `NGCS x0, x0` and any `SBCS`), while JIT/TCG did
`0 - Rm - 0`. Fixed to `add_flags(a, b, sub, true, sub ? !carry() : carry(), w, &result)`.
ADC is unchanged. This also fixes plain `SBCS` on P2 (previously off by one in the
borrow and in NZCV).

The JIT path (`sbcFlags`) already handled `!C` correctly, which is why only P2 diverged.

## 4. Fixture `xlt/tests/fixtures/p2/aliases/`

`start.S`/`link.ld` are shared with the other P2 fixtures; `aliases.c` prints one
`name 0x...` line per case through the PL011 and stops via PSCI `SYSTEM_OFF`.
Cases (27 lines):

* `mneg64-pos/neg/big`: `-(a*b)` with positive, negative and multi-word values;
* `mneg64-dst-src`, `mneg64-dst-rm`: destination equal to `Rn` / `Rm`;
* `mneg64-flags`: `MNEG` leaves the flags from a preceding `CMP` intact;
* `mneg64-xzr-dst`, `mneg64-xzr-rd`: `XZR` destination does not fault and `XZR`
  still reads as zero;
* `mneg32-pos/wrap/neg`: 32-bit wrap (`0x80000000 * 2` → `0`);
* `mul64`, `mul64-wrap`, `mul32-wrap`: `MUL` high-bit truncation;
* `madd64`, `msub64`, `madd32-wrap`, `msub32`, `msub64-explicit-xzr`;
* `neg64`, `neg32-min` (`NEG` of `0x80000000`);
* `ngc-c1`, `ngc-c0`: carry set/clear from `CMP`, result `-v` / `-v-1`;
* `ngc-flags`: `NGC` does not modify `Z`;
* `ngcs-z`, `ngcs-nz`, `ngcs-c0`: `NGCS` result and its NZCV update.

Reference output (`expected.txt`, TCG, 27 lines, 795 B):
sha256 `f73a08235c199ba44ce45a6f7ecfb851a6b050d31579a36fae7491abe1923724`.

## 5. Verification

| engine | result |
|---|---|
| TCG (`-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -semihosting`) | 27 lines, sha `f73a0823…` |
| xlt JIT (`xlt run`) | identical |
| xlt P2 (`XLT_P2_AFTER_PC=0x40080000 xlt run`) | identical |
| QEMU `-M xlt -accel xlt -serial file:` | identical |

Binaries/fixture for this run:

* `xlt` sha256 `e4baaa8685a254e76f1016ddd0ea5a145a64e33e865a01514cc15828bf04f9ee`
* `qemu-system-aarch64` (in-tree `xlt/qemu/build-xlt.sh`) sha256
  `496fd88458ed4ef05374aaf11d07cc5e1097a5e36ef0f1fa6f78005d70e51e1e`
* `aliases.elf` sha256 `8ec8ae70baf15b35c5abd4ec986654bc643ae1ae5421ed3a9ad48644b903114e` (79,976 B)

Regression gates (all green):

* `make -C xlt test`: 14 test binaries pass; `decode_test` 948 checks
  (new `test_aliases()`: MNEG/MSUB 4 operands with `XZR` at slot 3 and 32-bit width,
  NGC/NGCS 3 operands with `XZR` at slot 1, NGC `sets_flags == false`,
  NGCS `sets_flags == true`, plain SBC/SBCS/ADC flag behaviour, MUL/NEG shapes);
* P1 runner: PASS (parity, determinism, failure behaviour);
* P2 runner: PASS (`p2-mmu` 259 B, `p2-semihost` 19 B, `p2-exc` 419 B, `p2-irq` 316 B,
  `p2-exc-off` 26 B, all TCG/xlt identical);
* `mmu16k`: TCG and `-M xlt` both 470 B
  sha `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`;
* AAVMF 60 s: 78 B sha
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (timeout rc 124).

## 6. 7G kernel reach

Command (t145 varstore copy `b5d61568…`, copied while no QEMU was writing):

```
timeout 1500 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/data2/xlt-work/t177/vars-7g.fd \
  -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=/data3/xlt-work/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -serial file:/data3/xlt-logs/t177/serial-7g.log -monitor none -no-reboot
```

Result (first attempt succeeded; host load was low because the other agents' runs had
finished):

* launch 17:56:30, timeout 1500 s, varstore sha `b5d61568…` (fresh copy of t145's);
* payload prefix: 26,628 bytes byte-identical to the previous baseline,
  sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`;
* `jumping to f745d4a8` at 18:09:30 (≈13 min after launch);
* Darwin banner at 18:15:52:
  `Darwin Kernel Version 22.5.0: Fri Nov 20 12:35:43 CST 2026;
  lshan:xnu-8796.121.2[xnu-8796.121.2-dirty]/BUILD/obj/DEVELOPMENT_ARM64_BCM2837`;
* kernel continued through pmap/vm_page bootstrap, zone init, `VM bootstrap done:
  90 maps, 163 entries and 500 holes left`, Firehose (16 chunks, 8 io pages), OSLog
  stream configuration/verification (0), log queues and the scheduler timeslicing
  quantum lines;
* stop at 18:22:51 (kernel ran ≈13 min 15 s) with
  `xlt: unsupported P2 instruction 2f00e5e8 at fffffff0072fca60` — kernel
  `+0x2F8A60`. Word `0x2f00e5e8` decodes with capstone as
  `movi d8, #0x000000ffffffff`, i.e. an Advanced SIMD `MOVI` with a 64-bit expanded
  immediate (not the 8-bit-shifted modified immediate the decoder implements). That
  is the next class after this batch (tentatively "MOVI imm64 / expanded SIMD
  immediates");
* serial: 29,713 bytes / 294 lines, sha256
  `8af64803510df25de69b3b2214a2213f8e218b799dfd6e75d8e6031e39513d22`.

This run is the first time the 7G ladder passed `+0x39B328` and completed the VM
bootstrap; the earlier t173 run stopped right after the Darwin banner. Flakiness note:
the previous batch needed 6 attempts for 1 success (BDS/DXE asserts); this batch needed
1 attempt, consistent with host-load sensitivity rather than a deterministic engine
fault (no LSE/AT code errors, all failures were boot-time asserts).

## 7. Known gaps

* `MNEG`/`NGC`/`NGCS` aliases are handled; `NGCS`-style flag updates rely on capstone's
  `update_flags` (correct in 4.0.2; if capstone is upgraded, re-check ADC/SBC ids).
* The P2 `SBCS` borrow fix changes P2 NZCV for all carry-subtract instructions; the
  P2.1/P2.2/P2.3 oracles and the fixtures above were re-run and are unchanged.
* Nothing else in the ladder changed; `at *` and later kernel classes remain future
  batches.
