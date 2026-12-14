SELECT pgtrace_reset();
-- Executor errors are attributed to the failing statement. Divide by a table column:
-- 1/0 on constants is folded at plan time, before any executor hook runs.
SELECT queries_failed AS failed_before FROM pgtrace_metrics \gset
CREATE TABLE e1 AS SELECT 1 AS z;
SELECT 1/z AS probe_err FROM e1;
UPDATE e1 SET z = 0;
SELECT 1/z AS probe_err FROM e1;
-- 40 more: more failures than the old fixed 32-deep executor stack could absorb.
SELECT 'SELECT 1/z AS probe_err FROM e1' FROM generate_series(1, 40) \gexec
-- Not "SELECT 1 AS ...": on PG 18 that shares a queryId with CREATE TABLE e1 AS SELECT 1.
SELECT count(*) AS probe_after FROM e1;
SELECT calls FROM pgtrace_query_stats WHERE query ILIKE '%probe_after%';
SELECT calls, errors FROM pgtrace_query_stats WHERE query ILIKE '%probe_err%';
SELECT error_code, error_count FROM pgtrace_failing_queries WHERE query ILIKE '%probe_err%';
SELECT queries_failed - :failed_before AS failed FROM pgtrace_metrics;
DROP TABLE e1;
