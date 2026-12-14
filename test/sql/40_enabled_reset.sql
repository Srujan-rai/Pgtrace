SELECT pgtrace_reset();
CREATE TABLE e2 AS SELECT 0 AS z;
-- pgtrace.enabled = off stops all recording: executor hooks, parse hook, error path.
SET pgtrace.enabled = off;
SELECT 1 AS probe_off;
SELECT 1/z AS probe_off_err FROM e2;
SET pgtrace.enabled = on;
SELECT count(*) AS off_stats FROM pgtrace_query_stats WHERE query ILIKE '%probe_off%';
SELECT count(*) AS off_failing FROM pgtrace_failing_queries WHERE query ILIKE '%probe_off%';
-- Things to clear.
SET pgtrace.slow_query_ms = 1;
SELECT pg_sleep(0.01) AS probe_slow;
SELECT 1/z AS probe_err FROM e2;
RESET pgtrace.slow_query_ms;
SELECT (SELECT count(*) FROM pgtrace_slow_queries) > 0 AS has_slow,
       (SELECT count(*) FROM pgtrace_failing_queries) > 0 AS has_failing,
       (SELECT count(*) FROM pgtrace_audit_events) > 0 AS has_audit,
       (SELECT queries_total FROM pgtrace_metrics) > 0 AS has_total,
       (SELECT queries_failed FROM pgtrace_metrics) > 0 AS has_failed,
       (SELECT sum(queries) FROM pgtrace_latency_histogram) > 0 AS has_latency;
SELECT pgtrace_reset();
-- The reset statement itself is recorded once it finishes, so counts are <= 1.
SELECT (SELECT count(*) FROM pgtrace_slow_queries) = 0 AS slow_empty,
       (SELECT count(*) FROM pgtrace_failing_queries) = 0 AS failing_empty,
       (SELECT count(*) FROM pgtrace_audit_events) <= 1 AS audit_empty,
       (SELECT queries_total FROM pgtrace_metrics) <= 1 AS total_reset,
       (SELECT queries_failed FROM pgtrace_metrics) = 0 AS failed_reset,
       (SELECT slow_queries FROM pgtrace_metrics) = 0 AS slow_reset,
       (SELECT dropped_queries FROM pgtrace_metrics) = 0 AS dropped_reset,
       (SELECT evicted_queries FROM pgtrace_metrics) = 0 AS evicted_reset,
       (SELECT sum(queries) FROM pgtrace_latency_histogram) <= 1 AS latency_reset,
       (SELECT count(*) FROM pgtrace_query_stats) <= 2 AS stats_reset;
DROP TABLE e2;
