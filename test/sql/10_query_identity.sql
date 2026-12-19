SELECT pgtrace_reset();
-- Same statement shape with different literals shares one entry (queryId).
SELECT 1 AS probe_a WHERE 1 = 1;
SELECT 1 AS probe_a WHERE 2 = 2;
SELECT calls, query FROM pgtrace_query_stats WHERE query ILIKE '%probe_a%';
-- Prepared statement executions share one entry.
PREPARE p(int) AS SELECT $1 AS probe_b;
EXECUTE p(1);
EXECUTE p(2);
SELECT calls, query FROM pgtrace_query_stats WHERE query ILIKE '%probe_b%';
DEALLOCATE p;
-- Digits inside identifiers are kept.
CREATE TABLE t1 (c1 int);
INSERT INTO t1 VALUES (1);
SELECT c1 FROM t1;
SELECT query FROM pgtrace_query_stats WHERE query ILIKE '%from t1%';
DROP TABLE t1;
-- With queryId disabled, case-sensitive quoted names still distinguish queries.
SET compute_query_id = off;
CREATE TEMP TABLE fallback_identifiers ("Stock""Code" integer, "stock""code" integer);
SET application_name = 'quoted_identifiers';
SELECT count("Stock""Code") FROM fallback_identifiers \gset
SELECT count("stock""code") FROM fallback_identifiers \gset
RESET application_name;
RESET compute_query_id;
\pset format unaligned
SELECT count(*) AS entries, sum(calls) AS calls
FROM pgtrace_query_stats WHERE last_app_name = 'quoted_identifiers';
