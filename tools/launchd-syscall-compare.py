#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Align an xlt guest syscall log with a QEMU TCG `-d int` exception trace."""

import argparse
import csv
import re
import sys

TCG_TAKE = re.compile(r"Taking exception 3 \[Supervisor Call\]")
TCG_ELR = re.compile(r"\.\.\.with ELR (0x[0-9a-fA-F]+)")


def read_xlt(path):
    with open(path, newline="") as f:
        lines = [ln for ln in f if not ln.startswith("#")]
    rows = []
    for row in csv.reader(lines):
        if len(row) < 14:
            continue
        rows.append(
            {
                "svc_pc": int(row[3], 16),
                "x8": row[4],
                "x16": row[5],
                "a0": row[6],
                "ret": row[10],
            }
        )
    return rows


def read_tcg(path):
    sites = []
    pending = False
    with open(path, errors="replace") as f:
        for line in f:
            if TCG_TAKE.search(line):
                pending = True
                continue
            if pending:
                m = TCG_ELR.search(line)
                if m:
                    sites.append(int(m.group(1), 16) - 4)
                    pending = False
    return sites


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--xlt", required=True, help="syscalls.csv written by XLT_SYSCALL_LOG_FILE")
    ap.add_argument("--tcg", required=True, help="QEMU -d int log")
    ap.add_argument("--limit", type=int, default=40)
    args = ap.parse_args()

    xlt = read_xlt(args.xlt)
    tcg = read_tcg(args.tcg)
    print(f"xlt records: {len(xlt)}  tcg svc sites: {len(tcg)}")

    tcg_set = set(tcg)
    xlt_set = {r["svc_pc"] for r in xlt}
    print("\nsvc_pc            engine  x16/x8")
    for r in xlt[: args.limit]:
        where = "tcg+xlt" if r["svc_pc"] in tcg_set else "xlt-only"
        print(f"  0x{r['svc_pc']:016x}  {where:7s} x16={r['x16']} x8={r['x8']} a0={r['a0']} ret={r['ret']}")
    for pc in [p for p in tcg if p not in xlt_set][: args.limit]:
        print(f"  0x{pc:016x}  tcg-only")

    xlt_only = sorted(xlt_set - tcg_set)
    tcg_only = sorted(tcg_set - xlt_set)
    if not xlt_only and not tcg_only:
        print("\nOK: both engines take the same syscalls at the same pcs")
        return 0
    print(f"\nmismatch: {len(xlt_only)} xlt-only, {len(tcg_only)} tcg-only")
    return 1


if __name__ == "__main__":
    sys.exit(main())
