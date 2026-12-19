-- Fill the 1000-entry known set using distinct pairs of column references.
\set ECHO none
\o /dev/null
SELECT pgtrace_reset_known();
SELECT format('CREATE TEMP TABLE known_fill (%s)', string_agg(format('c%s int', i), ', '))
FROM generate_series(1, 32) i \gexec
SELECT format('SELECT c%s, c%s FROM known_fill', i, j)
FROM generate_series(1, 32) i, generate_series(1, 32) j \gexec
\o
\pset format unaligned
\pset tuples_only on
\set ECHO all
-- Keep the reset and the checks from adding misses of their own.
SET pgtrace.enabled = off;
SELECT known_queries = 1000 AND known_dropped > 0 FROM pgtrace_metrics;
SELECT pgtrace_reset() IS NOT NULL;
SELECT known_queries = 1000 AND known_dropped = 0 FROM pgtrace_metrics;
SELECT pgtrace_reset_known() IS NOT NULL;
RESET pgtrace.enabled;
