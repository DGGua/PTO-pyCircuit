#!/usr/bin/env bash
# Build the GFSIM driver (sim/dhry_sim.cpp) against the model in $MODEL_DIR.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

[[ -f "$MODEL_DIR/cpp/CMakeLists.txt" ]] || { echo "ERROR: no model; run scripts/regen_model.sh"; exit 1; }
mkdir -p "$SIM_BUILD"
echo "[sim] configure + build -> $SIM_BIN"
cmake -S "$DHRY_ROOT/sim" -B "$SIM_BUILD" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$HOST_CC" -DCMAKE_CXX_COMPILER="$HOST_CXX" \
  -Dpycircuit_DIR="$PYC_TC/share/pycircuit/cmake" \
  -DRV32I_GEN="$MODEL_DIR/cpp" > "$SIM_BUILD/configure.log" 2>&1 \
  || { echo "FAIL configure"; tail -20 "$SIM_BUILD/configure.log"; exit 1; }
cmake --build "$SIM_BUILD" > "$SIM_BUILD/build.log" 2>&1 \
  || { echo "FAIL build"; tail -20 "$SIM_BUILD/build.log"; exit 1; }
echo "[sim] OK"
