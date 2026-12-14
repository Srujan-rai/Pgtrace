#!/bin/sh
# Runs inside pgxn/pgxn-tools as root: build with -Werror, install, run pg_regress.
set -eu
PGVER="$1"

# Hand files created by root back to the host user on exit (no root-owned junk).
cleanup() {
    if [ -n "${HOST_UID:-}" ]; then
        make clean >/dev/null 2>&1 || true
        chown -R "$HOST_UID:${HOST_GID:-$HOST_UID}" . 2>/dev/null || true
    fi
}
trap cleanup EXIT

pg-start "$PGVER"
make clean
make PG_CFLAGS=-Werror
make install

CONF=$(psql -U postgres -Atc 'SHOW config_file')
CLUSTER=$(pg_lsclusters -h | awk -v v="$PGVER" '$1 == v && $4 == "online" { print $2; exit }')
if [ -z "$CLUSTER" ]; then
    echo "ci.sh: no online PostgreSQL $PGVER cluster found (pg_lsclusters)" >&2
    exit 1
fi
cat test/pgtrace.conf >> "$CONF"
pg_ctlcluster "$PGVER" "$CLUSTER" restart

make installcheck PGUSER=postgres || { cat test/regression.diffs; exit 1; }
