SELECT pgtrace_reset();
-- A statement_timeout cancel is recorded as 57014 against the cancelled statement.
SELECT pg_sleep(0) AS probe_cancel;
SET statement_timeout = '50ms';
SELECT pg_sleep(1) AS probe_cancel;
RESET statement_timeout;
SELECT 1 AS probe_cancel_after;
SELECT calls, errors FROM pgtrace_query_stats WHERE query ILIKE '%AS probe_cancel';
SELECT error_code, error_count FROM pgtrace_failing_queries WHERE query ILIKE '%AS probe_cancel';
SELECT calls FROM pgtrace_query_stats WHERE query ILIKE '%probe_cancel_after%';
