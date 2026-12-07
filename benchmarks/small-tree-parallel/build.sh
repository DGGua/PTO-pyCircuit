#!/usr/bin/env bash
# Build small_tree against the condvar runtime (build/) and spin runtime (build-spin/).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
mkdir -p "$here/build" "$here/build-spin"
CXX=${CXX:-clang++}
"$CXX" -std=c++20 -O2 -DNDEBUG -pthread -I"$root/include" \
  "$here/small_tree.cpp" "$root"/include/parallel_gfsim/src/*.cpp -o "$here/build/small_tree"
"$CXX" -std=c++20 -O2 -DNDEBUG -pthread -I"$root/include" -I"$here/../wse-row-parallel/spin-src" \
  "$here/small_tree.cpp" "$here"/../wse-row-parallel/spin-src/*.cpp -o "$here/build-spin/small_tree"
echo "$here/build/small_tree"
echo "$here/build-spin/small_tree"
