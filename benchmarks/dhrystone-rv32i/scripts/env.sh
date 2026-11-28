# Shared paths for the Dhrystone-on-RV32I flow. Source this, do not run it.
# Every variable can be overridden from the environment before sourcing.

DHRY_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# pyCircuit checkout containing this flow (design sources + built toolchain).
PYC_ROOT="${PYC_ROOT:-$(cd "$DHRY_ROOT/../.." && pwd)}"
PYC_TC="${PYC_TC:-$PYC_ROOT/.pycircuit_out/toolchain/install}"
PYC_VENV="${PYC_VENV:-$PYC_ROOT/.venv}"
RV32I_SRC="${RV32I_SRC:-$PYC_ROOT/designs/rv32i_core}"

# RV32 cross compiler: any clang built with the RISCV target, plus lld.
RV_CLANG="${RV_CLANG:-clang}"

# Host compilers. clang is required: GCC 11 cannot build pyCircuit output.
HOST_CC="${HOST_CC:-clang}"
HOST_CXX="${HOST_CXX:-clang++}"

# Everything this flow produces stays inside this folder.
MODEL_DIR="${MODEL_DIR:-$DHRY_ROOT/model}"   # generated rv32i C++/RTL
OUT_DIR="${OUT_DIR:-$DHRY_ROOT/out}"         # programs, builds, logs
SIM_BUILD="$OUT_DIR/build-sim"
SIM_BIN="$SIM_BUILD/dhry_sim"

RESULT_ADDR=0x80007F00
