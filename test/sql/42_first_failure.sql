SELECT pgtrace_reset();
-- A statement whose very first execution fails still gets an entry (calls = 0).
CREATE TABLE ff1 AS SELECT 0 AS z;
SELECT 1/z AS probe_firstfail FROM ff1;
SELECT calls, errors, query <> '' AS has_text FROM pgtrace_query_stats WHERE query ILIKE '%probe_firstfail%';
SELECT error_code, error_count FROM pgtrace_failing_queries WHERE query ILIKE '%probe_firstfail%';
-- A later success on the same statement counts as a call and keeps the error.
UPDATE ff1 SET z = 1;
SELECT 1/z AS probe_firstfail FROM ff1;
SELECT calls, errors FROM pgtrace_query_stats WHERE query ILIKE '%probe_firstfail%';
DROP TABLE ff1;
