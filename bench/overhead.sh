#!/usr/bin/env bash
# Measures pgbench select-only TPS with and without pgtrace preloaded.
# Both servers run side by side-in-time: one warm-up run per server (discarded), then
# runs interleaved B,P,B,P,... so drift affects both variants equally.
# Usage: bench/overhead.sh   (requires docker). Env: RUNS (default 3), DUR (default 60).
set -euo pipefail
cd "$(dirname "$0")/.."

IMG=pgtrace-bench:local
RUNS=${RUNS:-3}
DUR=${DUR:-60}
LABEL="pgtrace-bench=$$"

# Containers are created in subshells; clean up by label so nothing leaks.
cleanup() {
  local ids
  ids=$(docker ps -aq --filter "label=$LABEL" 2>/dev/null || true)
  [ -z "$ids" ] || docker rm -f $ids >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'exit 130' INT TERM

die() { echo "overhead.sh: $*" >&2; exit 1; }

[[ $RUNS =~ ^[1-9][0-9]*$ ]] || die "RUNS must be a positive integer"
[[ $DUR =~ ^[1-9][0-9]*$ ]] || die "DUR must be a positive integer in seconds"

docker build -q -t "$IMG" . >/dev/null

# $1 = name, rest = extra postgres args. Prints container id.
start() {
  local name=$1; shift
  local cid deadline
  cid=$(docker run -d --label "$LABEL" --name "pgtrace-bench-$$-$name" -e POSTGRES_PASSWORD=bench "$IMG" postgres "$@") \
    || die "could not start $name container"
  deadline=$((SECONDS + 120))
  until docker exec "$cid" pg_isready -U postgres -h 127.0.0.1 >/dev/null 2>&1; do
    if (( SECONDS >= deadline )) || [[ $(docker inspect -f '{{.State.Running}}' "$cid") != true ]]; then
      docker logs --tail 20 "$cid" >&2
      die "$name failed to become ready"
    fi
    sleep 1
  done
  docker exec "$cid" pgbench -U postgres -h 127.0.0.1 -i -s 20 -q postgres >/dev/null \
    || die "pgbench -i failed in $name"
  echo "$cid"
}

# $1 = container id; prints tps or dies.
bench_once() {
  local out tps
  out=$(docker exec "$1" pgbench -U postgres -h 127.0.0.1 -S -c 8 -j 4 -T "$DUR" postgres 2>&1) \
    || die "pgbench failed: $out"
  tps=$(printf '%s\n' "$out" | awk '/^tps =/{print $3}')
  [ -n "$tps" ] || die "no tps in pgbench output: $out"
  echo "$tps"
}

stats() { # label, values... -> stderr "label min=.. median=.. max=.."; stdout median
  local label=$1; shift
  printf '%s\n' "$@" | sort -n | awk -v l="$label" '{a[NR]=$1} END{
    m = NR % 2 ? a[(NR+1)/2] : (a[NR/2] + a[NR/2+1]) / 2
    printf "%s min=%s median=%.6f max=%s\n", l, a[1], m, a[NR] > "/dev/stderr"
    printf "%.6f\n", m}'
}

B=$(start baseline)
P=$(start pgtrace -c shared_preload_libraries=pgtrace)

bench_once "$B" >/dev/null; echo "baseline warm-up (discarded)" >&2
bench_once "$P" >/dev/null; echo "pgtrace warm-up (discarded)" >&2

bt=(); pt=()
for i in $(seq "$RUNS"); do
  t=$(bench_once "$B"); bt+=("$t"); echo "baseline run $i: tps=$t" >&2
  t=$(bench_once "$P"); pt+=("$t"); echo "pgtrace  run $i: tps=$t" >&2
done

base=$(stats baseline "${bt[@]}")
pgt=$(stats pgtrace "${pt[@]}")
awk -v b="$base" -v p="$pgt" 'BEGIN{printf "baseline_tps=%s pgtrace_tps=%s overhead_pct=%.2f\n", b, p, (b-p)/b*100}'
