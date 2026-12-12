"""Independent Python oracle for the mt_bench hash chain.

Reproduces the leaf read-modify-write, the group xor tree and the top hash,
without looking at the simulator output. The observable is the per-cycle u32
value that bench_driver samples after the clock-high Step.

    python3 tools/reference_model.py --cycles 128 --out /tmp/ref.bin
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from plan import (  # noqa: E402
    LEAF_SIZES,
    group_members,
    leaf_init,
    leaf_salt,
    leaf_seed,
)

MASK32 = 0xFFFFFFFF


def rotl8(value, amount):
    return ((value << amount) | (value >> (8 - amount))) & 0xFF


class Leaf:
    def __init__(self, index):
        self.size = LEAF_SIZES[index]
        self.table = [leaf_init(index)] * self.size
        self.pos = 0
        self.acc = leaf_seed(index)

    def work(self, seed):
        idx = self.pos % self.size
        value = self.table[idx]
        value = rotl8(value, 3) ^ (((seed & 0xFF) + (self.pos & 0xFF)) & 0xFF)
        self.table[idx] = value
        self.acc = (self.acc * 1664525 + value + 1013904223) & MASK32
        self.pos += 1
        return self.acc


def xor_tree(values):
    values = list(values)
    while len(values) > 1:
        merged = [values[i] ^ values[i + 1] for i in range(0, len(values) - 1, 2)]
        if len(values) % 2:
            merged.append(values[-1])
        values = merged
    return values[0]


def run(cycles, commits_per_cycle=1):
    members = group_members()
    leaves = [Leaf(index) for index in range(len(LEAF_SIZES))]
    outputs = []
    hash_value = 0
    for cycle in range(cycles):
        seed = (0x9E3779B9 * (cycle + 1) + 0x12345678) & MASK32
        mixed = 0
        for name, group in members.items():
            values = []
            for index in group:
                value = 0
                for _ in range(commits_per_cycle):
                    value = leaves[index].work((seed ^ leaf_salt(index)) & MASK32)
                values.append(value)
            mixed ^= (xor_tree(values) ^ seed) * {"A": 3, "B": 5, "C": 7}[name]
        mixed &= MASK32
        hash_value = (hash_value * 1664525 + mixed + 1013904223) & MASK32
        outputs.append(hash_value)
    return outputs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cycles", type=int, default=128)
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument("--commits", type=int, default=1)
    args = parser.parse_args()
    values = run(args.cycles, args.commits)
    if args.out:
        args.out.write_bytes(struct.pack(f"<{len(values)}I", *values))
        print("wrote", args.out, "sha256 follows")
    print("first", values[:4], "last", values[-1])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
