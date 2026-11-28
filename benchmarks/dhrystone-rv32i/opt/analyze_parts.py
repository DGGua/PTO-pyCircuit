#!/usr/bin/env python3
"""Conservative dataflow DAG between pyc_known_work_part_N functions.

Each statement (after stripping its leading for-loops) writes exactly one
destination: a frame value, a this-> member, or (for pyc_capture_* / ->work
calls) an opaque member resource.  Edges q->p (q<p) are added for any
RAW, WAW or WAR conflict, so any schedule respecting the DAG reproduces
the sequential result exactly.

usage: analyze_parts.py core.hpp [perf_symbols.txt]  -> /tmp/parts_dag.json
"""
import json
import re
import sys
from collections import Counter, defaultdict

src = open(sys.argv[1]).read().split("\n")
PART = re.compile(
    r"pyc_work_noinline void pyc_known_work_part_(\d+)\(pyc_known_work_frame &pyc_values\) \{"
)
VAL = re.compile(r"pyc_values\.page_\d+\.pyc_value_(\d+)")
MEM = re.compile(r"this->([A-Za-z_0-9]+)")
LOOP = re.compile(r"^for \([^;]*;[^;]*;[^)]*\) ")

parts, cur = {}, None
for line in src:
    m = PART.search(line)
    if m:
        cur = int(m.group(1))
        parts[cur] = []
        continue
    if cur is not None:
        if line.startswith("  }"):
            cur = None
            continue
        parts[cur].append(line.strip())

shapes = Counter()
W, R = {}, {}
S = {}  # aggregates touched only through slice writes in this part
RELAX = "--relax-slices" in sys.argv
sys.argv = [a for a in sys.argv if a != "--relax-slices"]


def res_val(x):
    return "v" + x


def res_mem(x):
    return "m:" + x


for p, body in parts.items():
    w, r, sl = set(), set(), set()
    for st in body:
        s = st
        while LOOP.match(s):
            s = LOOP.sub("", s, count=1)
        vals = VAL.findall(s)
        mems = MEM.findall(s)
        if s.startswith("pyc_values."):
            dst = VAL.match(s).group(1)
            if s.split("(")[0].endswith(".assignSlice") or ".assignSlice(" in s[:120]:
                shapes["value.assignSlice"] += 1
                sl.add(res_val(dst))
                if not RELAX:
                    r.add(res_val(dst))  # partial update: read-modify-write
            else:
                shapes["value.assign"] += 1
            w.add(res_val(dst))
            r.update(res_val(v) for v in vals[1:])
            r.update(res_mem(m) for m in mems)
        elif s.startswith("this->"):
            name = mems[0]
            if s.startswith(f"this->{name}(") or s.startswith(f"this->{name}->"):
                shapes["member.call:" + name] += 1
                w.add(res_mem(name))
                r.add(res_mem(name))  # opaque side effect
            else:
                shapes["member.assign:" + name] += 1
                w.add(res_mem(name))
                if ".assignSlice(" in s[:160]:
                    r.add(res_mem(name))
            r.update(res_mem(m) for m in mems[1:])
            r.update(res_val(v) for v in vals)
        elif s.startswith("pyc_work_"):
            shapes["helper:" + s.split("(")[0]] += 1
            w.add(res_val(vals[0]))
            r.update(res_val(v) for v in vals[1:])
            r.update(res_mem(m) for m in mems)
        else:
            shapes["UNKNOWN:" + s[:100]] += 1
            w.update(res_val(v) for v in vals)
            w.update(res_mem(m) for m in mems)
            r.update(w)
    W[p], R[p] = w, r
    S[p] = sl - r  # pure slice targets (never read whole in this part)

print("parts:", len(parts), " statements:", sum(len(b) for b in parts.values()))
for k, v in shapes.most_common(40):
    print(f"  {v:6d}  {k}")
order = sorted(parts)
deps = {}
for i, p in enumerate(order):
    d = set()
    for q in order[:i]:
        waw = W[q] & W[p]
        if RELAX:
            waw -= S[q] & S[p]  # disjoint field writes of one aggregate commute
        if W[q] & R[p] or waw or R[q] & W[p]:
            d.add(q)
    deps[p] = d
# transitive reduction for readability / fewer sync points
reach = {}
for p in order:
    rp = set()
    for q in deps[p]:
        rp |= reach[q] | {q}
    reach[p] = rp
reduced = {
    p: sorted(q for q in deps[p] if not any(q in reach[o] for o in deps[p] if o != q))
    for p in order
}

weights = dict.fromkeys(parts, 0.05)
if len(sys.argv) > 2:
    for line in open(sys.argv[2]):
        m = re.search(r"([0-9.]+)%.*pyc_known_work_part_(\d+)\(", line)
        if m:
            weights[int(m.group(2))] = float(m.group(1))
total = sum(weights.values())
finish, level = {}, {}
for p in order:
    finish[p] = max((finish[d] for d in deps[p]), default=0.0) + weights[p]
    level[p] = 1 + max((level[d] for d in deps[p]), default=0)
cp = max(finish.values())
print(
    f"part work = {total:.2f}%  critical path = {cp:.2f}%  bound (inf threads, 0 sync) = {total / cp:.2f}x"
)
by = defaultdict(list)
for p, lvl in level.items():
    by[lvl].append(p)
print("levels:", len(by))
for lvl in sorted(by):
    print(
        f"  L{lvl:2d}: n={len(by[lvl]):2d} w={sum(weights[p] for p in by[lvl]):6.2f}  {sorted(by[lvl])}"
    )
for P in (2, 3, 4, 8):
    procs, done = [0.0] * P, {}
    for p in sorted(order, key=lambda q: (level[q], -weights[q])):
        t0 = max((done[d] for d in deps[p]), default=0.0)
        i = min(range(P), key=lambda k: max(procs[k], t0))
        procs[i] = max(procs[i], t0) + weights[p]
        done[p] = procs[i]
    print(f"  P={P}: speedup bound = {total / max(procs):.2f}x")
json.dump(
    {
        "deps": {str(k): v for k, v in reduced.items()},
        "weights": weights,
        "level": level,
    },
    open("/tmp/parts_dag.json", "w"),
)
