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
bucket_for_latency(double ms)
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

void pgtrace_record_query(double duration_ms)
{
    if (!pgtrace_enabled || !pgtrace_metrics)
        return;

    LWLockAcquire(&pgtrace_metrics->lock, LW_EXCLUSIVE);

    pgtrace_metrics->queries_total++;

    if (duration_ms > pgtrace_slow_query_ms)
        pgtrace_metrics->slow_queries++;

    pgtrace_metrics->latency_buckets[bucket_for_latency(duration_ms)]++;

    LWLockRelease(&pgtrace_metrics->lock);
}

/* Zeroes the counters and histogram; start_time is the server's, not the data's. */
void pgtrace_metrics_reset(void)
{
    if (!pgtrace_metrics)
        return;

    LWLockAcquire(&pgtrace_metrics->lock, LW_EXCLUSIVE);
    pgtrace_metrics->queries_total = 0;
    pgtrace_metrics->queries_failed = 0;
    pgtrace_metrics->slow_queries = 0;
    memset(pgtrace_metrics->latency_buckets, 0, sizeof(pgtrace_metrics->latency_buckets));
    LWLockRelease(&pgtrace_metrics->lock);
}

/* Called on the error path: lock-only. */
void pgtrace_metrics_record_failure(void)
{
    if (!pgtrace_enabled || !pgtrace_metrics)
        return;

    LWLockAcquire(&pgtrace_metrics->lock, LW_EXCLUSIVE);
    pgtrace_metrics->queries_failed++;
    LWLockRelease(&pgtrace_metrics->lock);
}

PG_FUNCTION_INFO_V1(pgtrace_internal_metrics);

PGDLLEXPORT Datum pgtrace_internal_metrics(PG_FUNCTION_ARGS)
{
    TupleDesc tupdesc;
    Datum values[7];
    bool nulls[7] = {false, false, false, false, false, false, false};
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
    values[3] = UInt64GetDatum(pgtrace_hash_dropped());
    values[4] = UInt64GetDatum(pgtrace_hash_evicted());
    values[5] = UInt64GetDatum(pgtrace_known_count());
    values[6] = UInt64GetDatum(pgtrace_known_dropped());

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

typedef struct QueryStatsSnapshot
{
    QueryStats *entries;
    char *texts;            /* count * pgtrace_max_query_text_len bytes */
} QueryStatsSnapshot;

PG_FUNCTION_INFO_V1(pgtrace_internal_query_stats);

PGDLLEXPORT Datum pgtrace_internal_query_stats(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    QueryStatsSnapshot *snapshot;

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
        snapshot = palloc0(sizeof(QueryStatsSnapshot));

        if (pgtrace_query_hash)
        {
            LWLock *lock = &GetNamedLWLockTranche("pgtrace_query_hash")->lock;
            Size text_len = (Size)pgtrace_max_query_text_len;
            uint64 capacity;
            uint32 table_size = pgtrace_hash_table_size();

            /* Size the snapshot first: no palloc while holding the lock. Entries added
             * between the two lock acquisitions are simply not in this snapshot. */
            capacity = pgtrace_hash_count();
            snapshot->entries = MemoryContextAllocHuge(CurrentMemoryContext,
                                                       Max(capacity, 1) * sizeof(QueryStats));
            snapshot->texts = MemoryContextAllocHuge(CurrentMemoryContext,
                                                     Max(capacity, 1) * text_len);

            LWLockAcquire(lock, LW_SHARED);

            for (i = 0, j = 0; i < table_size && j < capacity; i++)
            {
                QueryStats *entry = pgtrace_hash_entry((uint32)i);
                if (entry->valid)
                {
                    memcpy(&snapshot->entries[j], entry, sizeof(QueryStats));
                    strlcpy(snapshot->texts + j * text_len,
                            pgtrace_hash_entry_text((uint32)i), text_len);
                    j++;
                    count++;
                }
            }

            LWLockRelease(lock);
        }

        funcctx->user_fctx = snapshot;
        funcctx->max_calls = count;
        MemoryContextSwitchTo(oldcontext);
    }

    funcctx = SRF_PERCALL_SETUP();
    snapshot = (QueryStatsSnapshot *)funcctx->user_fctx;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum values[20];
        bool nulls[20] = {0};
        HeapTuple tuple;
        QueryStats *entry = &snapshot->entries[funcctx->call_cntr];
        const char *query_text = snapshot->texts +
                                 funcctx->call_cntr * (Size)pgtrace_max_query_text_len;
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

        oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
        values[19] = PointerGetDatum(cstring_to_text(query_text));
        MemoryContextSwitchTo(oldcxt);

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

PG_FUNCTION_INFO_V1(pgtrace_reset_known);

PGDLLEXPORT Datum pgtrace_reset_known(PG_FUNCTION_ARGS)
{
    pgtrace_known_reset();
    PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(pgtrace_reset);

PGDLLEXPORT Datum pgtrace_reset(PG_FUNCTION_ARGS)
{
    pgtrace_hash_reset();
    pgtrace_slow_query_reset();
    pgtrace_error_reset();
    pgtrace_audit_reset();
    pgtrace_metrics_reset();
    PG_RETURN_VOID();
}

/*
 * Snapshot of another store plus the hash table's text for each row (NULL when the
 * fingerprint is no longer in the hash table).
 */
typedef struct TextedSnapshot
{
    void *entries;
    char **texts;
} TextedSnapshot;

/*
 * Must be called after the store's own lock is released: it takes the hash lock once
 * per row (never nest pgtrace locks).
 */
static char **
lookup_texts(const uint64 *fingerprints, uint32 count)
{
    char **texts = palloc0(Max(count, 1) * sizeof(char *));
    char *buf = palloc(pgtrace_max_query_text_len);
    uint32 k;

    for (k = 0; k < count; k++)
    {
        if (pgtrace_hash_lookup_text(fingerprints[k], buf, pgtrace_max_query_text_len))
            texts[k] = pstrdup(buf);
    }

    pfree(buf);
    return texts;
}

PG_FUNCTION_INFO_V1(pgtrace_internal_failing_queries);

PGDLLEXPORT Datum pgtrace_internal_failing_queries(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    TextedSnapshot *state;
    ErrorTrackEntry *snapshot;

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

        /* Fingerprint -> text lookups only after this store's lock is released. */
        {
            uint64 *fps = palloc(Max(count, 1) * sizeof(uint64));

            for (i = 0; i < count; i++)
                fps[i] = snapshot[i].fingerprint;
            state = palloc(sizeof(TextedSnapshot));
            state->entries = snapshot;
            state->texts = lookup_texts(fps, count);
            pfree(fps);
        }

        funcctx->user_fctx = state;
        funcctx->max_calls = count;

        MemoryContextSwitchTo(oldcontext);
    }

    funcctx = SRF_PERCALL_SETUP();
    state = (TextedSnapshot *)funcctx->user_fctx;
    snapshot = (ErrorTrackEntry *)state->entries;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum values[5];
        bool nulls[5] = {0};
        char *query_text = state->texts[funcctx->call_cntr];
        HeapTuple tuple;
        ErrorTrackEntry *entry = &snapshot[funcctx->call_cntr];
        MemoryContext oldcxt;

        values[0] = UInt64GetDatum(entry->fingerprint);

        oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
        values[1] = PointerGetDatum(cstring_to_text(unpack_sql_state((int)entry->sqlstate)));
        MemoryContextSwitchTo(oldcxt);

        values[2] = UInt64GetDatum(entry->error_count);
        values[3] = TimestampTzGetDatum(entry->last_error_at);

        if (query_text)
        {
            oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
            values[4] = PointerGetDatum(cstring_to_text(query_text));
            MemoryContextSwitchTo(oldcxt);
        }
        else
            nulls[4] = true;

        tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
        SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
    }

    SRF_RETURN_DONE(funcctx);
}

PG_FUNCTION_INFO_V1(pgtrace_internal_slow_queries);

PGDLLEXPORT Datum pgtrace_internal_slow_queries(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    TextedSnapshot *state;
    SlowQueryEntry *snapshot;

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

        /* Fingerprint -> text lookups only after this store's lock is released. */
        {
            uint64 *fps = palloc(Max(count, 1) * sizeof(uint64));

            for (i = 0; i < count; i++)
                fps[i] = snapshot[i].fingerprint;
            state = palloc(sizeof(TextedSnapshot));
            state->entries = snapshot;
            state->texts = lookup_texts(fps, count);
            pfree(fps);
        }

        funcctx->user_fctx = state;
        funcctx->max_calls = count;

        MemoryContextSwitchTo(oldcontext);
    }

    funcctx = SRF_PERCALL_SETUP();
    state = (TextedSnapshot *)funcctx->user_fctx;
    snapshot = (SlowQueryEntry *)state->entries;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum values[7];
        bool nulls[7] = {0};
        char *query_text = state->texts[funcctx->call_cntr];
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

        if (query_text)
        {
            oldcxt = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
            values[6] = PointerGetDatum(cstring_to_text(query_text));
            MemoryContextSwitchTo(oldcxt);
        }
        else
            nulls[6] = true;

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
