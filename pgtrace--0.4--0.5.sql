\echo Use "ALTER EXTENSION pgtrace UPDATE" to load this file. \quit

/* 0.5: pgtrace_metrics gains evicted_queries, known_queries and
 * known_dropped; new superuser-only
 * pgtrace_reset_known(). The view depends on the function, so drop the view first,
 * then recreate both exactly as in pgtrace--0.5.sql, including privileges. */

DROP VIEW pgtrace_metrics;
DROP FUNCTION pgtrace_internal_metrics();

CREATE FUNCTION pgtrace_internal_metrics()
RETURNS TABLE (queries_total bigint, queries_failed bigint, slow_queries bigint,
               dropped_queries bigint, evicted_queries bigint, known_queries bigint,
               known_dropped bigint)
AS 'MODULE_PATHNAME', 'pgtrace_internal_metrics'
LANGUAGE C STRICT;

CREATE VIEW pgtrace_metrics AS SELECT * FROM pgtrace_internal_metrics();

CREATE FUNCTION pgtrace_reset_known()
RETURNS void
AS 'MODULE_PATHNAME', 'pgtrace_reset_known'
LANGUAGE C STRICT;

REVOKE ALL ON FUNCTION pgtrace_internal_metrics(), pgtrace_reset_known() FROM PUBLIC;
REVOKE ALL ON pgtrace_metrics FROM PUBLIC;
GRANT SELECT ON pgtrace_metrics TO pg_read_all_stats;
GRANT EXECUTE ON FUNCTION pgtrace_internal_metrics() TO pg_read_all_stats;
