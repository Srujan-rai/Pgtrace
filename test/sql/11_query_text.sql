SELECT pgtrace_reset();
SHOW pgtrace.max_queries;
SHOW pgtrace.max_query_text_len;
-- A long multibyte statement is truncated on a character boundary (the 14-byte
-- prefix 'SELECT $1 AS "' puts byte 1023 in the middle of an 'é').
SET client_min_messages = warning;
\set ECHO none
SELECT format('SELECT -1 AS %I', repeat('é', 1200)) \gexec
\set ECHO all
RESET client_min_messages;
SELECT octet_length(query) AS bytes,
       octet_length(query) <= 1023 AS fits,
       query IS NOT NULL AS ok,
       right(query, 1) = 'é' AS whole_char
FROM pgtrace_query_stats WHERE query LIKE 'SELECT $1 AS "é%';
-- The query column exists on the slow and failing views too.
SELECT count(*) >= 0 AS ok FROM pgtrace_slow_queries WHERE query IS NULL OR query IS NOT NULL;
SELECT count(*) >= 0 AS ok FROM pgtrace_failing_queries WHERE query IS NULL OR query IS NOT NULL;
SELECT count(*) >= 0 AS ok FROM pgtrace_alien_queries WHERE query IS NULL OR query IS NOT NULL;
