SELECT pgtrace_reset();
CREATE TABLE s AS SELECT g AS id FROM generate_series(1, 1000) g;
SELECT id AS probe_scan FROM s WHERE id = 7;
\o /dev/null
SELECT id AS probe_all FROM s;
\o
SELECT scan_ratio >= 100 AS ok, is_anomalous FROM pgtrace_query_stats WHERE query ILIKE '%probe_scan%';
SELECT scan_ratio BETWEEN 0.99 AND 1.01 AS ok FROM pgtrace_query_stats WHERE query ILIKE '%probe_all%';

-- Parallel plan: the leader's node counts include the workers' tuples (all 20000 rows).
CREATE TABLE sp AS SELECT g AS id FROM generate_series(1, 20000) g;
ANALYZE sp;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
EXPLAIN (COSTS OFF) SELECT id AS probe_pscan FROM sp WHERE id = 7;
SELECT id AS probe_pscan FROM sp WHERE id = 7;
SELECT scan_ratio = 20000 AS ok FROM pgtrace_query_stats WHERE query ILIKE '%probe_pscan%';
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;
DROP TABLE s, sp;
