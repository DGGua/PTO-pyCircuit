#!/usr/bin/env bash
# Build wse_rows against the in-tree parallel_gfsim runtime (clang, -O2).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
src="$root/include/parallel_gfsim/src"
out="${1:-$here/build}"
mkdir -p "$out"
${CXX:-clang++} -std=c++17 -O2 -DNDEBUG -pthread -I"$root/include" -I"$src" \
  "$here/wse_rows.cpp" "$src"/*.cpp -o "$out/wse_rows"
echo "$out/wse_rows"
