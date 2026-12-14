SELECT pgtrace_reset();
-- Parsing without executing must not use shared table slots (max_queries = 200 here).
-- Each statement has a different number of terms, so each has its own queryId
-- (the alias comes first so it survives text truncation).
\set ECHO none
SELECT format('PREPARE pp%s AS SELECT 0 AS probe_pp%s, %s',
              g, g, array_to_string(array_fill(1, ARRAY[g]), ' + '))
FROM generate_series(1, 300) g \gexec
\set ECHO all
SELECT pgtrace_query_count() < 10 AS no_parse_entries;
SELECT count(*) AS pp_rows FROM pgtrace_query_stats WHERE query ~ 'probe_pp';
-- Executing one of them records exactly one entry, with its normalized text
-- (pp299 is still in the 256-entry backend parse cache).
EXECUTE pp299;
SELECT calls, query ~ '^PREPARE pp299 AS SELECT \$1 AS probe_pp299, \$2 \+ \$3 \+ ' AS normalized
FROM pgtrace_query_stats WHERE query ~ 'probe_pp299,';
-- pp7's text was evicted from the bounded cache: still recorded, text empty.
EXECUTE pp7;
SELECT calls FROM pgtrace_query_stats WHERE query = '';
-- Re-parsing the same statement shape (same queryId) fills in the empty text on
-- the next execution.
\set ECHO none
SELECT format('PREPARE pp7again AS SELECT 0 AS probe_pp7, %s',
              array_to_string(array_fill(1, ARRAY[7]), ' + ')) \gexec
\set ECHO all
EXECUTE pp7again;
SELECT calls, query FROM pgtrace_query_stats WHERE query ~ 'probe_pp7,';
DEALLOCATE ALL;
-- A plan prepared before pgtrace_reset() still gets its text when executed after it.
PREPARE before_reset AS SELECT 1::int2 + 2::int2 AS probe_br;
SELECT pgtrace_reset();
EXECUTE before_reset;
SELECT calls, query FROM pgtrace_query_stats WHERE query ~ 'probe_br';
DEALLOCATE before_reset;
