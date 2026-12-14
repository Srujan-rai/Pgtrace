SELECT pgtrace_reset();
-- Plain EXPLAIN plans but does not execute: nothing is recorded, and the EXPLAIN
-- text never becomes the stored text of the inner query.
EXPLAIN (COSTS OFF) SELECT 1::int8 AS probe_ex;
SELECT 1::int8 AS probe_ex;
SELECT calls, query FROM pgtrace_query_stats WHERE query ILIKE '%probe_ex%';
-- One audit event: the real SELECT, not the EXPLAIN.
SELECT count(*) AS audit_events FROM pgtrace_audit_events a
  JOIN pgtrace_query_stats q USING (fingerprint) WHERE q.query ILIKE '%probe_ex%';
-- EXPLAIN ANALYZE does execute the statement, so it counts as a call (2 with the
-- plain run). (Distinct casts: an alias alone does not change the queryId.)
-- (Plan output hidden: its row format differs on PG 18.)
\o /dev/null
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT 2::int2 AS probe_exa;
\o
SELECT 2::int2 AS probe_exa;
SELECT calls, query FROM pgtrace_query_stats WHERE query ILIKE '%probe_exa%';
-- EXPLAIN inside a DO block (nested utilities) is not recorded either.
DO $$ BEGIN EXECUTE 'EXPLAIN SELECT 5::float8 AS probe_ex_do'; END $$;
SELECT count(*) AS ex_do_rows FROM pgtrace_query_stats WHERE query ILIKE '%probe_ex_do%';
-- Statements run inside a utility (DO block) still get their own text.
DO $$ BEGIN PERFORM 'x'::text || 'y' AS probe_do_inner; END $$;
SELECT calls, query FROM pgtrace_query_stats WHERE query ILIKE '%probe_do_inner%';
