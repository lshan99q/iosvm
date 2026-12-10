# Stage-2 PSTATE / SPSR audit fixture

EL1-only bare-metal fixture that pins the PSTATE state model the translator
provides for XNU arm64. It prints `g` (PL011) when every check passes, or the
failing check index (`1`-`9`, `a`/`b`/`c`), then parks in a WFI loop.

Checks:

| # | Check | Notes |
|---|-------|-------|
| 1 | `mrs currentel` reports EL1 | EL/ELx model |
| 2-3 | `msr daifset/daifclr` + `mrs daif` round trip | DAIF bit model |
| 4-6 | PAN default 0, write `0x400000`, read, clear | PSTATE.PAN is bit 22 |
| 7 | `msr nzcv` + `mrs nzcv` round trip | architectural NZCV word |
| 8 | ELR_EL1 full-width round trip | |
| 9 | SPSR_EL1 round trip: `C|DAIF|EL1h` | |
| 10-11 | `msr spsel` bank switch: `sp` follows SP_EL0 at SPSel=0, SP_EL1 at SPSel=1 | |
| 12 | SPSR_EL1 keeps SS(21)/UAO(23) | armv8.2 A76; regression for the `kPstateMask` fix |

Difference from `svccarry`: that fixture exercises the EL0 path end to end
(SVC return with `PSTATE.C` set by the handler and `b.cc` in user space) and is
the regression for the syscall-carry bug. This fixture stays in EL1 and pins
the individual register-model checks that the SVC path can hide: DAIF, PAN,
ELR, SPSel bank switching, and SPSR bit retention beyond NZCV.

Run standalone:

```sh
xlt/tests/fixtures/p2/pstate/build.sh            # builds xlt/build/fixtures/p2/pstate.elf
/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 -M virt -cpu cortex-a76 \
    -m 256 -display none -monitor none -kernel xlt/build/fixtures/p2/pstate.elf \
    -serial stdio
xlt/build/xlt run xlt/build/fixtures/p2/pstate.elf            # JIT
XLT_P2_FORCE=1 xlt/build/xlt run xlt/build/fixtures/p2/pstate.elf   # P2
```

`xlt/qemu/p2/run.sh` runs the fixture on TCG, `-M xlt`, JIT and P2 and
requires byte-identical `g` output.
