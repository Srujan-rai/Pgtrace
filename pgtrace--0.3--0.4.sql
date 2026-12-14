\echo Use "ALTER EXTENSION pgtrace UPDATE" to load this file. \quit

/* 0.4: append a "query" text column to the per-query, slow and failing views.
 * Views depend on the functions (and pgtrace_alien_queries on
 * pgtrace_internal_query_stats), so drop views first, then functions, then recreate
 * everything exactly as in pgtrace--0.4.sql. */

DROP VIEW pgtrace_metrics;
DROP VIEW pgtrace_alien_queries;
DROP VIEW pgtrace_query_stats;
DROP VIEW pgtrace_slow_queries;
DROP VIEW pgtrace_failing_queries;

DROP FUNCTION pgtrace_internal_metrics();
DROP FUNCTION pgtrace_internal_query_stats();
DROP FUNCTION pgtrace_internal_slow_queries();
DROP FUNCTION pgtrace_internal_failing_queries();

CREATE FUNCTION pgtrace_internal_metrics()
RETURNS TABLE (queries_total bigint, queries_failed bigint, slow_queries bigint,
               dropped_queries bigint)
AS 'MODULE_PATHNAME', 'pgtrace_internal_metrics'
LANGUAGE C STRICT;

CREATE VIEW pgtrace_metrics AS SELECT * FROM pgtrace_internal_metrics();

CREATE FUNCTION pgtrace_internal_query_stats()
RETURNS TABLE (
  fingerprint bigint,
  calls bigint,
  errors bigint,
  total_time_ms double precision,
  avg_time_ms double precision,
  max_time_ms double precision,
  first_seen timestamptz,
  last_seen timestamptz,
  is_new boolean,
  is_anomalous boolean,
  empty_app_count bigint,
  scan_ratio double precision,
  total_rows_returned bigint,
  last_app_name text,
  last_user text,
  last_database text,
  last_request_id text,
  p95_ms double precision,
  p99_ms double precision,
  query text
)
AS 'MODULE_PATHNAME', 'pgtrace_internal_query_stats'
LANGUAGE C STRICT;

CREATE VIEW pgtrace_query_stats AS
SELECT * FROM pgtrace_internal_query_stats()
ORDER BY total_time_ms DESC;

CREATE VIEW pgtrace_alien_queries AS
SELECT 
  fingerprint,
  calls,
  avg_time_ms,
  max_time_ms,
  is_new,
  is_anomalous,
  empty_app_count,
  scan_ratio,
  total_rows_returned,
  last_app_name,
  last_user,
  last_database,
  last_request_id,
  p95_ms,
  p99_ms,
  first_seen,
  last_seen,
  query
FROM pgtrace_internal_query_stats()
WHERE is_new OR is_anomalous
ORDER BY 
  is_new DESC,
  is_anomalous DESC,
  avg_time_ms DESC;

CREATE FUNCTION pgtrace_internal_slow_queries()
RETURNS TABLE (
  fingerprint bigint,
  duration_ms double precision,
  query_time timestamptz,
  application_name text,
  db_user text,
  rows_processed bigint,
  query text
)
AS 'MODULE_PATHNAME', 'pgtrace_internal_slow_queries'
LANGUAGE C STRICT;

CREATE VIEW pgtrace_slow_queries AS SELECT * FROM pgtrace_internal_slow_queries();

CREATE FUNCTION pgtrace_internal_failing_queries()
RETURNS TABLE (
  fingerprint bigint,
  error_code text,
  error_count bigint,
  last_error_at timestamptz,
  query text
)
AS 'MODULE_PATHNAME', 'pgtrace_internal_failing_queries'
LANGUAGE C STRICT;

CREATE VIEW pgtrace_failing_queries AS SELECT * FROM pgtrace_internal_failing_queries();

/* Access control: no PUBLIC access. Monitoring roles (pg_read_all_stats) may read the
 * views and call the readers; pgtrace_reset() stays superuser-only (no grant). Reading
 * a view needs both grants: SELECT on the view, and EXECUTE on the function it calls
 * (function privileges are checked against the caller, not the view owner). */
REVOKE ALL ON FUNCTION
  pgtrace_internal_metrics(), pgtrace_internal_latency(),
  pgtrace_internal_query_stats(), pgtrace_internal_slow_queries(),
  pgtrace_internal_failing_queries(), pgtrace_internal_audit_events(),
  pgtrace_query_count(), pgtrace_reset()
FROM PUBLIC;

REVOKE ALL ON
  pgtrace_metrics, pgtrace_latency_histogram, pgtrace_query_stats,
  pgtrace_alien_queries, pgtrace_slow_queries, pgtrace_failing_queries,
  pgtrace_audit_events
FROM PUBLIC;

GRANT SELECT ON
  pgtrace_metrics, pgtrace_latency_histogram, pgtrace_query_stats,
  pgtrace_alien_queries, pgtrace_slow_queries, pgtrace_failing_queries,
  pgtrace_audit_events
TO pg_read_all_stats;

GRANT EXECUTE ON FUNCTION
  pgtrace_internal_metrics(), pgtrace_internal_latency(),
  pgtrace_internal_query_stats(), pgtrace_internal_slow_queries(),
  pgtrace_internal_failing_queries(), pgtrace_internal_audit_events(),
  pgtrace_query_count()
TO pg_read_all_stats;
