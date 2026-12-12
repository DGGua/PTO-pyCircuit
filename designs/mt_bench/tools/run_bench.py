"""Measure an mt_bench build: worker sweep, byte-identical outputs, per-leaf Work.

    python3 tools/run_bench.py --build /tmp/mt_bench/flat --out /tmp/mt_bench/flat-results

Writes results.json and prints a markdown table. Runs the native simulator with
PYC_WORKERS=1/2/4/8 three times each, hashes every output, and measures each
leaf Work directly with the microbenchmark binary.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import statistics
import subprocess
import sys
from pathlib import Path


def run(command, env, timeout=1800):
    completed = subprocess.run(
        command, capture_output=True, text=True, env=env, timeout=timeout
    )
    if completed.returncode != 0:
        raise RuntimeError(
            f"command failed: {command}\n{completed.stdout}\n{completed.stderr}"
        )
    return completed


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def probe(path: Path, binary: Path, env, steps: int, workers: int):
    env = dict(
        env,
        PYC_WORKERS=str(workers),
        PYC_BENCH_PROBE=str(path),
        PYC_PROBE_STEPS=str(steps),
        PYC_SOURCE_CHECKS="0",
    )
    run([str(binary), "1", "/tmp/mt_bench/probe-out.bin"], env)
    steps_rows, events = [], []
    for line in path.read_text().splitlines():
        parts = line.split(",")
        if parts[0] == "STEP":
            steps_rows.append(
                {
                    "step": int(parts[1]),
                    "phase": int(parts[2]),
                    "wall_us": float(parts[3]),
                    "recorded": int(parts[4]),
                }
            )
        elif parts[0] == "EV":
            events.append(
                {
                    "step": int(parts[1]),
                    "phase": int(parts[2]),
                    "task": int(parts[3]),
                    "slot": int(parts[4]),
                    "t0": float(parts[5]),
                    "t1": float(parts[6]),
                    "dur_us": float(parts[7]),
                }
            )
    analysis = []
    for row in steps_rows:
        chosen = [
            e for e in events if e["step"] == row["step"] and e["phase"] == row["phase"]
        ]
        if not chosen:
            continue
        span = max(e["t1"] for e in chosen) - min(e["t0"] for e in chosen)
        busy = sum(e["dur_us"] for e in chosen)
        slots = sorted({e["slot"] for e in chosen})
        row.update(
            span_us=round(span, 2),
            busy_us=round(busy, 2),
            observed_concurrency=round(busy / span, 2) if span else 0.0,
            slots_used=len([s for s in slots if s >= 0]),
            events=len(chosen),
        )
        analysis.append(row)
    return {"step_walls": steps_rows, "analysis": analysis, "workers": workers}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--cycles", type=int, default=700)
    parser.add_argument("--reps", type=int, default=3)
    parser.add_argument("--workers", default="1,2,4,8")
    args = parser.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, PYC_SOURCE_CHECKS="0")
    receipt = json.loads((args.build / "build.json").read_text())
    binary = args.build / "build/mt_runner"
    micro = args.build / "build/mt_micro"
    workers = [int(value) for value in args.workers.split(",")]

    rows, hashes = [], {}
    for count in workers:
        samples, last_hash = [], None
        for rep in range(args.reps):
            output = args.out / f"out-w{count}-r{rep}.bin"
            run_env = dict(env, PYC_WORKERS=str(count))
            completed = run([str(binary), str(args.cycles), str(output)], run_env)
            rows.append(
                {
                    "workers": count,
                    "rep": rep,
                    "cycles": args.cycles,
                    "seconds": json.loads(completed.stdout.strip())["seconds"],
                    "per_cycle_us": json.loads(completed.stdout.strip())[
                        "per_cycle_us"
                    ],
                }
            )
            digest = sha256(output)
            samples.append(json.loads(completed.stdout.strip())["seconds"])
            if last_hash is None:
                last_hash = digest
            elif last_hash != digest:
                raise RuntimeError(
                    f"worker count changed the output bytes at w={count}"
                )
        hashes[count] = last_hash
    baseline = statistics.median(
        r["seconds"] for r in rows if r["workers"] == workers[0]
    )
    table = []
    for count in workers:
        values = [r["seconds"] for r in rows if r["workers"] == count]
        median = statistics.median(values)
        table.append(
            {
                "workers": count,
                "median_s": median,
                "median_us_per_cycle": median / args.cycles * 1e6,
                "speedup": baseline / median,
            }
        )

    # Three microbenchmark passes; a leaf's Work cost is the least disturbed
    # sample (the CPU clock state moves the absolute level by a few percent).
    per_leaf, per_leaf_min = {}, {}
    micro_env = dict(env, PYC_WORKERS="1")
    for _ in range(3):
        for line in run([str(micro)], micro_env).stdout.splitlines():
            if line.startswith("#") or not line or line.startswith("leaf,"):
                continue
            name, median, minimum = line.split(",")
            median, minimum = float(median), float(minimum)
            per_leaf[name] = min(per_leaf.get(name, 1e9), median)
            per_leaf_min[name] = min(per_leaf_min.get(name, 1e9), minimum)

    probe_w8 = probe(args.out / "probe-w8.csv", binary, env, 2, 8)
    probe_w1 = probe(args.out / "probe-w1.csv", binary, env, 2, 1)

    reference = None
    if receipt.get("variant") == "flat":
        reference = args.out / "reference.bin"
        run(
            [
                sys.executable,
                str(Path(__file__).with_name("reference_model.py")),
                "--cycles",
                str(args.cycles),
                "--out",
                str(reference),
            ],
            env,
        )
        reference = {
            "sha256": sha256(reference),
            "matches": sha256(reference) == sorted(set(hashes.values()))[0],
        }

    results = {
        "variant": receipt.get("variant"),
        "flags": receipt.get("flags"),
        "optimization": receipt.get("optimization"),
        "build_seconds": round(
            sum(s.get("seconds", 0) for s in receipt.get("stages", [])), 1
        ),
        "stages": receipt.get("stages"),
        "tasks": receipt.get("tasks"),
        "task_total": receipt.get("pipeline_depth"),
        "cycles": args.cycles,
        "hashes": hashes,
        "identical": len(set(hashes.values())) == 1,
        "sha256": sorted(set(hashes.values()))[0],
        "table": table,
        "runs": rows,
        "per_leaf_us": per_leaf,
        "per_leaf_min_observed": per_leaf_min,
        "per_leaf_median_us": statistics.median(per_leaf.values()) if per_leaf else 0,
        "per_leaf_min_us": min(per_leaf.values()) if per_leaf else 0,
        "per_leaf_max_us": max(per_leaf.values()) if per_leaf else 0,
        "probe_w8": probe_w8,
        "probe_w1": probe_w1,
        "reference": reference,
    }
    (args.out / "results.json").write_text(json.dumps(results, indent=2) + "\n")

    print("variant", results["variant"], "flags", results["flags"])
    print("build_seconds", results["build_seconds"])
    print("tasks", json.dumps(results["tasks"]))
    print("sha256", results["sha256"], "identical", results["identical"])
    print("| workers | median s | us/cycle | speedup |")
    print("|---|---|---|---|")
    for row in table:
        print(
            f"| {row['workers']} | {row['median_s']:.4f} | "
            f"{row['median_us_per_cycle']:.2f} | {row['speedup']:.2f}x |"
        )
    median_us = results["per_leaf_median_us"]
    min_us = results["per_leaf_min_us"]
    max_us = results["per_leaf_max_us"]
    print(f"per-leaf Work us: median {median_us:.2f} min {min_us:.2f} max {max_us:.2f}")
    for row in probe_w8["analysis"]:
        print(
            f"probe w8 step {row['step']} phase {row['phase']} "
            f"wall {row['wall_us']:.1f} us recorded {row['events']} "
            f"span {row['span_us']:.1f} us busy {row['busy_us']:.1f} us "
            f"concurrency {row['observed_concurrency']:.2f} slots {row['slots_used']}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
