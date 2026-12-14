SELECT pgtrace_reset();
-- Parallel workers must not record: one execution is one call, with its text.
CREATE TABLE par_t AS SELECT g AS id FROM generate_series(1, 10000) g;
ANALYZE par_t;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
SELECT pgtrace_reset();
SELECT count(*) AS probe_par FROM par_t;
SELECT calls, query <> '' AS has_text FROM pgtrace_query_stats WHERE query ILIKE '%probe_par%';
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;
DROP TABLE par_t;
