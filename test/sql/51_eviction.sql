-- A full table evicts the least-used entries instead of dropping new queries.
-- Fillers "SELECT 1, ..., 1 FROM ev_tJ" (1..20 items x 20 tables) each have their own
-- queryId and a short text, so the statement can be rebuilt from its stored text.
\set ECHO none
\o /dev/null
SELECT format('CREATE TABLE ev_t%s ()', j) FROM generate_series(1, 20) j \gexec
\o
\set ECHO all
SELECT pgtrace_reset();
-- Warm up every statement used after the fill (twice, so calls >= 2): those entries
-- outlive the calls = 1 fillers, so the checks below cause no evictions themselves.
\set ECHO none
\o /dev/null
SELECT 0 AS ev0, 0 AS c0 \gset
SELECT pgtrace_query_count() <= 200 AS count_ok, evicted_queries > 0 AS evicted_ok, dropped_queries = 0 AS dropped_ok FROM pgtrace_metrics;
SELECT calls FROM pgtrace_query_stats WHERE query LIKE '%hot_query%' AND query NOT LIKE '%pgtrace_query_stats%';
SELECT (SELECT count(*) FROM pgtrace_query_stats) = pgtrace_query_count() AS consistent;
SELECT evicted_queries AS ev0, pgtrace_query_count() AS c0 FROM pgtrace_metrics \gset
SELECT 'SELECT ' || repeat('1, ', n - 1) || '1 FROM ' || t FROM (SELECT length(query) - length(replace(query, '$', '')) AS n, substring(query FROM 'ev_t[0-9]+$') AS t FROM pgtrace_query_stats WHERE query ~ '^SELECT \$1(, \$[0-9]+)* FROM ev_t[0-9]+$') s \gexec
SELECT evicted_queries = :ev0 AS no_new_evictions, pgtrace_query_count() = :c0 AS count_same FROM pgtrace_metrics;
SELECT count(*) > 0 AS has_fillers, count(*) FILTER (WHERE calls < 2) = 0 AS all_found FROM pgtrace_query_stats WHERE query ~ '^SELECT \$1(, \$[0-9]+)* FROM ev_t[0-9]+$';
SELECT count(*) AS present FROM pgtrace_query_stats WHERE query = 'SELECT $1 FROM ev_t1';
SELECT is_new, calls FROM pgtrace_query_stats WHERE query = 'SELECT $1 FROM ev_t1';
SELECT pgtrace_query_count() <= 200 AS count_ok, evicted_queries > 0 AS evicted_ok, dropped_queries = 0 AS dropped_ok FROM pgtrace_metrics;
SELECT calls FROM pgtrace_query_stats WHERE query LIKE '%hot_query%' AND query NOT LIKE '%pgtrace_query_stats%';
SELECT (SELECT count(*) FROM pgtrace_query_stats) = pgtrace_query_count() AS consistent;
SELECT evicted_queries AS ev0, pgtrace_query_count() AS c0 FROM pgtrace_metrics \gset
SELECT 'SELECT ' || repeat('1, ', n - 1) || '1 FROM ' || t FROM (SELECT length(query) - length(replace(query, '$', '')) AS n, substring(query FROM 'ev_t[0-9]+$') AS t FROM pgtrace_query_stats WHERE query ~ '^SELECT \$1(, \$[0-9]+)* FROM ev_t[0-9]+$') s \gexec
SELECT evicted_queries = :ev0 AS no_new_evictions, pgtrace_query_count() = :c0 AS count_same FROM pgtrace_metrics;
SELECT count(*) > 0 AS has_fillers, count(*) FILTER (WHERE calls < 2) = 0 AS all_found FROM pgtrace_query_stats WHERE query ~ '^SELECT \$1(, \$[0-9]+)* FROM ev_t[0-9]+$';
SELECT count(*) AS present FROM pgtrace_query_stats WHERE query = 'SELECT $1 FROM ev_t1';
SELECT is_new, calls FROM pgtrace_query_stats WHERE query = 'SELECT $1 FROM ev_t1';
-- Hot query: 50 calls.
SELECT 'SELECT now() AS hot_query' FROM generate_series(1, 50) \gexec
-- 400 distinct fillers, one call each, against 200 entries.
SELECT 'SELECT ' || repeat('1, ', k - 1) || '1 FROM ev_t' || j FROM generate_series(1, 20) j, generate_series(1, 20) k ORDER BY j, k \gexec
\o
\set ECHO all
SELECT pgtrace_query_count() <= 200 AS count_ok, evicted_queries > 0 AS evicted_ok, dropped_queries = 0 AS dropped_ok FROM pgtrace_metrics;
SELECT calls FROM pgtrace_query_stats WHERE query LIKE '%hot_query%' AND query NOT LIKE '%pgtrace_query_stats%';
SELECT (SELECT count(*) FROM pgtrace_query_stats) = pgtrace_query_count() AS consistent;
-- Every surviving entry is still findable after backward-shift deletions: running all
-- surviving fillers again creates no entry and evicts nothing.
SELECT evicted_queries AS ev0, pgtrace_query_count() AS c0 FROM pgtrace_metrics \gset
\set ECHO none
\o /dev/null
SELECT 'SELECT ' || repeat('1, ', n - 1) || '1 FROM ' || t FROM (SELECT length(query) - length(replace(query, '$', '')) AS n, substring(query FROM 'ev_t[0-9]+$') AS t FROM pgtrace_query_stats WHERE query ~ '^SELECT \$1(, \$[0-9]+)* FROM ev_t[0-9]+$') s \gexec
\o
\set ECHO all
SELECT evicted_queries = :ev0 AS no_new_evictions, pgtrace_query_count() = :c0 AS count_same FROM pgtrace_metrics;
SELECT count(*) > 0 AS has_fillers, count(*) FILTER (WHERE calls < 2) = 0 AS all_found FROM pgtrace_query_stats WHERE query ~ '^SELECT \$1(, \$[0-9]+)* FROM ev_t[0-9]+$';
-- The first filler was evicted; running it again recreates it, not new (still known).
SELECT count(*) AS present FROM pgtrace_query_stats WHERE query = 'SELECT $1 FROM ev_t1';
SELECT 1 FROM ev_t1;
SELECT is_new, calls FROM pgtrace_query_stats WHERE query = 'SELECT $1 FROM ev_t1';
\set ECHO none
\o /dev/null
SELECT format('DROP TABLE ev_t%s', j) FROM generate_series(1, 20) j \gexec
\o
\set ECHO all
