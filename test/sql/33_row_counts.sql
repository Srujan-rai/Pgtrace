\pset format unaligned
CREATE TEMP TABLE row_probe AS SELECT g AS id FROM generate_series(1, 1000) g;
CREATE INDEX ON row_probe USING brin (id);
ANALYZE row_probe;
SELECT pgtrace_reset();

-- Closing a cursor reports all its fetches, even when the final fetch is empty.
BEGIN;
SET LOCAL pgtrace.request_id = 'row_count_cursor';
DECLARE row_cursor CURSOR FOR SELECT id FROM row_probe ORDER BY id LIMIT 7;
\o /dev/null
FETCH 3 FROM row_cursor;
FETCH ALL FROM row_cursor;
FETCH ALL FROM row_cursor;
\o
CLOSE row_cursor;
COMMIT;
SELECT calls, total_rows_returned, rows_affected
FROM pgtrace_query_stats JOIN pgtrace_audit_events USING (fingerprint)
WHERE last_request_id = 'row_count_cursor';

-- BRIN visits the whole range, including rows rejected by the index recheck.
SET enable_seqscan = off;
SELECT id AS recheck_probe FROM row_probe WHERE id = 17;
RESET enable_seqscan;
SELECT scan_ratio FROM pgtrace_query_stats WHERE query LIKE '%AS recheck_probe%';

MERGE INTO row_probe r USING (VALUES (17)) AS v(id) ON r.id = v.id
WHEN MATCHED THEN UPDATE SET id = r.id;
SELECT operation, rows_affected
FROM pgtrace_query_stats JOIN pgtrace_audit_events USING (fingerprint)
WHERE query LIKE 'MERGE INTO row_probe%';
