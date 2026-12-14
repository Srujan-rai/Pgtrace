CREATE EXTENSION pgtrace;
SELECT pgtrace_reset();
SELECT extversion FROM pg_extension WHERE extname = 'pgtrace';
SELECT count(*) >= 0 AS ok FROM pgtrace_query_stats;
SELECT count(*) >= 0 AS ok FROM pgtrace_alien_queries;
SELECT count(*) >= 0 AS ok FROM pgtrace_slow_queries;
SELECT count(*) >= 0 AS ok FROM pgtrace_failing_queries;
SELECT count(*) >= 0 AS ok FROM pgtrace_audit_events;
SELECT count(*) = 1 AS ok FROM pgtrace_metrics;
SELECT count(*) = 6 AS ok FROM pgtrace_latency_histogram;
-- Privileges are the same on a fresh 0.4 and after upgrading from 0.3.
SELECT count(*) AS views, count(*) FILTER (WHERE has_table_privilege('public', oid, 'SELECT')) AS public_views,
       count(*) FILTER (WHERE has_table_privilege('pg_read_all_stats', oid, 'SELECT')) AS stats_views
  FROM pg_class WHERE relname LIKE 'pgtrace\_%' AND relkind = 'v';
SELECT count(*) AS funcs, count(*) FILTER (WHERE has_function_privilege('public', oid, 'EXECUTE')) AS public_funcs,
       count(*) FILTER (WHERE has_function_privilege('pg_read_all_stats', oid, 'EXECUTE')) AS stats_funcs
  FROM pg_proc WHERE proname LIKE 'pgtrace\_%' AND pronamespace = 'public'::regnamespace;
