DROP EXTENSION pgtrace;
CREATE EXTENSION pgtrace VERSION '0.3';
ALTER EXTENSION pgtrace UPDATE TO '0.4';
SELECT extversion FROM pg_extension WHERE extname = 'pgtrace';
SELECT count(*) >= 0 AS ok FROM pgtrace_query_stats;
