#include <postgres.h>
#include <funcapi.h>
#include <stdlib.h>
#include <utils/builtins.h>
#include "pgtrace.h"

static double
calculate_percentile(double *samples, uint32 count, double percentile)
{
    uint32 idx;

    if (count == 0)
        return 0.0;

    if (count == 1)
        return samples[0];

    idx = (uint32)((percentile / 100.0) * (count - 1));
    if (idx >= count)
        idx = count - 1;

    return samples[idx];
}

static int
compare_doubles(const void *a, const void *b)
{
    double diff = *(double *)a - *(double *)b;
    if (diff < 0)
        return -1;
    if (diff > 0)
        return 1;
    return 0;
}

static int
bucket_for_latency(long ms)
{
    if (ms <= 5)
        return 0;
    if (ms <= 10)
        return 1;
    if (ms <= 50)
        return 2;
    if (ms <= 100)
        return 3;
    if (ms <= 500)
        return 4;
    return 5;
}

void pgtrace_record_query(long duration_ms, bool failed)
{
    if (!pgtrace_enabled || !pgtrace_metrics)
        return;

    LWLockAcquire(&pgtrace_metrics->lock, LW_EXCLUSIVE);

    pgtrace_metrics->queries_total++;

    if (failed)
        pgtrace_metrics->queries_failed++;

    if (duration_ms > pgtrace_slow_query_ms)
        pgtrace_metrics->slow_queries++;

    pgtrace_metrics->latency_buckets[bucket_for_latency(duration_ms)]++;

    LWLockRelease(&pgtrace_metrics->lock);
}

PG_FUNCTION_INFO_V1(pgtrace_internal_metrics);

PGDLLEXPORT Datum pgtrace_internal_metrics(PG_FUNCTION_ARGS)
{
    TupleDesc tupdesc;
    Datum values[3];
    bool nulls[3] = {false, false, false};
    uint64 queries_total = 0;
    uint64 queries_failed = 0;
    uint64 slow_queries = 0;

    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pgtrace_internal_metrics must be called in a context that accepts a record")));

    if (pgtrace_metrics)
    {
        LWLockAcquire(&pgtrace_metrics->lock, LW_SHARED);
        queries_total = pgtrace_metrics->queries_total;
        queries_failed = pgtrace_metrics->queries_failed;
        slow_queries = pgtrace_metrics->slow_queries;
        LWLockRelease(&pgtrace_metrics->lock);
    }

    values[0] = UInt64GetDatum(queries_total);
    values[1] = UInt64GetDatum(queries_failed);
    values[2] = UInt64GetDatum(slow_queries);

    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

typedef struct PgTraceLatencyState
{
    uint64 counts[PGTRACE_BUCKETS];
    char labels[PGTRACE_BUCKETS][16];
} PgTraceLatencyState;

static const char * const pgtrace_bucket_labels[PGTRACE_BUCKETS] = {
    "0-5ms", "5-10ms", "10-50ms", "50-100ms", "100-500ms", ">500ms"
};

PG_FUNCTION_INFO_V1(pgtrace_internal_latency);

PGDLLEXPORT Datum pgtrace_internal_latency(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    PgTraceLatencyState *state;

    if (SRF_IS_FIRSTCALL())
    {
        MemoryContext oldcontext;
        TupleDesc tupdesc;
        int k;

        funcctx = SRF_FIRSTCALL_INIT();
        oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

        if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pgtrace_internal_latency must be called in a context that accepts a record")));

        funcctx->tuple_desc = BlessTupleDesc(tupdesc);

        state = palloc0(sizeof(PgTraceLatencyState));
        for (k = 0; k < PGTRACE_BUCKETS; k++)
            strlcpy(state->labels[k], pgtrace_bucket_labels[k], sizeof(state->labels[k]));

        if (pgtrace_metrics)
        {
            LWLockAcquire(&pgtrace_metrics->lock, LW_SHARED);
            memcpy(state->counts, pgtrace_metrics->latency_buckets, sizeof(state->counts));
            LWLockRelease(&pgtrace_metrics->lock);
        }

        funcctx->user_fctx = state;
        funcctx->max_calls = PGTRACE_BUCKETS;

        MemoryContextSwitchTo(oldcontext);
    }

    funcctx = SRF_PERCALL_SETUP();
    state = (PgTraceLatencyState *)funcctx->user_fctx;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum values[2];
        bool nulls[2] = {false, false};
        int i = funcctx->call_cntr;
        HeapTuple tuple;
        MemoryContext oldcxt;

        oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
        values[0] = PointerGetDatum(cstring_to_text(state->labels[i]));
        MemoryContextSwitchTo(oldcxt);

        values[1] = UInt64GetDatum(state->counts[i]);

        tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
        SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
    }

    SRF_RETURN_DONE(funcctx);
}

PG_FUNCTION_INFO_V1(pgtrace_internal_query_stats);

PGDLLEXPORT Datum pgtrace_internal_query_stats(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    QueryStats *snapshot;
    uint64 *num_entries_ptr;

    if (SRF_IS_FIRSTCALL())
    {
        MemoryContext oldcontext;
        TupleDesc tupdesc;
        uint64 i, j, count;

        funcctx = SRF_FIRSTCALL_INIT();
        oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

        if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pgtrace_internal_query_stats must be called in a context that accepts a record")));

        funcctx->tuple_desc = BlessTupleDesc(tupdesc);

        count = 0;
        snapshot = palloc0(PGTRACE_MAX_QUERIES * sizeof(QueryStats));

        if (pgtrace_query_hash)
        {
            LWLockPadded *lock = GetNamedLWLockTranche("pgtrace_query_hash");
            LWLockAcquire(&lock->lock, LW_SHARED);

            for (i = 0, j = 0; i < PGTRACE_HASH_TABLE_SIZE && j < PGTRACE_MAX_QUERIES; i++)
            {
                QueryStats *entry = &pgtrace_query_hash->entries[i];
                if (entry->valid)
                {
                    memcpy(&snapshot[j], entry, sizeof(QueryStats));
                    j++;
                    count++;
                }
            }

            LWLockRelease(&lock->lock);
        }

        funcctx->user_fctx = snapshot;
        num_entries_ptr = palloc(sizeof(uint64));
        *num_entries_ptr = count;
        funcctx->max_calls = count;
        funcctx->attinmeta = (AttInMetadata *)num_entries_ptr;
        MemoryContextSwitchTo(oldcontext);
    }

    funcctx = SRF_PERCALL_SETUP();
    snapshot = (QueryStats *)funcctx->user_fctx;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum values[19];
        bool nulls[19] = {false, false, false, false, false, false, false, false, false, false, false, false, false, false, false, false, false, false, false};
        HeapTuple tuple;
        QueryStats *entry = &snapshot[funcctx->call_cntr];
        double avg_time_ms;
        double scan_ratio;
        double p95_ms = 0.0;
        double p99_ms = 0.0;
        uint32 sample_count = entry->sample_count;
        MemoryContext oldcxt;

        values[0] = UInt64GetDatum(entry->fingerprint);
        values[1] = UInt64GetDatum(entry->calls);
        values[2] = UInt64GetDatum(entry->errors);
        values[3] = Float8GetDatum(entry->total_time_ms);

        avg_time_ms = (entry->calls > 0) ? (entry->total_time_ms / entry->calls) : 0.0;
        values[4] = Float8GetDatum(avg_time_ms);

        values[5] = Float8GetDatum(entry->max_time_ms);
        values[6] = TimestampTzGetDatum(entry->first_seen);
        values[7] = TimestampTzGetDatum(entry->last_seen);

        values[8] = BoolGetDatum(entry->is_new);
        values[9] = BoolGetDatum(entry->is_anomalous);
        values[10] = UInt64GetDatum(entry->empty_app_count);

        scan_ratio = (entry->total_rows_returned > 0)
                         ? ((double)entry->total_rows_scanned / (double)entry->total_rows_returned)
                         : 0.0;
        values[11] = Float8GetDatum(scan_ratio);

        values[12] = UInt64GetDatum(entry->total_rows_returned);

        oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
        values[13] = PointerGetDatum(cstring_to_text(entry->last_app_name));
        values[14] = PointerGetDatum(cstring_to_text(entry->last_user));
        values[15] = PointerGetDatum(cstring_to_text(entry->last_database));
        values[16] = PointerGetDatum(cstring_to_text(entry->last_request_id));
        MemoryContextSwitchTo(oldcxt);

        if (sample_count > 0)
        {
            double *samples = palloc(sizeof(double) * sample_count);
            memcpy(samples, entry->latency_samples, sizeof(double) * sample_count);
            qsort(samples, sample_count, sizeof(double), compare_doubles);
            p95_ms = calculate_percentile(samples, sample_count, 95.0);
            p99_ms = calculate_percentile(samples, sample_count, 99.0);
            pfree(samples);
        }

        values[17] = Float8GetDatum(p95_ms);
        values[18] = Float8GetDatum(p99_ms);

        tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
        SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
    }

    SRF_RETURN_DONE(funcctx);
}

PG_FUNCTION_INFO_V1(pgtrace_query_count);

PGDLLEXPORT Datum pgtrace_query_count(PG_FUNCTION_ARGS)
{
    uint64 count = pgtrace_hash_count();
    PG_RETURN_INT64(count);
}

PG_FUNCTION_INFO_V1(pgtrace_reset);

PGDLLEXPORT Datum pgtrace_reset(PG_FUNCTION_ARGS)
{
    pgtrace_hash_reset();
    PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(pgtrace_internal_failing_queries);

PGDLLEXPORT Datum pgtrace_internal_failing_queries(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    ErrorTrackEntry *snapshot;
    uint32 *num_entries_ptr;

    if (SRF_IS_FIRSTCALL())
    {
        MemoryContext oldcontext;
        TupleDesc tupdesc;
        uint32 i, j, count;

        funcctx = SRF_FIRSTCALL_INIT();
        oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

        if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pgtrace_internal_failing_queries must be called in a context that accepts a record")));

        funcctx->tuple_desc = BlessTupleDesc(tupdesc);

        count = 0;
        snapshot = palloc0(PGTRACE_ERROR_BUFFER_SIZE * sizeof(ErrorTrackEntry));

        if (pgtrace_error_buffer)
        {
            LWLockPadded *lock = GetNamedLWLockTranche("pgtrace_error_track");
            LWLockAcquire(&lock->lock, LW_SHARED);

            for (i = 0, j = 0; i < pgtrace_error_buffer->num_entries; i++)
            {
                ErrorTrackEntry *entry = &pgtrace_error_buffer->entries[i];
                if (entry->valid)
                {
                    memcpy(&snapshot[j], entry, sizeof(ErrorTrackEntry));
                    j++;
                    count++;
                }
            }

            LWLockRelease(&lock->lock);
        }

        funcctx->user_fctx = snapshot;
        num_entries_ptr = palloc(sizeof(uint32));
        *num_entries_ptr = count;
        funcctx->max_calls = count;
        funcctx->attinmeta = (AttInMetadata *)num_entries_ptr;

        MemoryContextSwitchTo(oldcontext);
    }

    funcctx = SRF_PERCALL_SETUP();
    snapshot = (ErrorTrackEntry *)funcctx->user_fctx;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum values[4];
        bool nulls[4] = {false, false, false, false};
        HeapTuple tuple;
        ErrorTrackEntry *entry = &snapshot[funcctx->call_cntr];
        char sqlstate_str[6];
        MemoryContext oldcxt;

        values[0] = UInt64GetDatum(entry->fingerprint);

        /* Unpack the 6-bit-per-char SQLSTATE encoding back into the 5-char string */
        {
            unsigned int packed = entry->sqlstate;
            int k;
            for (k = 4; k >= 0; k--)
            {
                sqlstate_str[k] = (char)((packed & 0x3F) + '0');
                packed >>= 6;
            }
            sqlstate_str[5] = '\0';
        }

        oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
        values[1] = PointerGetDatum(cstring_to_text(sqlstate_str));
        MemoryContextSwitchTo(oldcxt);

        values[2] = UInt64GetDatum(entry->error_count);
        values[3] = TimestampTzGetDatum(entry->last_error_at);

        tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
        SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
    }

    SRF_RETURN_DONE(funcctx);
}

PG_FUNCTION_INFO_V1(pgtrace_internal_slow_queries);

PGDLLEXPORT Datum pgtrace_internal_slow_queries(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    SlowQueryEntry *snapshot;
    uint32 *num_entries_ptr;

    if (SRF_IS_FIRSTCALL())
    {
        MemoryContext oldcontext;
        TupleDesc tupdesc;
        uint32 i, j, count;

        funcctx = SRF_FIRSTCALL_INIT();
        oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

        if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pgtrace_internal_slow_queries must be called in a context that accepts a record")));

        funcctx->tuple_desc = BlessTupleDesc(tupdesc);

        count = 0;
        snapshot = palloc0(PGTRACE_SLOW_QUERY_BUFFER_SIZE * sizeof(SlowQueryEntry));

        if (pgtrace_slow_query_buffer)
        {
            LWLockPadded *lock = GetNamedLWLockTranche("pgtrace_slow_query");
            LWLockAcquire(&lock->lock, LW_SHARED);

            for (i = 0, j = 0; i < PGTRACE_SLOW_QUERY_BUFFER_SIZE; i++)
            {
                SlowQueryEntry *entry = &pgtrace_slow_query_buffer->entries[i];
                if (entry->valid)
                {
                    memcpy(&snapshot[j], entry, sizeof(SlowQueryEntry));
                    j++;
                    count++;
                }
            }

            LWLockRelease(&lock->lock);
        }

        funcctx->user_fctx = snapshot;
        num_entries_ptr = palloc(sizeof(uint32));
        *num_entries_ptr = count;
        funcctx->max_calls = count;
        funcctx->attinmeta = (AttInMetadata *)num_entries_ptr;

        MemoryContextSwitchTo(oldcontext);
    }

    funcctx = SRF_PERCALL_SETUP();
    snapshot = (SlowQueryEntry *)funcctx->user_fctx;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum values[6];
        bool nulls[6] = {false, false, false, false, false, false};
        HeapTuple tuple;
        SlowQueryEntry *entry = &snapshot[funcctx->call_cntr];
        MemoryContext oldcxt;

        values[0] = UInt64GetDatum(entry->fingerprint);
        values[1] = Float8GetDatum(entry->duration_ms);
        values[2] = TimestampTzGetDatum(entry->timestamp);

        oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
        values[3] = PointerGetDatum(cstring_to_text(entry->application_name));
        values[4] = PointerGetDatum(cstring_to_text(entry->user));
        MemoryContextSwitchTo(oldcxt);

        values[5] = Int64GetDatum(entry->rows_processed);

        tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
        SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
    }

    SRF_RETURN_DONE(funcctx);
}

PG_FUNCTION_INFO_V1(pgtrace_internal_audit_events);

PGDLLEXPORT Datum pgtrace_internal_audit_events(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    AuditEvent *snapshot;
    uint32 *num_entries_ptr;

    if (SRF_IS_FIRSTCALL())
    {
        MemoryContext oldcontext;
        TupleDesc tupdesc;
        uint32 i, j, count;

        funcctx = SRF_FIRSTCALL_INIT();
        oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

        if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pgtrace_internal_audit_events must be called in a context that accepts a record")));

        funcctx->tuple_desc = BlessTupleDesc(tupdesc);

        count = 0;
        snapshot = palloc0(PGTRACE_AUDIT_BUFFER_SIZE * sizeof(AuditEvent));

        if (pgtrace_audit_buffer)
        {
            LWLockPadded *lock = GetNamedLWLockTranche("pgtrace_audit");
            LWLockAcquire(&lock->lock, LW_SHARED);

            for (i = 0, j = 0; i < PGTRACE_AUDIT_BUFFER_SIZE; i++)
            {
                AuditEvent *entry = &pgtrace_audit_buffer->entries[i];
                if (entry->valid)
                {
                    memcpy(&snapshot[j], entry, sizeof(AuditEvent));
                    j++;
                    count++;
                }
            }

            LWLockRelease(&lock->lock);
        }

        funcctx->user_fctx = snapshot;
        num_entries_ptr = palloc(sizeof(uint32));
        *num_entries_ptr = count;
        funcctx->max_calls = count;
        funcctx->attinmeta = (AttInMetadata *)num_entries_ptr;

        MemoryContextSwitchTo(oldcontext);
    }

    funcctx = SRF_PERCALL_SETUP();
    snapshot = (AuditEvent *)funcctx->user_fctx;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum values[7];
        bool nulls[7] = {false, false, false, false, false, false, false};
        HeapTuple tuple;
        AuditEvent *entry = &snapshot[funcctx->call_cntr];
        char op_type_str[32];
        MemoryContext oldcxt;

        values[0] = UInt64GetDatum(entry->fingerprint);

        switch (entry->op_type)
        {
        case AUDIT_SELECT:
            snprintf(op_type_str, sizeof(op_type_str), "SELECT");
            break;
        case AUDIT_INSERT:
            snprintf(op_type_str, sizeof(op_type_str), "INSERT");
            break;
        case AUDIT_UPDATE:
            snprintf(op_type_str, sizeof(op_type_str), "UPDATE");
            break;
        case AUDIT_DELETE:
            snprintf(op_type_str, sizeof(op_type_str), "DELETE");
            break;
        case AUDIT_DDL:
            snprintf(op_type_str, sizeof(op_type_str), "DDL");
            break;
        default:
            snprintf(op_type_str, sizeof(op_type_str), "UNKNOWN");
        }

        oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
        values[1] = PointerGetDatum(cstring_to_text(op_type_str));
        values[2] = PointerGetDatum(cstring_to_text(entry->user));
        values[3] = PointerGetDatum(cstring_to_text(entry->database));
        MemoryContextSwitchTo(oldcxt);

        values[4] = Int64GetDatum(entry->rows_affected);
        values[5] = Float8GetDatum(entry->duration_ms);
        values[6] = TimestampTzGetDatum(entry->timestamp);

        tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
        SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
    }

    SRF_RETURN_DONE(funcctx);
}
