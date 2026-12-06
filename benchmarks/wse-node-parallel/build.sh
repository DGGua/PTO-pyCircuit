#!/usr/bin/env bash
# Build wse_node against the condvar runtime (build/) and spin runtime (build-spin/).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
mkdir -p "$here/build" "$here/build-spin"
CXX=${CXX:-clang++}
"$CXX" -std=c++20 -O2 -DNDEBUG -pthread -I"$root/include" \
  "$here/wse_node.cpp" "$root"/include/parallel_gfsim/src/*.cpp -o "$here/build/wse_node"
"$CXX" -std=c++20 -O2 -DNDEBUG -pthread -I"$root/include" -I"$here/../wse-row-parallel/spin-src" \
  "$here/wse_node.cpp" "$here"/../wse-row-parallel/spin-src/*.cpp -o "$here/build-spin/wse_node"
echo "$here/build/wse_node"
echo "$here/build-spin/wse_node"
