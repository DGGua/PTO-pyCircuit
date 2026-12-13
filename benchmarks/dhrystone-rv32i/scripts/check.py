#!/usr/bin/env python3
"""Compare a dhry_sim log against the host golden and print a summary.

usage: check.py <golden.txt> <sim.log> <runs>
exit 0 = PASS, 1 = FAIL
"""
import sys


def parse(path):
    kv = {}
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.strip()
        if "=" in line:
            k, v = line.split("=", 1)
            kv[k] = v
    return kv


def main() -> int:
    golden, sim, runs = parse(sys.argv[1]), parse(sys.argv[2]), int(sys.argv[3])
    keys = [f"result[{i}]" for i in range(8)]
    mism = [k for k in keys if golden.get(k) != sim.get(k)]
    ok = not mism and sim.get("terminal") == "trap"

    cycles = int(sim.get("cycles", 0))
    instr = max(
        int(sim.get("retire_events", 0)) - 1, 0
    )  # last event is the ebreak trap
    wall = float(sim.get("wall_seconds", 0) or 0)
    print("=" * 56)
    print(f"Dhrystone RV32I on GFSIM   runs={runs}   {'PASS' if ok else 'FAIL'}")
    print("=" * 56)
    print(f"  terminal            : {sim.get('terminal')}")
    print(
        f"  results vs golden   : {'8/8 match' if not mism else 'MISMATCH ' + ', '.join(mism)}"
    )
    print(f"  cycles              : {cycles:,}")
    print(f"  instructions        : {instr:,}")
    if instr:
        print(f"  CPI                 : {cycles / instr:.3f}")
    if runs:
        print(f"  cycles / run        : {cycles / runs:,.1f}")
        print(f"  instructions / run  : {instr / runs:,.1f}")
    if wall:
        print(f"  sim wall time       : {wall:.3f} s")
        print(f"  sim throughput      : {cycles / wall:,.0f} cycles/s")
    for k in mism:
        print(f"    {k}: golden={golden.get(k)} sim={sim.get(k)}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
