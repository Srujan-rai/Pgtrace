#!/bin/sh
# Runs inside pgxn/pgxn-tools as root: build with -Werror, install, run pg_regress.
set -eu
PGVER="$1"

# Hand the regression output back to the host user when running via test/run.sh.
cleanup() {
    if [ -n "${HOST_UID:-}" ]; then
        make clean >/dev/null 2>&1 || true
        for output in test/results test/regression.diffs test/regression.out; do
            if [ -e "$output" ]; then
                chown -R "$HOST_UID:${HOST_GID:-$HOST_UID}" "$output" || true
            fi
        done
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

# Persistence: a clean restart keeps stats and the known set.
LOG=$(pg_lsclusters -h | awk -v v="$PGVER" -v c="$CLUSTER" '$1 == v && $2 == c { print $7; exit }')
DATADIR=$(psql -U postgres -Atc 'SHOW data_directory')
psql -U postgres -qc 'CREATE EXTENSION IF NOT EXISTS pgtrace'
psql -U postgres -qc 'SELECT 777 AS persist_marker' >/dev/null
pg_ctlcluster "$PGVER" "$CLUSTER" restart
N=$(psql -U postgres -Atc "SELECT count(*) FROM pgtrace_query_stats WHERE query LIKE '%AS persist_marker%'")
if [ "$N" != "1" ]; then
    echo "ci.sh: marker query not in pgtrace_query_stats after restart ($N rows)" >&2
    exit 1
fi
psql -U postgres -qc 'SELECT 777 AS persist_marker' >/dev/null
NEW=$(psql -U postgres -Atc "SELECT is_new FROM pgtrace_query_stats WHERE query LIKE '%AS persist_marker%'")
if [ "$NEW" != "f" ]; then
    echo "ci.sh: marker query is_new = '$NEW' after restart, want f" >&2
    exit 1
fi

# A garbage dump file must not stop the server: LOG, ignore it, start empty.
pg_ctlcluster "$PGVER" "$CLUSTER" stop
head -c 4096 /dev/urandom > "$DATADIR/pg_stat/pgtrace.stat"
chown postgres:postgres "$DATADIR/pg_stat/pgtrace.stat"
LOGLINES=$(wc -l < "$LOG")
pg_ctlcluster "$PGVER" "$CLUSTER" start
CNT=$(psql -U postgres -Atc 'SELECT pgtrace_query_count() >= 0')
if [ "$CNT" != "t" ]; then
    echo "ci.sh: server not usable after garbage dump file" >&2
    exit 1
fi
N=$(psql -U postgres -Atc "SELECT count(*) FROM pgtrace_query_stats WHERE query LIKE '%AS persist_marker%'")
if [ "$N" != "0" ]; then
    echo "ci.sh: stats not empty after garbage dump file ($N marker rows)" >&2
    exit 1
fi
if ! tail -n +"$((LOGLINES + 1))" "$LOG" | grep 'pgtrace' | grep -q 'ignoring'; then
    echo "ci.sh: no 'pgtrace ... ignoring' LOG line for garbage dump file" >&2
    tail -n 50 "$LOG" >&2
    exit 1
fi

# A truncated dump file (valid header, checksum cut off) is ignored the same way.
pg_ctlcluster "$PGVER" "$CLUSTER" stop
SIZE=$(wc -c < "$DATADIR/pg_stat/pgtrace.stat")
truncate -s $((SIZE - 4)) "$DATADIR/pg_stat/pgtrace.stat"
LOGLINES=$(wc -l < "$LOG")
pg_ctlcluster "$PGVER" "$CLUSTER" start
CNT=$(psql -U postgres -Atc 'SELECT pgtrace_query_count() = 0')
if [ "$CNT" != "t" ]; then
    echo "ci.sh: stats not empty after truncated dump file" >&2
    exit 1
fi
if ! tail -n +"$((LOGLINES + 1))" "$LOG" | grep 'pgtrace' | grep -q 'ignoring'; then
    echo "ci.sh: no 'pgtrace ... ignoring' LOG line for truncated dump file" >&2
    tail -n 50 "$LOG" >&2
    exit 1
fi

# Lowered pgtrace.max_queries across a restart: load stops at capacity, LOGs the
# skip, and keeps the most-called entries (the file is written hottest first).
for i in $(seq 1 150); do printf 'SELECT %s;\n' "$(seq -s, 1 "$i")"; done \
    | psql -U postgres -q >/dev/null
for i in 1 2 3; do psql -U postgres -qc 'SELECT count(*) AS hot_marker FROM pg_namespace' >/dev/null; done
pg_ctlcluster "$PGVER" "$CLUSTER" stop
echo 'pgtrace.max_queries = 100' >> "$CONF"
LOGLINES=$(wc -l < "$LOG")
pg_ctlcluster "$PGVER" "$CLUSTER" start
OK=$(psql -U postgres -Atc "SELECT pgtrace_query_count() BETWEEN 1 AND 100,
    EXISTS (SELECT 1 FROM pgtrace_query_stats WHERE query LIKE '%AS hot_marker%')")
if [ "$OK" != "t|t" ]; then
    echo "ci.sh: load with lowered max_queries: got '$OK', want 't|t'" >&2
    exit 1
fi
if ! tail -n +"$((LOGLINES + 1))" "$LOG" | grep 'pgtrace' | grep -q 'skipped'; then
    echo "ci.sh: no 'pgtrace ... skipped' LOG line after lowering max_queries" >&2
    tail -n 50 "$LOG" >&2
    exit 1
fi

# Periodic save: the "pgtrace saver" worker writes the dump file every
# pgtrace.save_interval seconds, so a crash (no shutdown save) keeps recent stats.
# pgtrace.max_queries = 100 is still set from the block above.
N=$(psql -U postgres -Atc "SELECT count(*) FROM pg_stat_activity WHERE backend_type = 'pgtrace saver'")
if [ "$N" != "1" ]; then
    echo "ci.sh: no 'pgtrace saver' in pg_stat_activity ($N rows)" >&2
    exit 1
fi
psql -U postgres -qc 'ALTER SYSTEM SET pgtrace.save_interval = 1' -c 'SELECT pg_reload_conf()' >/dev/null
for i in 1 2 3; do psql -U postgres -qc 'SELECT 888 AS crash_marker' >/dev/null; done
sleep 3
# Crash: kill -9 a backend. The postmaster then reinitialises shared memory without
# running its shutdown save, and loads whatever the worker last wrote.
psql -U postgres -qc 'SELECT pg_sleep(120) AS crash_victim' >/dev/null 2>&1 &
VICTIM=""
for i in $(seq 1 50); do
    VICTIM=$(psql -U postgres -Atc "SELECT pid FROM pg_stat_activity WHERE query LIKE '%AS crash_victim%' AND pid <> pg_backend_pid()")
    [ -n "$VICTIM" ] && break
    sleep 0.2
done
if [ -z "$VICTIM" ]; then
    echo "ci.sh: could not find the backend to kill" >&2
    exit 1
fi
LOGLINES=$(wc -l < "$LOG")
kill -9 "$VICTIM"
wait || true
UP=""
for i in $(seq 1 60); do
    if psql -U postgres -Atc 'SELECT 1' >/dev/null 2>&1; then UP=1; break; fi
    sleep 0.5
done
if [ -z "$UP" ]; then
    echo "ci.sh: server did not come back after crash" >&2
    tail -n 50 "$LOG" >&2
    exit 1
fi
if ! tail -n +"$((LOGLINES + 1))" "$LOG" | grep -q 'all server processes terminated; reinitializing'; then
    echo "ci.sh: killing a backend did not trigger crash reinitialisation" >&2
    tail -n 50 "$LOG" >&2
    exit 1
fi
N=$(psql -U postgres -Atc "SELECT count(*) FROM pgtrace_query_stats WHERE query LIKE '%AS crash_marker%'")
if [ "$N" != "1" ]; then
    echo "ci.sh: crash marker not in pgtrace_query_stats after crash ($N rows)" >&2
    tail -n 50 "$LOG" >&2
    exit 1
fi
psql -U postgres -qc 'ALTER SYSTEM RESET pgtrace.save_interval' -c 'SELECT pg_reload_conf()' >/dev/null
