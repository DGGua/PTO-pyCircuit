#!/usr/bin/env bash
# Regenerate the rv32i GFSIM C++ model (and Verilog) from pyCircuit HEAD
# into $MODEL_DIR. Needed once, and again whenever pyCircuit changes.
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

[[ -x "$PYC_TC/bin/pycircuit-emit" ]] || { echo "ERROR: toolchain not found at $PYC_TC"; exit 1; }
[[ -f "$PYC_VENV/bin/activate" ]] || { echo "ERROR: venv not found at $PYC_VENV"; exit 1; }
source "$PYC_VENV/bin/activate"
export PATH="$PYC_TC/bin:$PATH"
export PYCIRCUIT_SOURCE_COMPILER="$PYC_TC/bin/pycircuit-source-unit"
export PYCIRCUIT_LINKER="$PYC_TC/bin/pycircuit-link"
export PYCIRCUIT_EMITTER="$PYC_TC/bin/pycircuit-emit"

# Compile order follows designs/rv32i_core/CMakeLists.txt SOURCES; every unit
# sees the previously compiled units through -I.
ORDER="types arithmetic decoder frontend execute memory writeback core"
LOG="$MODEL_DIR/logs"
rm -rf "$MODEL_DIR"
mkdir -p "$MODEL_DIR/units" "$LOG"

PREV=()
for stem in $ORDER; do
  echo "[regen] compile $stem"
  CMD=(pycircuit compile -c "$RV32I_SRC/$stem.py" --source-root "$RV32I_SRC"
       --package-prefix rv32i_core -o "$MODEL_DIR/units/$stem")
  for p in "${PREV[@]}"; do CMD+=(-I "$p"); done
  "${CMD[@]}" > "$LOG/compile-$stem.log" 2>&1 \
    || { echo "FAIL compile $stem"; tail -5 "$LOG/compile-$stem.log"; exit 1; }
  PREV+=("$MODEL_DIR/units/$stem")
done

echo "[regen] link"
pycircuit link "${PREV[@]}" --top rv32i_core.core.Core -o "$MODEL_DIR/rv32i.ac" \
  > "$LOG/link.log" 2>&1 || { echo "FAIL link"; tail -5 "$LOG/link.log"; exit 1; }

echo "[regen] emit cpp"
pycircuit emit "$MODEL_DIR/rv32i.ac" --target cpp -o "$MODEL_DIR/cpp" \
  > "$LOG/emit-cpp.log" 2>&1 || { echo "FAIL emit cpp"; tail -5 "$LOG/emit-cpp.log"; exit 1; }

echo "[regen] emit verilog"
pycircuit emit "$MODEL_DIR/rv32i.ac" --target verilog -o "$MODEL_DIR/rtl" \
  > "$LOG/emit-rtl.log" 2>&1 || { echo "WARN emit verilog failed (C++ model is still usable)"; }

git -C "$PYC_ROOT" rev-parse HEAD > "$MODEL_DIR/PYCIRCUIT_COMMIT" 2>/dev/null || true
echo "[regen] OK -> $MODEL_DIR (pyCircuit $(cat "$MODEL_DIR/PYCIRCUIT_COMMIT" 2>/dev/null | cut -c1-8))"
