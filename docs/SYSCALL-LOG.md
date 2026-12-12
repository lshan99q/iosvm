# XLT guest syscall log (`XLT_SYSCALL_LOG`) and TCG comparison

Records every syscall the guest issues from EL0 so an xlt boot can be compared
against the TCG reference boot of the same 12G image.

## Enabling

| Variable | Meaning |
| --- | --- |
| `XLT_SYSCALL_LOG=1` | enable the tracer (off by default, zero cost when off) |
| `XLT_SYSCALL_LOG_FILE=<path>` | output file (default stderr) |
| `XLT_SYSCALL_LOG_CAP=<n>` | ring capacity, default 65536 |
| `XLT_SYSCALL_LOG_QUIET=1` | no stdout summary |

The ring is flushed on exit and on SIGINT/SIGTERM.

## Data path

Hook in `xlt/src/p2.cpp`: `P2Engine::Impl::take_exception()` records when
`ec == 0x15` (AArch64 SVC) and the exception comes from EL0;
`P2Engine::Impl::eret()` pairs the ERET back to EL0 whose ELR equals
`svc_pc + 4` and takes `x0` as the return value.  Both the interpreter and the
JIT funnel traps through `take_exception()`, so one hook covers every engine
path (`-M xlt -accel xlt`).

## File format

```
# xlt syscall log v1 why=<exit|signal|dump> total=<n> ring=<n>
# idx,cpu,vt_ns,svc_pc,x8,x16,a0,a1,a2,a3,ret,ret_vt_ns,imm,matched
0,0,1234567,0x100001234,0x1a,0xc5,0x1000,0x2000,0x3,0x10000002,0x2a1,1234999,0x80,1
```

* `svc_pc` — address of the `svc` instruction (`trap_pc - 4`).
* `x8`, `x16` — both retained (xnu's syscall number is `x16` on current arm64e
  kernels, older paths use `x8`).
* `a0..a3` — `x0..x3` at entry; `ret` — `x0` on the matching ERET.
* `imm` — the `svc` immediate (`0x80` for xnu's Unix gate).
* `vt_ns` / `ret_vt_ns` — retirement-driven virtual time when
  `XLT_VTIME=1`, else 0.

## Running the TCG reference with syscall visibility

TCG's stock `-d int` prints every exception entry, i.e. each syscall site
(`svc_pc`), but not the general registers.  Recipe (same assets/12G recipe as
`xlt/qemu/p2/dyld-window.sh`, from the repo root):

```bash
R=/data3/xlt-logs/tcg-syscall
ASSETS=/data2/xlt-work/canon-assets/boot          # images/ + esp/
TPL=/data2/xlt-work/canon-assets/ram-template-12g.img
QEMU=/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64
QEMU_WORK?=# unused

mkdir -p "$R"
cp --sparse=always "$TPL" "$R/ram12g.img"
bash xlt/qemu/p2/dyld-window.sh --run --engine tcg --ram 12 --smp 1 \
    --timeout 1600 --log "$R" --assets "$ASSETS" \
    --ram-img "$R/ram12g.img" --qemu "$QEMU" > "$R/harness.out" 2>&1 &
# dyld-window.sh writes the exact argv to $R/command.txt (one arg per line).
# When the run has reached the window (e.g. `hakios: srmap`) kill it, then
# re-run the same command with the exception tracing appended:
mapfile -t argv < "$R/command.txt"
"${argv[@]}" -d int -D "$R/tcg-int.log" &
```

For a full boot to home (~817 s at TCG speed on the quiet reference host) do
not kill early; the `-d int` log is large (tens of MB) but bounded by the
number of exceptions.

## Comparing

```bash
tools/launchd-syscall-compare.py --xlt "$R_xlt/syscalls.csv" --tcg "$R/tcg-int.log"
```

It aligns both streams by `svc_pc` and prints `tcg+xlt` / `xlt-only` /
`tcg-only` rows plus a mismatch summary.  `-d int` lines look like:

```
Taking exception 3 [Supervisor Call] on CPU 0
...from EL0 to EL1
...with ESR 0x15/0x...
...with ELR 0x100001238
```

so the parser uses `ELR - 4` as the syscall site.  When arg-level parity is
needed, the TCG side requires a gdbstub script or a small QEMU patch; the
site-level alignment above is the first check when a boot diverges.
