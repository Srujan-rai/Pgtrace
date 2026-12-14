SELECT pgtrace_reset();
-- 300 structurally distinct statements (1..300 select-list items) against 200 slots.
\set ECHO none
\o /dev/null
SELECT 'SELECT ' || repeat('1, ', g - 1) || '1' FROM generate_series(1, 300) g \gexec
\o
\set ECHO all
-- A full table evicts on the normal path; nothing is dropped.
SELECT evicted_queries > 0 AS evicted, dropped_queries = 0 AS none_dropped FROM pgtrace_metrics;
SELECT pgtrace_query_count() <= 200 AS ok;
SELECT pgtrace_reset();
SELECT 1 AS probe_post_reset;
SELECT calls FROM pgtrace_query_stats WHERE query ILIKE '%probe_post_reset%';
SELECT dropped_queries, evicted_queries FROM pgtrace_metrics;
