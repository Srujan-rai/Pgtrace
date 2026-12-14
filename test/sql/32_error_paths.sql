SELECT pgtrace_reset();
-- A: an error caught inside a loop body must not hide a later error of the loop's own query.
CREATE TABLE zt AS SELECT 0 AS z;
-- The loop cursor fetches 10 rows at a time, so the failing row (15) is in a later fetch,
-- after the body has already caught errors of its own.
CREATE FUNCTION probe_loop_fn(off int) RETURNS void LANGUAGE plpgsql AS $$
DECLARE r record;
BEGIN
    FOR r IN SELECT 1/(g-off) AS probe_loop FROM generate_series(1, 30) g LOOP
        BEGIN
            PERFORM 1/z FROM zt;
        EXCEPTION WHEN others THEN NULL;
        END;
    END LOOP;
END $$;
-- A statement is attributed only once it has completed successfully at least once.
SELECT probe_loop_fn(100);
SELECT probe_loop_fn(15);
SELECT error_code, error_count >= 1 AS recorded FROM pgtrace_failing_queries
 WHERE query ILIKE '%probe_loop%' AND error_code = '22012';

-- B: an error raised while ExecutorFinish fires AFTER triggers is attributed to the INSERT.
CREATE TABLE fin_t (id int);
CREATE FUNCTION fin_trg() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN RAISE EXCEPTION 'boom' USING ERRCODE = 'P0001'; END $$;
CREATE TRIGGER fin_trg AFTER INSERT ON fin_t FOR EACH ROW EXECUTE FUNCTION fin_trg();
ALTER TABLE fin_t DISABLE TRIGGER fin_trg;
INSERT INTO fin_t SELECT 1 AS probe_fin;
ALTER TABLE fin_t ENABLE TRIGGER fin_trg;
INSERT INTO fin_t SELECT 1 AS probe_fin;
SELECT error_code, error_count >= 1 AS recorded FROM pgtrace_failing_queries
 WHERE query ILIKE '%probe_fin%' AND query ILIKE 'INSERT%';
DROP TABLE fin_t;
DROP FUNCTION fin_trg();
DROP FUNCTION probe_loop_fn(int);
DROP TABLE zt;

-- C: an error caught inside a function called from the select list, then a later error of
-- the outer statement within the same ExecutorRun call (no new hook entry in between).
CREATE TABLE zt2 AS SELECT 0 AS z;
CREATE FUNCTION probe_sub_fn(x int) RETURNS int LANGUAGE plpgsql AS $$
BEGIN
    IF x = 1 THEN PERFORM 1/z FROM zt2; END IF;
    RETURN x;
EXCEPTION WHEN others THEN RETURN 0;
END $$;
SELECT probe_sub_fn(g) AS probe_sub, 1/(g-100) FROM generate_series(1, 5) g;
SELECT probe_sub_fn(g) AS probe_sub, 1/(g-3) FROM generate_series(1, 5) g;
SELECT error_code, error_count >= 1 AS recorded FROM pgtrace_failing_queries
 WHERE query ILIKE '%probe_sub%' AND error_code = '22012';
DROP FUNCTION probe_sub_fn(int);
DROP TABLE zt2;
