#!/usr/bin/env bash
# Reproduce: C++ emit segfaults on a long dependent operation chain.
set -uo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
depth="${1:-1500}"
work="${2:-$here/.out}"

if [[ -z "${PYC_TOOLCHAIN_ROOT:-}" ]]; then
  echo "set PYC_TOOLCHAIN_ROOT to a built toolchain install directory" >&2
  exit 2
fi
tc="$PYC_TOOLCHAIN_ROOT/bin"

export PATH="$tc:$PATH"
export PYCIRCUIT_SOURCE_COMPILER="$tc/pycircuit-source-unit"
export PYCIRCUIT_LINKER="$tc/pycircuit-link"
export PYCIRCUIT_EMITTER="$tc/pycircuit-emit"

rm -rf "$work"
mkdir -p "$work"
cd "$work"
python3 "$here/gen_chain.py" "$depth"

pycircuit compile -c chain.py --source-root . --package-prefix chain -o unit
pycircuit link unit --top chain.chain.Chain -o chain.ac

echo "--- emit with default stack limit"
bash -c "ulimit -s; $tc/pycircuit-emit chain.ac --target cpp > default.json 2> default.err"
status=$?
echo "default stack exit status: $status"
head -3 default.err || true

echo "--- emit with 512 MiB stack"
bash -c "ulimit -s 524288; $tc/pycircuit-emit chain.ac --target cpp > big.json 2> big.err"
echo "big stack exit status: $?"
stat -c "big stack output bytes: %s" big.json 2>/dev/null || true

exit 0
