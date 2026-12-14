#!/usr/bin/env bash
# Measures pgbench select-only TPS with and without pgtrace preloaded.
# Usage: bench/overhead.sh   (requires docker)
set -euo pipefail
cd "$(dirname "$0")/.."

IMG=pgtrace-bench:local
RUNS=${RUNS:-3}
DUR=${DUR:-60}
CID=""
cleanup() { [ -n "$CID" ] && docker rm -f "$CID" >/dev/null 2>&1 || true; }
trap cleanup EXIT

docker build -q -t "$IMG" . >/dev/null

median() { sort -n | awk '{a[NR]=$1} END{print a[int((NR+1)/2)]}'; }

# $1 = label, rest = extra postgres args
run() {
  local label=$1; shift
  CID=$(docker run -d -e POSTGRES_PASSWORD=bench "$IMG" postgres "$@")
  until docker exec "$CID" pg_isready -U postgres -h 127.0.0.1 >/dev/null 2>&1; do sleep 1; done
  docker exec "$CID" pgbench -U postgres -h 127.0.0.1 -i -s 20 -q postgres >/dev/null 2>&1
  local tps=()
  for i in $(seq "$RUNS"); do
    t=$(docker exec "$CID" pgbench -U postgres -h 127.0.0.1 -S -c 8 -j 4 -T "$DUR" postgres 2>&1 \
        | awk '/^tps =/{print $3}')
    echo "$label run $i: tps=$t" >&2
    tps+=("$t")
  done
  docker rm -f "$CID" >/dev/null; CID=""
  printf '%s\n' "${tps[@]}" | median
}

base=$(run baseline)
pgt=$(run pgtrace -c shared_preload_libraries=pgtrace)
awk -v b="$base" -v p="$pgt" 'BEGIN{printf "baseline_tps=%s pgtrace_tps=%s overhead_pct=%.2f\n", b, p, (b-p)/b*100}'
