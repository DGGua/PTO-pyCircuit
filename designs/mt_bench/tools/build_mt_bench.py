"""Build the mt_bench design and its native simulator.

    PYC_TOOLCHAIN_ROOT=<install> python3 tools/build_mt_bench.py \
        --variant hier --output /tmp/mt_bench/hier

Variants:
  hier: strict hierarchy top -> 3 groups -> 42 leaves (groups are the
        delegation frontier, so the top dispatches 3 group tasks).
  hier-nested: the same hierarchy at depth 2: the top dispatches the 3 groups,
        and each group Work starts a nested leaf batch. Used to exercise the
        resident pool's nested-batch path (PYC_PARALLEL_DEPTH=2).
  flat: the 42 leaves are top-level instances (the compiler only delegates a
        module's direct children), so the top dispatches 42 leaf tasks; the
        3 group modules stay in the hierarchy as aggregators.

Artifacts stay outside the repository; the script only writes --output.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
REPO = ROOT.parents[1]

VARIANTS = {
    "hier": {
        "top": "mt_bench.top_hier.MTBenchTop",
        "units": ["leaves", "groups_hier", "top_hier"],
        "flags": {
            "PYC_PARALLEL_DEPTH": "1",
            "PYC_SPLIT_RELAX": "1",
            "PYC_SPLIT_EXCLUSIVE_MEM": "1",
        },
    },
    "flat": {
        "top": "mt_bench.top_flat.MTBenchTop",
        "units": ["leaves", "groups_flat", "top_flat"],
        "flags": {"PYC_PARALLEL_DEPTH": "2", "PYC_SPLIT_RELAX": "1"},
    },
    "hier-nested": {
        "top": "mt_bench.top_hier.MTBenchTop",
        "units": ["leaves", "groups_hier", "top_hier"],
        "flags": {
            "PYC_PARALLEL_DEPTH": "2",
            "PYC_SPLIT_RELAX": "1",
            "PYC_SPLIT_EXCLUSIVE_MEM": "1",
        },
    },
}


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def task_summary(cpp_sources: Path) -> dict:
    summary = {}
    for header in sorted(cpp_sources.rglob("*.hpp")):
        text = header.read_text()
        work = [
            int(n)
            for n in re.findall(r"std::array<gfsim::WorkItem, (\d+)> pyc_tasks", text)
        ]
        xfer = [
            int(n)
            for n in re.findall(
                r"std::array<gfsim::WorkItem, (\d+)> pyc_xfer_tasks", text
            )
        ]
        if work or xfer:
            summary[header.name] = {
                "work_tasks": work,
                "xfer_tasks": xfer,
                "work_total": sum(work),
                "xfer_total": sum(xfer),
            }
    return summary


def run(name, command, log_path, env, timeout, receipt):
    entry = {"name": name, "command": [str(part) for part in command]}
    receipt["stages"].append(entry)
    started = time.monotonic()
    with log_path.open("w") as log:
        completed = subprocess.run(
            command,
            stdout=log,
            stderr=subprocess.STDOUT,
            env=env,
            timeout=timeout,
            check=False,
        )
    entry["returncode"] = completed.returncode
    entry["seconds"] = round(time.monotonic() - started, 3)
    print(f"{name:<18} rc={completed.returncode} {entry['seconds']:.2f}s", flush=True)
    if completed.returncode != 0:
        raise RuntimeError(f"{name} failed; see {log_path}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--variant", choices=sorted(VARIANTS), default="hier")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--optimization", default="O1")
    parser.add_argument("--timeout", type=int, default=3600)
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()

    config = VARIANTS[args.variant]
    toolchain = Path(os.environ["PYC_TOOLCHAIN_ROOT"]).resolve()
    output = args.output.resolve()
    if output.exists():
        if not args.keep:
            shutil.rmtree(output)
        else:
            raise SystemExit(f"output already exists: {output}")
    output.mkdir(parents=True)
    (output / "units").mkdir()
    (output / "consumer").mkdir()

    env = dict(os.environ)
    env.update(config["flags"])
    env.setdefault("PATH", "/usr/local/bin:/usr/bin:/bin")
    env.setdefault("HOME", "/home/lidongzhe")
    sources = [ROOT / "src/mt_bench" / (stem + ".py") for stem in config["units"]]
    sources += [
        ROOT / "driver/bench_driver.cpp",
        ROOT / "driver/microbench.cpp",
        ROOT / "plan.py",
        ROOT / "tools/gen_design.py",
        Path(__file__).resolve(),
    ]
    receipt = {
        "schema": "mt-bench-build/1",
        "variant": args.variant,
        "top": config["top"],
        "flags": config["flags"],
        "optimization": args.optimization,
        "sources": {str(path): digest(path) for path in sources},
        "stages": [],
        "status": "INCOMPLETE",
    }
    (output / "build.json").write_text(json.dumps(receipt, indent=2) + "\n")

    compiler = toolchain / "bin/pycircuit"
    units = []
    try:
        for stem in config["units"]:
            unit = output / "units" / stem
            imports = [value for prior in units for value in ("-I", str(prior))]
            run(
                "compile-" + stem,
                [
                    str(compiler),
                    "compile",
                    "-c",
                    str(ROOT / "src/mt_bench" / (stem + ".py")),
                    "--source-root",
                    str(ROOT / "src/mt_bench"),
                    "--package-prefix",
                    "mt_bench",
                    *imports,
                    "-o",
                    str(unit),
                ],
                output / f"compile-{stem}.log",
                env,
                args.timeout,
                receipt,
            )
            units.append(unit)
        final = output / "final.ac"
        run(
            "link",
            [
                str(compiler),
                "link",
                *[str(u) for u in units],
                "--top",
                config["top"],
                "-o",
                str(final),
            ],
            output / "link.log",
            env,
            args.timeout,
            receipt,
        )
        run(
            "emit-cpp",
            [
                str(compiler),
                "emit",
                str(final),
                "--target",
                "cpp",
                "-o",
                str(output / "cpp"),
            ],
            output / "emit.log",
            env,
            args.timeout,
            receipt,
        )
        summary = task_summary(output / "cpp/sources")
        receipt["tasks"] = summary
        receipt["pipeline_depth"] = sum(v["work_total"] for v in summary.values())

        consumer = output / "consumer"
        cmake_lines = [
            "cmake_minimum_required(VERSION 3.25)",
            "project(MTBench LANGUAGES C CXX)",
            f'add_subdirectory("{output / "cpp"}" generated)',
            f'add_executable(mt_runner "{ROOT / "driver/bench_driver.cpp"}")',
            f'add_executable(mt_micro "{ROOT / "driver/microbench.cpp"}")',
            "target_compile_features(mt_runner PRIVATE cxx_std_20)",
            "target_compile_features(mt_micro PRIVATE cxx_std_20)",
            "target_link_libraries(mt_runner PRIVATE pycircuit_modules)",
            "target_link_libraries(mt_micro PRIVATE pycircuit_modules)",
        ]
        (consumer / "CMakeLists.txt").write_text(chr(10).join(cmake_lines) + chr(10))
        run(
            "configure",
            [
                "cmake",
                "-S",
                str(consumer),
                "-B",
                str(output / "build"),
                "-G",
                "Ninja",
                "-DCMAKE_PREFIX_PATH=" + str(toolchain),
                "-DCMAKE_BUILD_TYPE=Release",
                f"-DCMAKE_CXX_FLAGS_RELEASE=-{args.optimization} -DNDEBUG",
            ],
            output / "cmake.log",
            env,
            args.timeout,
            receipt,
        )
        run(
            "build",
            ["cmake", "--build", str(output / "build"), "--parallel", "8"],
            output / "cxx-build.log",
            env,
            args.timeout,
            receipt,
        )
        receipt["runner"] = str(output / "build/mt_runner")
        receipt["microbench"] = str(output / "build/mt_micro")
        after = {str(path): digest(path) for path in sources}
        if after != receipt["sources"]:
            raise RuntimeError("design sources changed during the build")
        receipt["status"] = "PASS"
    except Exception as error:
        receipt["status"] = "FAIL"
        receipt["error"] = str(error)
        raise
    finally:
        (output / "build.json").write_text(json.dumps(receipt, indent=2) + "\n")
    total = sum(stage.get("seconds", 0) for stage in receipt["stages"])
    print(f"build PASS, total {total:.1f}s -> {output}")
    print("tasks:", json.dumps(receipt["tasks"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
