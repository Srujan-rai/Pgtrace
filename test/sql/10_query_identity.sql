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
