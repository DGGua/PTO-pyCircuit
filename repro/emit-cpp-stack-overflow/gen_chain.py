"""Emit a single module with a long dependent operation chain."""

import pathlib
import sys


def main() -> int:
    depth = int(sys.argv[1]) if len(sys.argv) > 1 else 1500
    lines = [
        "import pycircuit as ac",
        "",
        "@ac.module",
        "def Chain(x: ac.u32) -> ac.u32:",
        "    y = x",
    ]
    lines.extend(["    y = y + 1"] * depth)
    lines.append("    return y")
    pathlib.Path("chain.py").write_text("\n".join(lines) + "\n")
    print(f"generated chain.py with {depth} dependent additions")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
