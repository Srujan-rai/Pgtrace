-- is_new comes from the known-query set, which pgtrace_reset() does not clear.
SELECT pgtrace_reset();
SELECT pgtrace_reset_known();
SELECT pgtrace_reset();
SELECT 4242 AS marker_known;
SELECT is_new FROM pgtrace_query_stats WHERE query LIKE '%marker_known%' AND query NOT LIKE '%pgtrace_query_stats%';
SELECT 4242 AS marker_known;
SELECT is_new, calls FROM pgtrace_query_stats WHERE query LIKE '%marker_known%' AND query NOT LIKE '%pgtrace_query_stats%';
-- reset clears stats but the query is still known
SELECT pgtrace_reset();
SELECT 4242 AS marker_known;
SELECT is_new, calls FROM pgtrace_query_stats WHERE query LIKE '%marker_known%' AND query NOT LIKE '%pgtrace_query_stats%';
-- resetting the known set makes it new again
SELECT pgtrace_reset_known();
SELECT pgtrace_reset();
SELECT 4242 AS marker_known;
SELECT is_new, calls FROM pgtrace_query_stats WHERE query LIKE '%marker_known%' AND query NOT LIKE '%pgtrace_query_stats%';
SELECT known_queries > 0 AS known_ok, evicted_queries = 0 AS evicted_ok FROM pgtrace_metrics;
-- a statement whose first execution fails is new too
SELECT pgtrace_reset_known();
SELECT pgtrace_reset();
SELECT 1/(g-g) AS err_marker_known FROM generate_series(1,1) g;
SELECT is_new, calls, errors FROM pgtrace_query_stats WHERE query LIKE '%err_marker_known%' AND query NOT LIKE '%pgtrace_query_stats%';
-- A repeated failure is known, just like a second successful execution.
\pset format unaligned
SELECT 1/(g-g) AS err_marker_known FROM generate_series(1,1) g;
SELECT is_new, calls, errors FROM pgtrace_query_stats WHERE query LIKE '%err_marker_known%' AND query NOT LIKE '%pgtrace_query_stats%';
SELECT known_dropped = 0 AS dropped_ok FROM pgtrace_metrics;
