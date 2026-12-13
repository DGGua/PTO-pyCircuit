#!/usr/bin/env bash
# Build Dhrystone for a given run count:
#   out/prog/dhry-<RUNS>.elf / .bin / .dis   RV32I program + flat 64 KiB image
#   out/prog/golden-<RUNS>.txt                expected results (host run)
# Usage: scripts/build_program.sh <RUNS>
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

RUNS="${1:?usage: build_program.sh <RUNS>}"
P="$OUT_DIR/prog"
mkdir -p "$P"
SRC="$DHRY_ROOT/src"

echo "[prog] RV32I build, DHRY_RUNS=$RUNS"
# -fno-builtin keeps strcpy/strcmp as real calls into runtime.c;
# rv32i has no M extension, so / and * become __divsi3/__mulsi3 calls.
"$RV_CLANG" --target=riscv32-unknown-elf -march=rv32i -mabi=ilp32 -mno-relax \
  -O2 -ffreestanding -fno-builtin -nostdlib -fuse-ld=lld \
  -Wl,-T,"$SRC/link.ld" -DDHRY_RUNS="$RUNS" \
  "$SRC/start.S" "$SRC/dhry_port.c" "$SRC/runtime.c" -o "$P/dhry-$RUNS.elf"
python3 "$DHRY_ROOT/scripts/elf2bin.py" "$P/dhry-$RUNS.elf" "$P/dhry-$RUNS.bin"
OBJDUMP="$(dirname "$(readlink -f "$RV_CLANG")")/llvm-objdump"
[[ -x "$OBJDUMP" ]] || OBJDUMP="$(dirname "$RV_CLANG")/llvm-objdump"
[[ -x "$OBJDUMP" ]] && "$OBJDUMP" -d "$P/dhry-$RUNS.elf" > "$P/dhry-$RUNS.dis" 2>/dev/null || true

echo "[prog] host golden"
"$HOST_CC" -O2 -DDHRY_HOST -DDHRY_RUNS="$RUNS" "$SRC/dhry_port.c" "$SRC/runtime.c" \
  -o "$P/golden-$RUNS" -w
"$P/golden-$RUNS" > "$P/golden-$RUNS.txt"
echo "[prog] OK -> $P/dhry-$RUNS.bin"
