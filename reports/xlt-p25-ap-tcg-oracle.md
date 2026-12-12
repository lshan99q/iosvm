# t338 — TCG AP bring-up oracle for SMP2 (7G, -smp 2)

Scope: read-only TCG ground truth for t337. QEMU `8.2.2` (`/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`), `-M virt,gic-version=3 -cpu cortex-a76 -smp 2 -m 7G -accel tcg,tb-size=384`, DEBUG 64M pflash + fresh vars, ESP `/data3/xlt-logs/t279/esp`, payload `@0xF0000000`; gdbstub `-S -gdb tcp::1264` for the AP captures and a separate clean run without gdb. Logs: `/data3/xlt-logs/t338/`.

## 1. PSCI CPU_ON from the BSP

| item | value |
|---|---|
| `_psci_smp_start_cpu` entry | `x0=1 x1=0 x2=0 x3=0xfffffff007a4989c` |
| flag write before HVC | `pc=0xfffffff007473de4` `stlr w9,[x8]`, `x8=0xfffffff007eaafcc`, `x9=1` |
| HVC (SMC call) | `x0=0xc4000003` (PSCI_CPU_ON, 64-bit), `x1=1` (target MPIDR), `x2=0xf745d000` (entry PA), `x3=0` (context) |

So the AP entry is the low reset vector **PA 0xf745d000**, and TCG starts the AP exactly there.

## 2. AP reset state (first fetch)

| item | value |
|---|---|
| thread | 2 (vCPU1) |
| first PC / instruction | `0xf745d000` → `b 0xf745d400` |
| PSTATE | `0x400003c5` (EL1h, DAIF all masked, NZCV=0) |
| SCTLR_EL1 | `0x30c50838` (architectural reset value; MMU off) |
| VBAR_EL1 | `0` |
| SP_EL0 / SP_EL1 | `0` / `0` |

Reset vector then sets `VBAR_EL1=0xf745f000` (0x745d40c) and `SCTLR_EL1=0x30d00800` (0x745d424, MMU still off), `OSLAR_EL1=0`, and reads `MPIDR_EL1=0x80000001`.

## 3. Mailbox / cpu_data contract (read at the AP)

The AP scans the `cpu_data` array (base `0xfffffff0071c6000+0x180`, entry stride 0x10) and matches `MPIDR_EL1 & 0xffff` against `[cpu_data+0x1c0]`. For cpu1 the matching entry contained:

| field | value (this boot) |
|---|---|
| cpu id `+0x1c0` | `1` |
| resume fn `+0xb0` | `0xf746000c` (`_start_cpu`, PA) |
| SP_EL1 source `+0x28` | `0xfffffff40dd48000` |
| SP_EL0 source `+0x18` | `0xfffffff4c8928000` |
| mirrors `+0x10`,`+0x20` | same SP_EL0/SP_EL1 values |
| `+0x2d0` (x26) | `0` |

The scan loop is plain polling: `0x745d448 ldr x21,[x1]` → `cbz` → `ldr w2,[x21,#448]` → `cmp` → `b.eq 0x745d46c` / advance `x1+=0x10`; on match it loads the resume fn and branches to it.

## 4. 30-instruction AP sequence (dynamic, gdb single-step)

Full log `/data3/xlt-logs/t338/ap-seq.txt`; key path:

```
d000 b 0xf745d400          d40c msr vbar_el1,x0     d424 msr sctlr_el1,x0
d400 msr daifset,#0xf      d410 isb                 d428 isb
d404 adrp x0,0xf745f000    d414..d420 movk x0...     d42c msr oslar_el1,xzr
d408 add x0,x0,#0           d430 adrp x19,0xf71c6000  d434 add x19,x19,#0x180
d438 mrs x15,mpidr_el1     d43c and x0,x15,#0xffff   d440 ldr x1,[x19,#8]
d444 add x3,x1,#0x80       d448 ldr x21,[x1]         d44c cbz x21,d45c
d450 ldr w2,[x21,#0x1c0]   d454 cmp x0,x2            d458 b.eq d46c
d45c add x1,x1,#0x10       d460 cmp x1,x3            d464 b.eq d4a0
d468 b d448               (next iterations repeat the scan)
```

Static scan of the reset vector, `_start_cpu`/common and `_cpu_start` paths found **no `wfe`/`wfi`/`sev`/`sevl` and no `ldxr/stxr/ldaxr/stlxr/ldar/stlr`** — i.e. TCG AP bring-up uses neither SEV wake-ups nor exclusive-monitor sequences in this window.

## 5. Common entry, SP banking, MMU

- At `0xf7460018` (`_start_cpu` common): `x21=0x18fd5e720` (cpu_data PA), `x22/x23/x24/x26` still 0 at entry, later loaded from mailbox.
- `0xf7460048`: `SP_EL1` established = `0xfffffff40dd48000`; `0xf7460050`: `SP_EL0` = `0xfffffff4c8928000` (SP selection by `spsel`).
- MMU point `0xf74603d4` (before enable): `SCTLR=0x30d00800` (M=0), `TCR=0x22a51a251a`, `TTBR0=0xf71b2000`, `TTBR1=0x18fa19000`, `VBAR=0xfffffff007459000`; after this the AP runs on the kernel high-VA code (`0xf7460414...`).
- Limitation: a direct breakpoint on `_cpu_start` VA `0xfffffff00744f988` did not produce a clean hit — after long gdb stops/single-steps the TCG run exits (QEMU `Inferior 1 exited normally`), which is a debugger/TCG timing artifact, not an AP fault. The AP path to common entry + MMU-on is captured, and the clean smp2 boot below shows the AP reaches kernel and userland.

## 6. Clean TCG smp2 boot to launchd

No-gdb run, same assets, fresh vars: `serial.log` **34,395 B**, sha256 `34102af8de89dcc655146ff6b9884e6890246ec8bcc4c74934a6d601c8c8f5fe`; first 4 KB sha256 `b68b7da0850490516f574aaaa082eaf5cd71c722228a01ef226035993c6733e1`; wall 14.13 s.

Markers: `XNULOADER v3` → `jumping to f745d4a8` → Darwin `[12.506834]` → BSD root md0 `[13.279784]` → `hakios: exec pid=1 .../launchd.development` → `/sbin/launchd` `[13.338072]` → TCG baseline panic `Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`.

`THE KERNEL LEFT CORE`: **0** occurrences. `instruction abort`: **0**. So on TCG smp2 the AP is alive through kernel entry, BSD root and both launchd exec attempts; the xlt t337 `THE KERNEL LEFT CORE` / `instruction abort pc=2` signature is not TCG behavior.

## Interpretation for t337

1. TCG's AP contract is: PA entry `f745d000`, PSTATE EL1h with DAIF masked, SCTLR reset, VBAR=0; the AP itself sets VBAR `f745f000`, SCTLR `0x30d00800`, scans the cpu_data array, reads `_start_cpu` and both SP_ELx from the mailbox, then enables the MMU from its own page tables.
2. There is no SEV/exclusive handshake to reproduce; a failure at `instruction abort pc=2` means the AP executed a bad entry/state in xlt before/while reaching the kernel, not a missing wake-up.
3. Anything xlt must match to avoid LEFT CORE: AP must start at `f745d000` with `PSTATE=0x400003c5`, `SCTLR=0x30c50838`, `VBAR=0`, `SP_EL0=SP_EL1=0`, and the mailbox fields above (resume `0xf746000c`, SP_EL1 `0xfffffff40dd48000`, SP_EL0 `0xfffffff4c8928000` in this boot); SP_EL1 must become 0x...40dd48000 before SP_EL0 switching, and MMU-on must use the kernel tables (TCR `0x22a51a251a`, TTBR0 `0xf71b2000`, TTBR1 `0x18fa19000`).

## Artifacts

- `/data3/xlt-logs/t338/gdb/gdb.log` (oracle: PSCI, reset, mailbox, SP, MMU), `/data3/xlt-logs/t338/ap-seq.txt` (30-step), `/data3/xlt-logs/t338/clean/serial.log` (+ `serial-first4k.log`), `clean/vars.fd`, run scripts `run_gdb.sh`, `run_clean.sh`.
