#!/usr/bin/env bash
# Interleaved A/B benchmark on idle cores: bench.sh <reps> <label=cmd>...
# Picks the two least-busy cores (by 1 s of /proc/stat) unless CORES="a b" is set.
set -euo pipefail
reps=$1; shift
if [[ -z "${CORES:-}" ]]; then
  snap() { awk '/^cpu[0-9]/{print $1, $2+$3+$4+$6+$7+$8}' /proc/stat; }
  a=$(snap); sleep 1; b=$(snap)
  CORES=$(paste <(echo "$a") <(echo "$b") | awk '{print $4-$2, substr($1,4)}' | sort -n | awk 'NR<=2{print $2}' | sort -n | tr '\n' ' ')
fi
read -r C0 C1 <<<"$CORES"
echo "cores: $C0 $C1   load: $(cut -d' ' -f1-3 /proc/loadavg)"
declare -A sum best
for ((r = 1; r <= reps; r++)); do
  for spec in "$@"; do
    label=${spec%%=*}; cmd=${spec#*=}
    cmd=${cmd//@C0/$C0}; cmd=${cmd//@C1/$C1}
    v=$(eval "$cmd" | sed -n 's/^cycles_per_second=//p' | head -1 | awk '{printf "%d", $1}')
    sum[$label]=$(( ${sum[$label]:-0} + v ))
    (( v > ${best[$label]:-0} )) && best[$label]=$v
    printf '  r%-2d %-10s %8d\n' "$r" "$label" "$v"
  done
done
for spec in "$@"; do
  label=${spec%%=*}
  printf '%-10s mean=%8d best=%8d\n' "$label" $(( ${sum[$label]} / reps )) "${best[$label]}"
done
