-- With the stats table full, a never-seen statement whose first execution fails
-- evicts one entry (no allocation on the error path) and gets a row with is_new.
CREATE TABLE ef1 AS SELECT 0 AS z;
SELECT pgtrace_reset();
SELECT pgtrace_reset_known();
-- Fill the table to exactly max_queries (200) with structurally distinct statements.
DO $$
DECLARE n int := 0;
BEGIN
    WHILE pgtrace_query_count() < 200 LOOP
        n := n + 1;
        EXECUTE 'SELECT ' || repeat('1, ', n - 1) || '1';
    END LOOP;
END $$;
SELECT 1/z AS probe_errfull FROM ef1;
SELECT s.is_new, s.calls, s.errors, m.evicted_queries > 0 AS evicted, m.dropped_queries
FROM pgtrace_query_stats s, pgtrace_metrics m WHERE s.query ILIKE '%probe_errfull%';
DROP TABLE ef1;
