#include <postgres.h>
#include "pgtrace.h"
#include "utils/guc.h"

bool pgtrace_enabled = true;
int pgtrace_slow_query_ms = 200;
char *pgtrace_request_id = NULL;
int pgtrace_max_queries = 5000;
int pgtrace_max_query_text_len = 1024;
int pgtrace_max_known_queries = 50000;
bool pgtrace_save = true;
int pgtrace_save_interval = 300;

void pgtrace_init_guc(void)
{
    DefineCustomBoolVariable(
        "pgtrace.enabled",
        "Enable PgTrace",
        NULL,
        &pgtrace_enabled,
        true,
        PGC_SUSET,
        0,
        NULL, NULL, NULL);

    DefineCustomIntVariable(
        "pgtrace.slow_query_ms",
        "Slow query threshold",
        NULL,
        &pgtrace_slow_query_ms,
        200,
        1,
        60000,
        PGC_SUSET,
        0,
        NULL, NULL, NULL);

    DefineCustomStringVariable(
        "pgtrace.request_id",
        "Context propagation request ID for correlation",
        NULL,
        &pgtrace_request_id,
        NULL,
        PGC_USERSET,
        0,
        NULL, NULL, NULL);

    DefineCustomIntVariable(
        "pgtrace.max_queries",
        "Maximum number of distinct queries tracked",
        NULL,
        &pgtrace_max_queries,
        5000,
        100,
        100000,
        PGC_POSTMASTER,
        0,
        NULL, NULL, NULL);

    DefineCustomIntVariable(
        "pgtrace.max_query_text_len",
        "Maximum stored length in bytes of a normalized query text, including the terminator",
        NULL,
        &pgtrace_max_query_text_len,
        1024,
        64,
        8192,
        PGC_POSTMASTER,
        0,
        NULL, NULL, NULL);

    DefineCustomIntVariable(
        "pgtrace.max_known_queries",
        "Maximum number of query ids remembered as known (for is_new)",
        NULL,
        &pgtrace_max_known_queries,
        50000,
        1000,
        1000000,
        PGC_POSTMASTER,
        0,
        NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "pgtrace.save",
        "Save query stats and known queries across server restarts",
        NULL,
        &pgtrace_save,
        true,
        PGC_SIGHUP,
        0,
        NULL, NULL, NULL);

    DefineCustomIntVariable(
        "pgtrace.save_interval",
        "Seconds between background saves of query stats and known queries (0 = only at shutdown)",
        NULL,
        &pgtrace_save_interval,
        300,
        0,
        86400,
        PGC_SIGHUP,
        GUC_UNIT_S,
        NULL, NULL, NULL);

    MarkGUCPrefixReserved("pgtrace");
}
