SELECT pgtrace_reset();
-- Literal values never reach the stored query text. Aliases are not part of the
-- queryId, so each probe gets a distinct cast to keep it in its own entry.
SELECT $$s3cret_a$$::text AS probe_r1;
SELECT $t$s3cret_b$t$::varchar AS probe_r2;
SELECT E'x\'s3cret_c'::bpchar AS probe_r3;
SELECT 1e10 AS probe_r4;
-- 0x1F and 1_000 are PG16+ syntax; on 15 run the equivalent plain literals so the
-- output is identical.
\set ECHO none
SELECT CASE WHEN current_setting('server_version_num')::int >= 160000
            THEN 'SELECT 0x1F::int2 AS probe_r5' ELSE 'SELECT 31::int2 AS probe_r5' END \gexec
SELECT CASE WHEN current_setting('server_version_num')::int >= 160000
            THEN 'SELECT 1_000::int8 AS probe_r6' ELSE 'SELECT 1000::int8 AS probe_r6' END \gexec
\set ECHO all
SELECT count(*) AS probes FROM pgtrace_query_stats WHERE query ~ 'probe_r[1-6]';
SELECT NOT EXISTS (SELECT 1 FROM pgtrace_query_stats
                   WHERE query ~ 's3cret|1e10|0x1F|1_000') AS redacted;
SELECT query FROM pgtrace_query_stats WHERE query ~ 'probe_r[1-6]' ORDER BY query;
-- Statements differing only by a comment share one entry (queryId identity).
SELECT 1::float4 AS probe_c /* c1 */;
SELECT 1::float4 AS probe_c /* c2 */;
SELECT calls, query FROM pgtrace_query_stats WHERE query ILIKE '%probe_c%';
-- Each statement of a multi-statement string stores only its own text.
SELECT 1::oid AS probe_x \; SELECT 2::float8 AS probe_y;
SELECT query FROM pgtrace_query_stats
WHERE query ILIKE '%probe_x%' OR query ILIKE '%probe_y%' ORDER BY query;
