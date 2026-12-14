SELECT pgtrace_reset();
-- Nested executors (PL/pgSQL) are each recorded once, with their own timing.
CREATE TABLE n1 AS SELECT 1 AS z;
CREATE FUNCTION nest_f() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  FOR i IN 1..3 LOOP
    PERFORM z AS probe_inner FROM n1;
  END LOOP;
  RETURN 1;
END $$;
SELECT nest_f() AS probe_outer;
SELECT calls FROM pgtrace_query_stats WHERE query ILIKE '%probe_inner%';
SELECT calls, total_time_ms > 0 AS timed FROM pgtrace_query_stats WHERE query ILIKE '%probe_outer%';
-- An error in a nested statement is attributed to that statement only, not again
-- to the statement that called it.
CREATE FUNCTION nest_g(d int) RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  PERFORM z / d AS probe_ginner FROM n1;
  RETURN 1;
END $$;
SELECT nest_g(1) AS probe_gouter;
SELECT nest_g(0) AS probe_gouter;
SELECT calls, errors FROM pgtrace_query_stats WHERE query ILIKE '%probe_ginner%';
SELECT calls, errors FROM pgtrace_query_stats WHERE query ILIKE '%probe_gouter%';
SELECT error_code, error_count FROM pgtrace_failing_queries WHERE query ILIKE '%probe_g%';
-- An error caught by a PL/pgSQL EXCEPTION block still counts for the inner statement;
-- the caller succeeds. (% rather than /: an alias alone does not change the queryId.)
CREATE FUNCTION nest_h(d int) RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  PERFORM z % d AS probe_hinner FROM n1;
  RETURN 1;
EXCEPTION WHEN division_by_zero THEN
  RETURN 0;
END $$;
SELECT nest_h(1) AS probe_houter;
SELECT nest_h(0) AS probe_houter;
SELECT calls, errors FROM pgtrace_query_stats WHERE query ILIKE '%probe_hinner%';
SELECT calls, errors FROM pgtrace_query_stats WHERE query ILIKE '%probe_houter%';
SELECT error_code, error_count FROM pgtrace_failing_queries WHERE query ILIKE '%probe_h%';
DROP FUNCTION nest_f();
DROP FUNCTION nest_g(int);
DROP FUNCTION nest_h(int);
DROP TABLE n1;
