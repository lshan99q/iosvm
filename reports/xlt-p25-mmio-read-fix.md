# F1 read form — no engine gap: the "repro" was a pre-F1 QEMU binary

Task t297, worker code5. Worktree `/data3/xlt-work/t295`. **No engine change was made** (per
captain decision after this evidence): the read form of the F1 guard has been in the tree since
`540570e`, and every failing `mmio_guard` run pointed at a stale `qemu-system-aarch64` built
before that commit.

## 1. Reproduction attempt and what it turned out to be

`bash tests/run_tests.sh` (no `XFAIL_MMIO_GUARD`) failed in `mmio_guard_test` with
`FAIL — known F1 gap reproduced (rc=70, xlt: 'guest MMIO ... failed')`. Narrowing it down:

| accelerator binary | sha256 | F1 guard present | fixture result |
|---|---|---|---|
| `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64` (default path, mtime 12-08 19:21) | `77b31c225eca…` | **no** (no `BADPHYS` string in the binary) | `M1-high-read` → `xlt: guest MMIO read failed`, run dies |
| fresh build of this tree (`QEMU_WORK_DIR=<tree>/build/qemu xlt/qemu/build-xlt.sh`), mtime 02-09 01:55 | `8283ff82443b…` | yes (`BADPHYS` present) | `M1-high-read:fault`, 11/11 cases, rc 0 |

The F1 guard landed in `540570e` (19:35:59); the default install was built at 19:21, i.e. 14
minutes *before* the fix. Every t286/t294/t296 log that "reproduced" the read form used that
default path (the fixture defaults to it; nothing in the harness set `XLT_XLT_QEMU`).

Direct contrast with the same fixture ELF:

```
# stale default binary
$ …/qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 256M -kernel mmio_guard.elf …
mmio-guard:M6-unmapped-write:fault
xlt: guest MMIO read failed                      ← dies here, rc 70

# fresh tree build
$ …/qemu-system-aarch64 -M xlt … -kernel mmio_guard.elf …
xlt: BADPHYS cpu=0 read addr=fffffff000000000 size=8 … events=1
mmio-guard:M1-high-read:fault                    ← guest vector catches the data abort
mmio-guard:M1-high-write:fault
mmio-guard:done:ok
```

## 2. Both read paths are already guarded (code evidence)

* **JIT flat (MMU off) load** — `xlt/src/lift.cpp:1040` calls `xlt_host_read`; the callee
  `xlt/src/libxlt.cpp:141` checks `xlt::p2_device_window(addr, size)` and otherwise calls
  `xlt::p2_flat_data_abort(addr, size, pc, /*write=*/false)` (libxlt.cpp:146-153), which records
  a synchronous data abort (EC 0x24/0x25, DFSC 0x06, FAR = the original VA). The emitted code
  tests `xlt_flat_faulted()` and exits the block, so the dispatcher commits the far.
* **P2 identity (MMU-off) read** — `xlt/src/p2.cpp` `read_data` translates (M=0 returns the VA
  unchanged as PA), then `if (!phys_ok(pa, size))` → `deliver_fault(false, cur_pc, address, true,
  0x06)` (p2.cpp:1509-1514 for the single-word form, 1536-1543 / 1561 / 1581 for the byte loop).
  `phys_ok()` = `ram_window || is_device_window` (p2.cpp:897), and `read_phys()` only forwards to
  the host bridge when `is_device_window()` is true (p2.cpp:933).
* No functional change happened to these paths between `540570e` and `ef8bc73`: the only diff in
  the region is comment text (the GICR commit reworded the phys_ok comment).

So there was nothing to fix in the engine; the earlier t284 claim ("read branch fixed") held.

## 3. Change delivered (test-harness only)

`ef8bc73`'s fixture silently defaulted to the stale install path, which turns a stale binary
into a fake regression. The squashed `03c6e8a` makes the test self-consistent:

* `xlt/tests/mmio_guard_test.cpp`: new `default_xlt_binary()` resolution — `XLT_XLT_QEMU` still
  wins, otherwise prefer `<XLT_ROOT>/build/qemu/qemu-8.2.2-xlt-build/`, then
  `<repo>/build/qemu/…`, then `<XLT_ROOT>/qemu/…`, and only then the documented install path.
* `XFAIL_MMIO_GUARD` **removed**: the registration, the XPASS branch and the env-var parsing are
  gone, so the variable can no longer mask or mislabel anything.
* On the stale-binary failure the test now prints the accelerator path it actually used and the
  rebuild command, instead of "F1 gap reproduced".
* `xlt/tests/fixtures/p2/mmio_guard/README.md`: same guidance, no XFAIL text.

Patch: `/data3/xlt-work/t295/0001-…` (F2) and the batch branch; the harness change rides in
`03c6e8a` (`fix(xlt): model every GICR frame and narrow the host MMIO windows`).

## 4. Verification (fresh tree build, sha256 `8283ff82443b…`)

| check | result |
|---|---|
| `bash tests/run_tests.sh` (no env, no XFAIL; tree-local discovery) | **34/34 PASS** |
| `XFAIL_MMIO_GUARD=1 ./build/tests/mmio_guard_test` | pass, **no XPASS** (variable now inert) |
| `mmio_guard_test` cases vs TCG oracle | 11/11 byte-identical (`done:ok`) |
| `xlt/qemu/p1/run.sh` | PASS |
| `xlt/qemu/p2/run.sh` | PASS 5/5 (259/19/419/316/26 B) |
| 7G `-smp 1` fresh (real build path, pc-bios present) | wall 116.0 s, rc 0, serial 34,864 B, BSD root, `launchd errno 8` @kern_exec.c:7161 — t288-level, no new stop |

Note: a *copy* of the binary at `<repo>/build/qemu/…` without its `pc-bios/` data directory makes
QEMU warn `Could not open option rom 'vgabios-ramfb.bin'` and, in one 7G run, the guest panicked
earlier in `skywalk.c:1251` instead of reaching launchd. Use a symlink (or the real build path)
when pointing tests at a tree-local build; the discovery candidate is a directory path, so a
symlinked build directory keeps `pc-bios/` resolvable.

## 5. Follow-ups

* Whoever builds the environment should rebuild the default install path
  (`/home/lshan/xlt/qemu-8.2.2-xlt-build`) or export `XLT_XLT_QEMU`; otherwise every F1-era test
  and 7G run keeps exercising a pre-guard engine.
* The `M3-gicr1` extended case (CPU1 GICR) is still compiled out by default; it belongs to the
  F3 per-vCPU redistributor work, not to F1.
