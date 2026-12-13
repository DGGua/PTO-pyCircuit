#!/usr/bin/env bash
# One-command Dhrystone on pyCircuit RV32I (GFSIM C++ model).
#
#   ./run.sh                 # 2000 runs (default)
#   ./run.sh 10000           # any run count
#   REGEN=1 ./run.sh         # regenerate the model from pyCircuit HEAD first
#   REBUILD=1 ./run.sh       # rebuild the simulator driver
#
# Steps that are already done are skipped. Exit code 0 means the simulated
# results matched the host golden.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/scripts/env.sh"
RUNS="${1:-2000}"
S="$DHRY_ROOT/scripts"

if [[ "${REGEN:-0}" == 1 || ! -f "$MODEL_DIR/cpp/CMakeLists.txt" ]]; then
  bash "$S/regen_model.sh"
  REBUILD=1
fi
if [[ "${REBUILD:-0}" == 1 || ! -x "$SIM_BIN" ]]; then
  bash "$S/build_sim.sh"
fi
bash "$S/build_program.sh" "$RUNS"

mkdir -p "$OUT_DIR/logs"
LOG="$OUT_DIR/logs/sim-$RUNS.log"
echo "[run] dhry_sim, DHRY_RUNS=$RUNS (log: $LOG)"
"$SIM_BIN" "$OUT_DIR/prog/dhry-$RUNS.bin" "$RESULT_ADDR" | tee "$LOG" > /dev/null
python3 "$S/check.py" "$OUT_DIR/prog/golden-$RUNS.txt" "$LOG" "$RUNS"
