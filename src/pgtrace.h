#pragma once

#include <postgres.h>
#include <fmgr.h>
#include <utils/timestamp.h>
#include <storage/lwlock.h>
#include <executor/execdesc.h>

#define PGTRACE_BUCKETS 6

typedef struct PgTraceMetrics
{
    uint64 queries_total;
    uint64 queries_failed;
    uint64 slow_queries;
    uint64 latency_buckets[PGTRACE_BUCKETS];
    TimestampTz start_time;
    LWLock lock;
} PgTraceMetrics;

extern PgTraceMetrics *pgtrace_metrics;

#include "fingerprint.h"
#include "known.h"
#include "query_hash.h"
#include "slow_query.h"
#include "error_track.h"
#include "audit.h"
#include "persist.h"

extern bool pgtrace_enabled;
extern int pgtrace_slow_query_ms;
extern char *pgtrace_request_id;
extern int pgtrace_max_queries;
extern int pgtrace_max_query_text_len;
extern int pgtrace_max_known_queries;
extern bool pgtrace_save;
extern int pgtrace_save_interval;

void pgtrace_init_guc(void);
void pgtrace_shmem_request(void);
void pgtrace_shmem_startup(void);
void pgtrace_init_hooks(void);
void pgtrace_remove_hooks(void);
uint64 pgtrace_query_identity(QueryDesc *qd);

void pgtrace_record_query(double duration_ms);
void pgtrace_metrics_record_failure(void);
void pgtrace_metrics_reset(void);
PGDLLEXPORT Datum pgtrace_internal_metrics(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum pgtrace_internal_latency(PG_FUNCTION_ARGS);

PGDLLEXPORT Datum pgtrace_internal_query_stats(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum pgtrace_reset(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum pgtrace_reset_known(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum pgtrace_query_count(PG_FUNCTION_ARGS);

PGDLLEXPORT Datum pgtrace_internal_slow_queries(PG_FUNCTION_ARGS);

PGDLLEXPORT Datum pgtrace_internal_failing_queries(PG_FUNCTION_ARGS);

PGDLLEXPORT Datum pgtrace_internal_audit_events(PG_FUNCTION_ARGS);
