DROP EXTENSION pgtrace;
CREATE EXTENSION pgtrace VERSION '0.3';
ALTER EXTENSION pgtrace UPDATE TO '0.4';
ALTER EXTENSION pgtrace UPDATE TO '0.5';
SELECT extversion FROM pg_extension WHERE extname = 'pgtrace';
SELECT count(*) >= 0 AS ok FROM pgtrace_query_stats;
SELECT count(*) AS views, count(*) FILTER (WHERE has_table_privilege('public', oid, 'SELECT')) AS public_views,
       count(*) FILTER (WHERE has_table_privilege('pg_read_all_stats', oid, 'SELECT')) AS stats_views
  FROM pg_class WHERE relname LIKE 'pgtrace\_%' AND relkind = 'v';
SELECT count(*) AS funcs, count(*) FILTER (WHERE has_function_privilege('public', oid, 'EXECUTE')) AS public_funcs,
       count(*) FILTER (WHERE has_function_privilege('pg_read_all_stats', oid, 'EXECUTE')) AS stats_funcs
  FROM pg_proc WHERE proname LIKE 'pgtrace\_%' AND pronamespace = 'public'::regnamespace;
