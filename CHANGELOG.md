# Changelog

All notable changes to this project will be documented in this file.

## Unreleased

- Cursor row totals and audit events now include earlier fetches. Scan ratios include rows rejected during index rechecks, and audit events identify `MERGE`.
- A repeated failed query clears `is_new` once its fingerprint is known. `pgtrace_reset()` clears `known_dropped` and keeps the known fingerprints.
- With `compute_query_id = off`, fallback fingerprints preserve case and whitespace in quoted identifiers. Statements affected by this correction can acquire a new fingerprint after upgrading.
- Repeated executions reuse cached query text and lock addresses. Normalizing a statement in a SQL batch scans only that statement, and the saver allocates snapshot buffers according to the number of live entries.

## [0.5.0] - 2026-12-15

### Added

- Persistence: query stats and the known-query set are saved to `pg_stat/pgtrace.stat` at shutdown and periodically by the "pgtrace saver" background worker, and loaded at startup and after crash recovery. Literal values are never written.
- GUCs `pgtrace.save` (default on), `pgtrace.save_interval` (default 300 s, 0 = shutdown only) and `pgtrace.max_known_queries` (default 50000).
- Known-query set: `is_new` now means never executed before on this server and survives `pgtrace_reset()`, eviction and restarts. New superuser-only `pgtrace_reset_known()`.
- `pgtrace_metrics` columns `evicted_queries`, `known_queries`, `known_dropped`.
- Upgrade script `pgtrace--0.4--0.5.sql`.

### Changed

- When the table is full, the least-used entries (about 5%, lowest calls, ties oldest) are evicted instead of dropping new queries. A query whose first execution fails with a full table evicts one entry, so it still gets a row; `dropped_queries` stays 0.
- `pgtrace_reset()` no longer clears the known-query set.
- Uses one background worker slot (`max_worker_processes`).
- README overhead section now reports both measurements (2.8% and 8.4%) instead of claiming under 5%; reducing per-query cost is on the roadmap.

## [0.4.0] - 2026-12-14

### Fixed

- Global metrics LWLock was never initialized, so concurrent sessions could hang; covered by a concurrent pgbench check in CI.
- Errors are now recorded where they happen in the executor (Run/Finish), including cancels and errors caught by PL/pgSQL `EXCEPTION` blocks, independent of `log_min_messages`. A statement failing on its first execution gets an entry (`calls = 0`, `errors = 1`).
- SQLSTATE display was reversed.
- Timing is sub-millisecond (was rounded to whole milliseconds).
- Parallel workers are skipped (one call per statement).
- `scan_ratio` is real: rows examined by scan nodes including filtered rows / rows returned, parallel-aware.
- Baseline computation is O(1).
- `pgtrace.enabled = off` stops all recording; `pgtrace_reset()` clears everything.
- Plain `EXPLAIN` (without `ANALYZE`) is no longer recorded as an execution (it inflated `calls`, skewed averages and percentiles with 0 ms samples, and wrote audit events); `EXPLAIN ANALYZE` still counts. The `EXPLAIN ...` text no longer becomes the stored text of the explained query.
- `last_request_id`, `last_app_name`, `last_user` and `last_database` are cut on a character boundary; a long multibyte `pgtrace.request_id` could store invalid UTF-8 and make the views fail for clients using another `client_encoding`. User name fields widened to `NAMEDATALEN`.

### Added

- Query text (`query` column on `pgtrace_query_stats`, `pgtrace_alien_queries`, `pgtrace_slow_queries`, `pgtrace_failing_queries`), pg_stat_statements style, without literal values.
- GUCs `pgtrace.max_queries` (default 5000) and `pgtrace.max_query_text_len` (default 1024).
- `dropped_queries` on `pgtrace_metrics`: executions (and errors) of statements not tracked because the table was full.
- Upgrade script `pgtrace--0.3--0.4.sql`.
- pg_regress suite and concurrency check; CI matrix PostgreSQL 15-18.
- Docker quickstart (`docker compose up`) and overhead benchmark (`bench/overhead.sh`).
- `docs/ROADMAP.md`, `META.json` for PGXN.

### Changed

- Query identity is the Postgres `queryId`; with `compute_query_id = off` a fallback hash is used and text is empty.

### Breaking

- `fingerprint` values now equal the Postgres `queryId` (joinable with `pg_stat_statements.queryid`) and differ from earlier versions.
- Views and functions are no longer visible to `PUBLIC` (see Security).

### Security

- All functions and views are revoked from `PUBLIC`; `pg_read_all_stats` members can read the views; `pgtrace_reset()` is superuser only.
- Literal values from SQL are never stored.

## [0.3.0] - 2026-02-09

### Added

- **Alien/Shadow Query Detection**: Proactive intelligence for suspicious queries
  - `is_new` flag: Detects first-time-seen query fingerprints (potential intrusion)
  - `is_anomalous` flag: Flags latency (3× baseline) or high scan ratios (>100:1)
  - `empty_app_count`: Tracks queries without application_name (suspicious pattern)
  - `scan_ratio`: Rows scanned / rows returned (efficiency metric)
  - `total_rows_returned`: Cumulative rows returned for efficiency analysis
  - New view `pgtrace_alien_queries`: Query `WHERE is_new OR is_anomalous`
- **Rows Scanned vs Returned (Optimization Gold)**
  - Tracks actual rows examined vs returned using executor instrumentation
  - Identifies bad index usage (scan_ratio > 10)
  - Identifies inefficient filters (scan_ratio > 50)
  - Identifies full table scans (scan_ratio > 100)
  - Uses plan state instrumentation for accurate scan accounting
- **Context Propagation (Production Grade)**
  - Captures application_name, user, database, and optional request_id
  - New GUC: `pgtrace.request_id`
- **Per-Query Percentiles**
  - Per-fingerprint latency samples for p95/p99 tail latency detection
- **Structured Audit Events (Optional V2.5)**
  - Operation type, user, database, rows affected, duration
  - Bounded shared memory audit buffer
- **Extended `pgtrace_query_stats` view**: 13 columns including alien detection flags
- **Baseline latency calculation**: Dynamic baseline for 3× anomaly threshold
- **Upgrade path**: `pgtrace--0.2--0.3.sql` for seamless v0.2 → v0.3 migration

### Technical

- `QueryStats` structure expanded with alien detection fields
- `pgtrace_hash_record()` signature updated: now accepts app_name, rows_scanned, rows_returned
- `pgtrace_hash_get_baseline_latency()`: Computes mean average latency across all queries
- Lock optimization: Baseline computed before exclusive lock to prevent deadlock
- Double precision for scan ratio calculations
- Executor instrumentation extraction for accurate row counting
- Per-query latency sample ring buffer for percentile calculations

## [0.2.0] - 2026-02-08

### Added

- **Per-query fingerprinting**: Track individual query performance with 64-bit hash fingerprints
- **Query normalization**: Strip literals and normalize whitespace for accurate deduplication
- **New view `pgtrace_query_stats`**: Per-query metrics (8 columns)
- **Slow query ring buffer**: Fixed-size circular buffer (1000 entries)
- **Error tracking (experimental)**: Infrastructure for capturing query failures
- **Shared memory hash tables** with concurrent lock-protected access
- **Upgrade path**: `pgtrace--0.1--0.2.sql`
- **New function `pgtrace_query_count()`**: Returns count of tracked unique queries

### Technical

- FNV-1a 64-bit hash algorithm
- Fixed-size circular buffer for slow queries
- All shared memory structures protected by LWLock

## [0.1.0] - 2026-01-XX

- Global query metrics tracking
- Latency histogram (6 buckets)
- GUCs: `pgtrace.enabled`, `pgtrace.slow_query_ms`
