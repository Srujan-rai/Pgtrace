# PgTrace

Per-query observability for PostgreSQL, in shared memory: latency percentiles, errors by SQLSTATE, "new query" and anomaly flags, and request correlation, with query identity that joins to `pg_stat_statements`.

## Quickstart (60 seconds, local demo only)

```bash
docker compose up
```

This builds PostgreSQL 16 with PgTrace preloaded and starts a pgbench load service. The database listens on `127.0.0.1:5432`; the superuser password defaults to `pgtrace` (override with `POSTGRES_PASSWORD`). **This setup is a local demo, not a deployment recipe.**

```bash
PGPASSWORD=pgtrace psql -h 127.0.0.1 -U postgres
```

```sql
-- Slowest queries by total time, with p99 and normalized text
SELECT fingerprint, calls, round(avg_time_ms::numeric, 3) AS avg_ms,
       round(p99_ms::numeric, 3) AS p99_ms, query
FROM pgtrace_query_stats ORDER BY total_time_ms DESC LIMIT 5;

-- Queries never seen before, or running anomalously
SELECT fingerprint, is_new, is_anomalous, query FROM pgtrace_alien_queries;
```

## Why PgTrace vs pg_stat_statements

- New-query and anomaly flags (`is_new`, `is_anomalous`).
- `request_id` correlation: `SET pgtrace.request_id = '...'` and each query records the latest request, application, user and database that ran it.
- Per-query errors by SQLSTATE (`pgtrace_failing_queries`), including cancellations, counted where they happen in the executor.
- Per-query p95/p99 latency.
- Joinable: `fingerprint` is the Postgres `queryId`, the same value as `pg_stat_statements.queryid`.

PgTrace complements `pg_stat_statements`, it does not replace it (see Limitations).

## Comparison

Sources: pg_stat_statements from the PostgreSQL documentation page; pgaudit from its project README; pg_stat_monitor from the first part of the Percona reference page only. A "—" means not confirmed from the documentation at the time of writing.

| | PgTrace | pg_stat_statements | pg_stat_monitor | pgaudit |
|---|---|---|---|---|
| Query text | yes (normalized, constants removed) | yes (normalized) | yes | yes (in server log) |
| Per-query latency percentiles | p95/p99 (last 100 samples per query) | no (min/max/mean/stddev) | histogram (`resp_calls`), no percentile columns | no |
| Per-query error codes | yes (SQLSTATE) | no (only successful executions counted) | yes (`elevel`, `sqlcode`, `message`) | no (errors go through the normal server log) |
| New / anomalous query flags | yes | no | —¹ | no |
| Request correlation | `pgtrace.request_id` | no | —¹ (has `client_ip`, `application_name`) | no |
| Durable audit log | **no** | no | no | log-based, documented as best-effort and not transactional |

¹ Not confirmed from the pg_stat_monitor docs at the time of writing.

Statistics persistence: both pg_stat_statements (`pg_stat_statements.save`) and PgTrace (`pgtrace.save`) keep stats across clean restarts. pg_stat_monitor has features PgTrace lacks (it exposes error messages, for example). Use pgaudit when you need an audit log.

## Install from source

Requirements: PostgreSQL 15-18, server development headers (for example `postgresql-server-dev-16`), `make`, a C compiler.

```bash
make
sudo make install
```

PgTrace uses shared memory, so it must be preloaded (restart required):

```
shared_preload_libraries = 'pgtrace'
```

Then, in each database:

```sql
CREATE EXTENSION pgtrace;
```

`pgtrace.max_queries`, `pgtrace.max_query_text_len` and `pgtrace.max_known_queries` can only be set at server start.

PgTrace registers one background worker ("pgtrace saver"), so `max_worker_processes` must have a free slot.

`compute_query_id` must be `auto` (default; PgTrace turns it on) or `on` for query text and `pg_stat_statements` joins. With `compute_query_id = off`, queryId is 0: PgTrace falls back to a hash of the statement text and the stored `query` is empty.

### Access control

All PgTrace functions and views are revoked from `PUBLIC`. Superusers can read everything; members of `pg_read_all_stats` can read the views. For a monitoring user:

```sql
GRANT pg_read_all_stats TO monitoring_role;
```

`pgtrace_reset()` is superuser only. Without `pg_read_all_stats`, a role needs `SELECT` on the views plus `EXECUTE` on the `pgtrace_internal_*` functions they call (function privileges are checked against the caller).

### Upgrading

- 0.4 to 0.5: install the new library, restart the server (needed anyway for the new library), then run `ALTER EXTENSION pgtrace UPDATE TO '0.5';`. The update recreates `pgtrace_metrics` (new columns) and adds `pgtrace_reset_known()`.
- 0.3 to 0.4: install the new library, restart the server, then run `ALTER EXTENSION pgtrace UPDATE;` promptly. Between installing the new library and running the update, the old 0.3 views fail with a row-type mismatch error.
- 0.2 installs: no upgrade script exists. `DROP EXTENSION pgtrace; CREATE EXTENSION pgtrace;`.
- **Breaking:** `fingerprint` values changed in 0.4 (now the Postgres `queryId`); anything storing old fingerprints will not match.

## Reference

### `pgtrace_query_stats`

| Column | Type | Meaning |
|---|---|---|
| `fingerprint` | bigint | Postgres `queryId` (joins `pg_stat_statements.queryid`) |
| `calls` | bigint | Completed executions (`EXPLAIN ANALYZE` counts; plain `EXPLAIN` does not) |
| `errors` | bigint | Executions that failed (see Errors) |
| `total_time_ms`, `avg_time_ms`, `max_time_ms` | double precision | Execution time, sub-millisecond resolution |
| `first_seen`, `last_seen` | timestamptz | |
| `is_new` | boolean | True while the query has never executed before on this server. Survives `pgtrace_reset()`, eviction and restarts (see Known queries) |
| `is_anomalous` | boolean | Last execution slower than 3x the global average of per-query averages, or scan ratio above 100 |
| `empty_app_count` | bigint | Executions with empty `application_name` |
| `scan_ratio` | double precision | Rows examined by scan nodes (including rows filtered out) / rows returned; parallel-aware |
| `total_rows_returned` | bigint | |
| `last_app_name`, `last_user`, `last_database`, `last_request_id` | text | Context of the latest execution |
| `p95_ms`, `p99_ms` | double precision | From a ring of the latest 100 samples |
| `query` | text | Normalized text (see below) |

`pgtrace_alien_queries` shows the rows with `is_new` or `is_anomalous`, with `query` as the last column. `pgtrace_slow_queries` (`fingerprint, duration_ms, query_time, application_name, db_user, rows_processed, query`) is a ring buffer of the latest 1000 executions slower than `pgtrace.slow_query_ms`. `pgtrace_failing_queries` (`fingerprint, error_code, error_count, last_error_at, query`) has one row per (query, SQLSTATE), at most 1000. `pgtrace_audit_events` (`fingerprint, operation, db_user, database, rows_affected, duration_ms, event_timestamp`) is a bounded in-memory buffer of 5000 events.

`pgtrace_metrics`: `queries_total`, `queries_failed`, `slow_queries`, `dropped_queries` (executions that could not be given an entry; stays 0 now that a full table evicts, see Eviction), `evicted_queries` (entries evicted to make room), `known_queries` (size of the known-query set), `known_dropped` (executions of queries that could not be added to the known set because it was full, counted per execution, not per query; see Known queries). `pgtrace_latency_histogram`: `bucket` (`0-5ms`, `5-10ms`, `10-50ms`, `50-100ms`, `100-500ms`, `>500ms`) and `queries`.

Functions: `pgtrace_query_count()` (tracked queries), `pgtrace_reset()` (clears all stats, buffers and counters but keeps the known-query set; superuser only), `pgtrace_reset_known()` (clears the known-query set, so every query shows as new again on its next execution; superuser only).

### Query text

Stored in `pg_stat_statements` style: constants become `$1..$n`, original case kept. It is built from the parser's constant locations, so literal values are never stored. The text comes from a per-backend cache filled at parse time; prepared statements store the `PREPARE p(...) AS ...` text, as `pg_stat_statements` does. The text of an `EXPLAIN` is never stored: a query first seen through `EXPLAIN ANALYZE` has empty text until it runs on its own. `last_request_id`, `last_app_name`, `last_user` and `last_database` are cut to 63 bytes on a character boundary.

### Known queries

`is_new` means "this query has never executed before on this server". A separate set of known query ids (up to `pgtrace.max_known_queries`, default 50000) remembers every query seen, so the flag survives `pgtrace_reset()`, eviction of the entry from the stats table, and restarts. `pgtrace_reset_known()` clears the set. If `known_dropped` in `pgtrace_metrics` is above 0, the set filled up: queries that could not be remembered keep showing as new. Raise `pgtrace.max_known_queries` (restart) or clear the set with `pgtrace_reset_known()`. Lowering `pgtrace.max_known_queries` skips the known ids that no longer fit when the saved set is loaded (logged), and those queries may report new again.

### Eviction

When the table is full (`pgtrace.max_queries`) and a new query arrives, the least-used entries are evicted, about 5% of the table: lowest `calls` first, ties broken by oldest. `evicted_queries` counts them. An evicted query that runs again starts over with fresh stats (but is not new again, see Known queries). A query whose first execution fails with the table full evicts one entry the same way (lowest `calls`, ties oldest), so it still gets a row with `is_new`. `dropped_queries` stays 0.

### Persistence

With `pgtrace.save = on` (default), the stats table and the known-query set are written to `pg_stat/pgtrace.stat` (created with the server's umask: mode 0600, or 0640 on a cluster with group access, like other data-directory files) at shutdown and every `pgtrace.save_interval` seconds (default 300, 0 = only at shutdown) by the "pgtrace saver" background worker, and loaded at server start and after crash recovery. The file holds normalized query text, user, application and database names and the last request id; never literal values. With `pgtrace.save = off` the file is neither written nor read (an existing file is left in place and loaded again once `save` is back on).

- A damaged or incompatible file is ignored and a LOG line is written.
- If `pgtrace.max_queries` was lowered, the most-called entries are kept.
- Stored texts longer than a lowered `pgtrace.max_query_text_len` come back empty and fill in again when the query next runs.
- The slow-query, audit and error buffers are not persisted.
- Terminating the saver with `pg_terminate_backend` stops periodic saves until the next restart.
- The saver uses one background worker slot (`max_worker_processes`).

### Errors

Errors and cancels (SQLSTATE 57014) raised while the executor runs are counted, including errors caught by PL/pgSQL `EXCEPTION` blocks (the client never sees these), independent of `log_min_messages`. A statement that fails on its first execution gets an entry with `calls = 0, errors = 1`. Errors at parse or plan time, and in `ExecutorStart`/`ExecutorEnd`, are not attributed. An error is attributed to the innermost statement executing when it is raised: when a statement inside a function fails, the client-visible outer statement (the function call) keeps `errors = 0` for that error.

### GUCs

| GUC | Default | Context | Range | Meaning |
|---|---|---|---|---|
| `pgtrace.enabled` | `on` | superuser | | Off stops all recording |
| `pgtrace.slow_query_ms` | `200` | superuser | 1-60000 | Slow query threshold |
| `pgtrace.request_id` | none | user | | Correlation id stored with each query |
| `pgtrace.max_queries` | `5000` | postmaster | 100-100000 | Distinct queries tracked |
| `pgtrace.max_query_text_len` | `1024` | postmaster | 64-8192 | Bytes of stored text per query, including terminator |
| `pgtrace.max_known_queries` | `50000` | postmaster | 1000-1000000 | Query ids remembered for `is_new` |
| `pgtrace.save` | `on` | sighup | | Save and load stats and known queries across restarts |
| `pgtrace.save_interval` | `300` | sighup | 0-86400 | Seconds between background saves (0 = only at shutdown) |

Shared memory for query text is `2 x max_queries x max_query_text_len` bytes: about 10 MB at defaults, about 1.6 GB at both maximums. Size these accordingly.

## Overhead

Measured with `bench/overhead.sh` (`pgbench -S -c 8 -j 4 -T 60`, scale 20, interleaved runs after warm-up), read-only pgbench slows by **roughly 3–8%** with PgTrace loaded:

| Run | Without | With | Difference |
|---|---|---|---|
| v0.4, 5 runs, 8-core 14 GB shared machine | 52,909 TPS | 51,405 TPS | 2.8% |
| v0.5, 3 runs, same script, faster host | 76,408 TPS | 69,967 TPS | 8.4% |

Run-to-run spread is large (about 14% in the first measurement), and the faster the host, the bigger the relative cost of the per-query work (an exclusive lock on the stats table for every query). Our target is under 5%; cutting the per-query cost is on the roadmap. Measure on your own hardware before relying on either number. Reproduce:

```bash
RUNS=5 bench/overhead.sh   # requires docker; RUNS=5 matches the measurement above (script default is 3)
```

## Tests

A `pg_regress` suite plus a concurrent `pgbench` check run on PostgreSQL 15, 16, 17 and 18 in CI. Locally: `test/run.sh 16` (needs docker).

## Limitations

- Statistics survive clean restarts and crash recovery only as of the last save (up to `pgtrace.save_interval` seconds old after a crash). Slow-query, audit and error buffers are not persisted.
- The same applies to the known-query set: after a crash, queries first seen since the last save are reported as new again.
- A `pgtrace_reset()` or `pgtrace_reset_known()` done after the last save is undone by a crash, because the earlier file is loaded.
- When the known-query set is full (`known_dropped > 0`), unremembered queries keep showing as new.
- `pgtrace_failing_queries` holds at most 1000 (query, SQLSTATE) pairs; new pairs beyond that are not recorded (counts for pairs already held keep going up).
- Errors outside execution (parse, plan) are not attributed to a query. If a PL/pgSQL `EXCEPTION` block propagates an unmatched error, the failing statement and its caller can both record it.
- `query` is empty when `compute_query_id = off`, or when the text was evicted from the per-backend cache (256 statements) for plans run without re-parsing.
- The anomaly flag compares against a single global baseline; per-query baselines are planned.
- The audit buffer is bounded and in memory. It is not a compliance audit log; use pgaudit for that.
- Parallel workers are not counted separately: one call per statement.

## Project files

[ROADMAP](docs/ROADMAP.md), [CHANGELOG](CHANGELOG.md), [CONTRIBUTING](CONTRIBUTING.md), [SECURITY](SECURITY.md), [CODE_OF_CONDUCT](CODE_OF_CONDUCT.md), [LICENSE](LICENSE) (MIT).
