SELECT pgtrace_reset();
-- Request id, application name and user of the last call are captured.
SET pgtrace.request_id = 'req-42';
SET application_name = 'app_x';
SELECT 1 AS probe_ctx;
SELECT last_request_id, last_app_name, last_user = current_user AS user_ok, empty_app_count
  FROM pgtrace_query_stats WHERE query ILIKE '%probe_ctx%';
SET application_name = '';
SELECT 1 AS probe_ctx;
SELECT calls, empty_app_count FROM pgtrace_query_stats WHERE query ILIKE '%probe_ctx%';
RESET application_name;
RESET pgtrace.request_id;
-- A request id longer than the field is cut on a character boundary, so the stored
-- value stays valid UTF-8 and converts to another client encoding.
SELECT getdatabaseencoding();
SELECT octet_length(set_config('pgtrace.request_id', repeat('é', 40), false));
SELECT 'r'::text AS probe_rid;
RESET pgtrace.request_id;
SELECT octet_length(last_request_id) <= 63 AS fits, length(last_request_id) AS chars
  FROM pgtrace_query_stats WHERE query ILIKE '%probe_rid%';
SET client_encoding = 'LATIN1';
SELECT last_request_id IS NOT NULL AS ok FROM pgtrace_query_stats WHERE query ILIKE '%probe_rid%';
SELECT length(convert_to(last_request_id, 'LATIN1')) AS latin1_bytes
  FROM pgtrace_query_stats WHERE query ILIKE '%probe_rid%';
RESET client_encoding;
