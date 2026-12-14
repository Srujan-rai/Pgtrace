SET client_min_messages = warning;
DROP ROLE IF EXISTS regress_pgtrace_plain;
DROP ROLE IF EXISTS regress_pgtrace_stats;
RESET client_min_messages;
SELECT pgtrace_reset();
CREATE ROLE regress_pgtrace_plain;
CREATE ROLE regress_pgtrace_stats;
GRANT pg_read_all_stats TO regress_pgtrace_stats;

SET ROLE regress_pgtrace_plain;
SELECT pgtrace_reset();
SELECT pgtrace_reset_known();
SELECT * FROM pgtrace_query_stats;
SELECT * FROM pgtrace_internal_query_stats();
SELECT pgtrace_query_count();
SELECT * FROM pgtrace_metrics;
RESET ROLE;

SET ROLE regress_pgtrace_stats;
SELECT count(*) >= 0 AS ok FROM pgtrace_query_stats;
SELECT count(*) >= 0 AS ok FROM pgtrace_alien_queries;
SELECT count(*) >= 0 AS ok FROM pgtrace_slow_queries;
SELECT count(*) >= 0 AS ok FROM pgtrace_failing_queries;
SELECT count(*) >= 0 AS ok FROM pgtrace_audit_events;
SELECT count(*) = 1 AS ok FROM pgtrace_metrics;
SELECT count(*) = 6 AS ok FROM pgtrace_latency_histogram;
SELECT pgtrace_query_count() >= 0 AS ok;
SELECT pgtrace_reset();
SELECT pgtrace_reset_known();
RESET ROLE;

DROP ROLE regress_pgtrace_plain;
DROP ROLE regress_pgtrace_stats;
