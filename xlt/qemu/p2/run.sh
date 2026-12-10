#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Verify P2.1/P2.2 fixtures: TCG is the serial reference, xlt must match byte-for-byte.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../.." && pwd)"
tcg="${XLT_TCG_QEMU:-/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64}"
xlt="${XLT_XLT_QEMU:-/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64}"
# Fixtures only run on the boot CPU; the knob lets the same parity suite also cover the
# machine with 2/4 vCPUs registered (P2.5 SMP scaffolding). Defaults to the P2.1 baseline.
smp="${XLT_P2_SMP:-1}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

die() { echo "run.sh: $*" >&2; exit 1; }
[ -x "$tcg" ] || die "missing TCG QEMU: $tcg"
[ -x "$xlt" ] || die "missing xlt QEMU: $xlt"

mmu="$repo/xlt/build/fixtures/p2/mmu.elf"
semihost="$repo/xlt/build/fixtures/p2/semihost.elf"
exc="$repo/xlt/build/fixtures/p2/exc.elf"
irq="$repo/xlt/build/fixtures/p2/irq.elf"
exc_off="$repo/xlt/build/fixtures/p2/exc-off.elf"
sbfiz="$repo/xlt/build/fixtures/p2/sbfiz.elf"
satshift="$repo/xlt/build/fixtures/p2/satshift.elf"
extr="$repo/xlt/build/fixtures/p2/extr.elf"
uaddlp="$repo/xlt/build/fixtures/p2/uaddlp.elf"
pstate="$repo/xlt/build/fixtures/p2/pstate.elf"
[ -f "$mmu" ] || "$repo/xlt/tests/fixtures/p2/mmu/build.sh" >/dev/null
[ -f "$semihost" ] || "$repo/xlt/tests/fixtures/p2/semihost/build.sh" >/dev/null
[ -f "$exc" ] || "$repo/xlt/tests/fixtures/p2/exc/build.sh" >/dev/null
[ -f "$irq" ] || "$repo/xlt/tests/fixtures/p2/irq/build.sh" >/dev/null
[ -f "$exc_off" ] || "$repo/xlt/tests/fixtures/p2/exc-off/build.sh" >/dev/null
[ -f "$sbfiz" ] || "$repo/xlt/tests/fixtures/p2/sbfiz/build.sh" >/dev/null
[ -f "$satshift" ] || "$repo/xlt/tests/fixtures/p2/satshift/build.sh" >/dev/null
[ -f "$extr" ] || "$repo/xlt/tests/fixtures/p2/extr/build.sh" >/dev/null
[ -f "$uaddlp" ] || "$repo/xlt/tests/fixtures/p2/uaddlp/build.sh" >/dev/null
[ -f "$pstate" ] || "$repo/xlt/tests/fixtures/p2/pstate/build.sh" >/dev/null

# run_qemu <out> <err> <qemu> <machine> <accel> <elf> [extra...]
run_qemu() {
    local out="$1" err="$2" qemu="$3" machine="$4" accel="$5" elf="$6"
    shift 6
    local rc=0
    local net=()
    [[ "$accel" == tcg ]] && net=(-net none)
    timeout 30 "$qemu" -M "$machine" -accel "$accel" "${net[@]}" "$@" \
        -cpu cortex-a76 -smp "$smp" -m 256M -kernel "$elf" -display none \
        -serial stdio -monitor none -no-reboot >"$out" 2>"$err" </dev/null || rc=$?
    echo "$rc"
}

check_xlt() {
    local name="$1" elf="$2" reference="$3"
    local out="$tmp/$name.xlt" err="$tmp/$name.xlt.err"
    local rc
    rc="$(XLT_P2_FORCE=1 run_qemu "$out" "$err" "$xlt" xlt xlt "$elf")"
    [ "$rc" -eq 0 ] || die "$name under xlt failed (rc=$rc)"
    [ ! -s "$err" ] || { cat "$err" >&2; die "$name under xlt wrote to stderr"; }
    cmp -s "$reference" "$out" || {
        diff -u "$reference" "$out" >&2 || true
        die "$name: TCG and xlt output differ"
    }
    echo "ok: $name: TCG/xlt identical ($(wc -c <"$reference") bytes)"
}

# MMU fixture: serial output and rc 0 from both engines.
mmu_tcg_out="$tmp/p2-mmu.tcg"
mmu_tcg_err="$tmp/p2-mmu.tcg.err"
mmu_rc="$(run_qemu "$mmu_tcg_out" "$mmu_tcg_err" "$tcg" virt tcg "$mmu")"
[ "$mmu_rc" -eq 0 ] || die "p2-mmu under TCG failed (rc=$mmu_rc)"
[ ! -s "$mmu_tcg_err" ] || { cat "$mmu_tcg_err" >&2; die "p2-mmu under TCG wrote to stderr"; }
check_xlt p2-mmu "$mmu" "$mmu_tcg_out"

# P0: MSR SPSR_EL1 must preserve NZCV; EL0 checks PSTATE.C after SVC+ERET.
svccarry="$repo/xlt/build/fixtures/p2/svccarry.elf"
[ -f "$svccarry" ] || "$repo/xlt/tests/fixtures/p2/svccarry/build.sh" >/dev/null
svccarry_tcg_out="$tmp/p2-svccarry.tcg"
svccarry_tcg_err="$tmp/p2-svccarry.tcg.err"
svccarry_rc="$(run_qemu "$svccarry_tcg_out" "$svccarry_tcg_err" "$tcg" virt tcg "$svccarry")"
[ "$svccarry_rc" -eq 0 ] || die "p2-svccarry under TCG failed (rc=$svccarry_rc)"
[ ! -s "$svccarry_tcg_err" ] || { cat "$svccarry_tcg_err" >&2; die "p2-svccarry under TCG wrote to stderr"; }
check_xlt p2-svccarry "$svccarry" "$svccarry_tcg_out"
for mode in jit p2; do
    svccarry_cli_out="$tmp/p2-svccarry.$mode.out"
    svccarry_cli_err="$tmp/p2-svccarry.$mode.err"
    if [ "$mode" = p2 ]; then
        XLT_P2_FORCE=1 timeout 30 "$repo/xlt/build/xlt" run "$svccarry" >"$svccarry_cli_out" 2>"$svccarry_cli_err" ||
            die "p2-svccarry ($mode) under xlt failed"
    else
        timeout 30 "$repo/xlt/build/xlt" run "$svccarry" >"$svccarry_cli_out" 2>"$svccarry_cli_err" ||
            die "p2-svccarry ($mode) under xlt failed"
    fi
    cmp -s "$svccarry_tcg_out" "$svccarry_cli_out" ||
        die "p2-svccarry ($mode) differs from TCG reference"
done

# Stage-2 PSTATE/SPSR audit: CurrentEL, DAIF set/clear, PAN, NZCV, ELR, SPSR and
# SPSel bank switching, plus SS/UAO retention of SPSR_EL1 on armv8.2 (A76).
pstate_tcg_out="$tmp/p2-pstate.tcg"
pstate_tcg_err="$tmp/p2-pstate.tcg.err"
pstate_rc="$(run_qemu "$pstate_tcg_out" "$pstate_tcg_err" "$tcg" virt tcg "$pstate")"
[ "$pstate_rc" -eq 0 ] || die "p2-pstate under TCG failed (rc=$pstate_rc)"
[ ! -s "$pstate_tcg_err" ] || { cat "$pstate_tcg_err" >&2; die "p2-pstate under TCG wrote to stderr"; }
grep -qx "g" "$pstate_tcg_out" || die "p2-pstate: TCG reference is not 'g'"
check_xlt p2-pstate "$pstate" "$pstate_tcg_out"
for mode in jit p2; do
    pstate_cli_out="$tmp/p2-pstate.$mode.out"
    pstate_cli_err="$tmp/p2-pstate.$mode.err"
    if [ "$mode" = p2 ]; then
        XLT_P2_FORCE=1 timeout 30 "$repo/xlt/build/xlt" run "$pstate" >"$pstate_cli_out" 2>"$pstate_cli_err" ||
            die "p2-pstate ($mode) under xlt failed"
    else
        timeout 30 "$repo/xlt/build/xlt" run "$pstate" >"$pstate_cli_out" 2>"$pstate_cli_err" ||
            die "p2-pstate ($mode) under xlt failed"
    fi
    cmp -s "$pstate_tcg_out" "$pstate_cli_out" ||
        die "p2-pstate ($mode) differs from TCG reference"
done

# Semihosting fixture: TCG's HLT semihosting writes to stderr and exits 1;
# compare its semihosting text with the xlt machine's PL011/semihost output.
semi_tcg_out="$tmp/p2-semihost.tcg"
semi_tcg_err="$tmp/p2-semihost.tcg.err"
semi_rc="$(run_qemu "$semi_tcg_out" "$semi_tcg_err" "$tcg" virt tcg "$semihost" -semihosting)"
[ "$semi_rc" -eq 1 ] || die "p2-semihost under TCG expected rc=1, got $semi_rc"
[ ! -s "$semi_tcg_out" ] || die "p2-semihost under TCG unexpectedly wrote stdout"
check_xlt p2-semihost "$semihost" "$semi_tcg_err"

# P2.2 exception fixture: EL0/EL1 SVC, lower-EL data abort, illegal ERET and DAIF.
exc_tcg_out="$tmp/p2-exc.tcg"
exc_tcg_err="$tmp/p2-exc.tcg.err"
exc_rc="$(run_qemu "$exc_tcg_out" "$exc_tcg_err" "$tcg" virt tcg "$exc")"
[ "$exc_rc" -eq 0 ] || die "p2-exc under TCG failed (rc=$exc_rc)"
[ ! -s "$exc_tcg_err" ] || { cat "$exc_tcg_err" >&2; die "p2-exc under TCG wrote to stderr"; }
check_xlt p2-exc "$exc" "$exc_tcg_out"

# P2.3 GICv3 + generic timer + IRQ fixture. The TCG side must use GICv3
# explicitly (virt defaults to GICv2 and the fixture then hangs).
irq_tcg_out="$tmp/p2-irq.tcg"
irq_tcg_err="$tmp/p2-irq.tcg.err"
irq_rc="$(run_qemu "$irq_tcg_out" "$irq_tcg_err" "$tcg" virt,gic-version=3 tcg "$irq")"
[ "$irq_rc" -eq 0 ] || die "p2-irq under TCG failed (rc=$irq_rc)"
[ ! -s "$irq_tcg_err" ] || { cat "$irq_tcg_err" >&2; die "p2-irq under TCG wrote to stderr"; }
[ "$(wc -c <"$irq_tcg_out")" -eq 316 ] || die "p2-irq TCG oracle is not 316 bytes"
[ "$(sha256sum <"$irq_tcg_out" | cut -d' ' -f1)" = "f1c4aa2156c36d3da84d00f391a4a7a7ec17c5beed96e81e671c58fc53006893" ] ||
    die "p2-irq TCG oracle hash changed"
check_xlt p2-irq "$irq" "$irq_tcg_out"

# P2.3 pre-MMU exception funnel: SVC with MMU off must enter the P2 vector path.
exc_off_tcg_out="$tmp/p2-exc-off.tcg"
exc_off_tcg_err="$tmp/p2-exc-off.tcg.err"
exc_off_rc="$(run_qemu "$exc_off_tcg_out" "$exc_off_tcg_err" "$tcg" virt,gic-version=3 tcg "$exc_off")"
[ "$exc_off_rc" -eq 0 ] || die "p2-exc-off under TCG failed (rc=$exc_off_rc)"
[ ! -s "$exc_off_tcg_err" ] || { cat "$exc_off_tcg_err" >&2; die "p2-exc-off under TCG wrote to stderr"; }
check_xlt p2-exc-off "$exc_off" "$exc_off_tcg_out"

# Insert-form bitfield regression (SBFIZ x19,x0,#3,#32 must yield 0x10).
sbfiz_out="$tmp/p2-sbfiz.out"
timeout 10 "$repo/xlt/build/xlt" run "$sbfiz" >"$sbfiz_out" 2>"$tmp/p2-sbfiz.err" ||
    die "p2-sbfiz under xlt failed"
grep -qx "sbfiz-ok" "$sbfiz_out" || die "p2-sbfiz: bad insert form"

# NEON saturating shift-immediate/register family (uqshl/sqshl/sqshlu/uqrshl/sqrshl):
# both JIT and P2 must reproduce the TCG reference byte-for-byte.
satshift_ref="$repo/xlt/tests/fixtures/p2/satshift/expected.txt"
for mode in jit p2; do
    satshift_out="$tmp/p2-satshift.$mode.out"
    if [ "$mode" = p2 ]; then
        XLT_P2_FORCE=1 timeout 10 "$repo/xlt/build/xlt" run "$satshift" >"$satshift_out" 2>"$tmp/p2-satshift.$mode.err" ||
            die "p2-satshift ($mode) under xlt failed"
    else
        timeout 10 "$repo/xlt/build/xlt" run "$satshift" >"$satshift_out" 2>"$tmp/p2-satshift.$mode.err" ||
            die "p2-satshift ($mode) under xlt failed"
    fi
    cmp -s "$satshift_ref" "$satshift_out" || {
        diff -u "$satshift_ref" "$satshift_out" >&2 || true
        die "p2-satshift ($mode) differs from TCG reference"
    }
done

# t303 pairwise add long: TCG's semihosting output (stderr) is the reference.
uaddlp_tcg_out="$tmp/p2-uaddlp.tcg"
uaddlp_tcg_err="$tmp/p2-uaddlp.tcg.err"
uaddlp_rc="$(run_qemu "$uaddlp_tcg_out" "$uaddlp_tcg_err" "$tcg" virt tcg "$uaddlp" -semihosting)"
[ "$uaddlp_rc" -eq 1 ] || die "p2-uaddlp under TCG expected rc=1, got $uaddlp_rc"
[ ! -s "$uaddlp_tcg_out" ] || die "p2-uaddlp under TCG unexpectedly wrote stdout"
check_xlt p2-uaddlp "$uaddlp" "$uaddlp_tcg_err"

# EXTR semantics: the P2 interpreter used to shift in the wrong direction.
extr_ref="$repo/xlt/tests/fixtures/p2/extr/expected.txt"
for mode in jit p2; do
    extr_out="$tmp/p2-extr.$mode.out"
    if [ "$mode" = p2 ]; then
        XLT_P2_FORCE=1 timeout 10 "$repo/xlt/build/xlt" run "$extr" >"$extr_out" 2>"$tmp/p2-extr.$mode.err" ||
            die "p2-extr ($mode) under xlt failed"
    else
        timeout 10 "$repo/xlt/build/xlt" run "$extr" >"$extr_out" 2>"$tmp/p2-extr.$mode.err" ||
            die "p2-extr ($mode) under xlt failed"
    fi
    cmp -s "$extr_ref" "$extr_out" || {
        diff -u "$extr_ref" "$extr_out" >&2 || true
        die "p2-extr ($mode) differs from TCG reference"
    }
done

echo "run.sh: PASS (P2.1 MMU/fault/ERET + semihosting, P2.2 exceptions and P2.3 GICv3/timer IRQ parity + pre-MMU SVC funnel)"
