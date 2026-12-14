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

# Concurrency smoke: sessions must not hang (an uninitialised shared LWLock once did).
createdb -U postgres pgtrace_conc
pgbench -U postgres -i -s 1 -q pgtrace_conc
psql -U postgres -d pgtrace_conc -qc 'CREATE EXTENSION IF NOT EXISTS pgtrace'
psql -U postgres -d pgtrace_conc -qc 'SELECT pgtrace_reset()'
timeout 60 pgbench -U postgres -n -S -c 8 -j 4 -t 5000 pgtrace_conc \
    || { echo "ci.sh: concurrent pgbench failed or hung" >&2; exit 1; }
CNT=$(psql -U postgres -d pgtrace_conc -Atc 'SELECT pgtrace_query_count() > 0')
if [ "$CNT" != "t" ]; then
    echo "ci.sh: pgtrace_query_count() not > 0 after concurrent load" >&2
    exit 1
fi
dropdb -U postgres pgtrace_conc
