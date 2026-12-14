#include <postgres.h>
#include <mb/pg_wchar.h>
#include <storage/shmem.h>
#include <storage/lwlock.h>
#include <utils/timestamp.h>
#include "pgtrace.h"
#include "query_hash.h"

PgTraceQueryHash *pgtrace_query_hash = NULL;

/* Backend-local views into the shared segment, derived from pgtrace_query_hash. */
static QueryStats *hash_entries = NULL;
static char *hash_texts = NULL;
static uint32 hash_table_size = 0;

static Size
hash_header_size(void)
{
    return MAXALIGN(sizeof(PgTraceQueryHash));
}

static Size
hash_entries_size(void)
{
    return mul_size(mul_size(2, (Size)pgtrace_max_queries), sizeof(QueryStats));
}

static Size
hash_texts_size(void)
{
    return mul_size(mul_size(2, (Size)pgtrace_max_queries), (Size)pgtrace_max_query_text_len);
}

Size
pgtrace_hash_shmem_size(void)
{
    return add_size(add_size(hash_header_size(), hash_entries_size()), hash_texts_size());
}

void pgtrace_hash_request_shmem(void)
{
    RequestAddinShmemSpace(pgtrace_hash_shmem_size());
    RequestNamedLWLockTranche("pgtrace_query_hash", 1);
}

void pgtrace_hash_startup(void)
{
    bool found;
    Size size = pgtrace_hash_shmem_size();

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);

    pgtrace_query_hash = ShmemInitStruct("pgtrace_query_hash", size, &found);

    if (!found)
        memset(pgtrace_query_hash, 0, size);

    LWLockRelease(AddinShmemInitLock);

    hash_table_size = (uint32)(2 * pgtrace_max_queries);
    hash_entries = (QueryStats *)((char *)pgtrace_query_hash + hash_header_size());
    hash_texts = (char *)hash_entries + hash_entries_size();
}

static LWLock *
hash_lock(void)
{
    return &GetNamedLWLockTranche("pgtrace_query_hash")->lock;
}

uint32
pgtrace_hash_table_size(void)
{
    return hash_table_size;
}

/* Caller holds the hash lock. */
QueryStats *
pgtrace_hash_entry(uint32 slot)
{
    return &hash_entries[slot];
}

/* Caller holds the hash lock. */
const char *
pgtrace_hash_entry_text(uint32 slot)
{
    return hash_texts + (Size)slot * (Size)pgtrace_max_query_text_len;
}

static inline uint32
hash_bucket(uint64 fingerprint)
{
    return (uint32)(fingerprint % hash_table_size);
}

static QueryStats *
find_entry(uint64 fingerprint, uint32 *slot)
{
    uint32 bucket = hash_bucket(fingerprint);
    uint32 i;

    for (i = 0; i < hash_table_size; i++)
    {
        uint32 idx = (bucket + i) % hash_table_size;
        QueryStats *entry = &hash_entries[idx];

        /* Safe to stop here only because entries are never individually invalidated;
         * only pgtrace_hash_reset() clears the table, so probe chains have no gaps. */
        if (!entry->valid)
            return NULL;

        if (entry->fingerprint == fingerprint)
        {
            *slot = idx;
            return entry;
        }
    }

    return NULL;
}

/*
 * Returns NULL (and counts a drop) when the fingerprint is new but the table already
 * holds pgtrace_max_queries entries. The table has twice that many slots, so a probe
 * for a missing key always ends at an invalid slot.
 */
static QueryStats *
find_or_create_entry(uint64 fingerprint, const char *norm_text, int text_len)
{
    uint32 bucket = hash_bucket(fingerprint);
    uint32 i;

    for (i = 0; i < hash_table_size; i++)
    {
        uint32 idx = (bucket + i) % hash_table_size;
        QueryStats *entry = &hash_entries[idx];

        if (!entry->valid)
        {
            char *text;

            if (pgtrace_query_hash->num_entries >= (uint64)pgtrace_max_queries)
            {
                pgtrace_query_hash->dropped++;
                return NULL;
            }

            memset(entry, 0, sizeof(QueryStats));
            entry->fingerprint = fingerprint;
            entry->valid = true;
            entry->first_seen = GetCurrentTimestamp();
            entry->last_seen = entry->first_seen;
            pgtrace_query_hash->num_entries++;

            text = (char *)pgtrace_hash_entry_text(idx);
            if (text_len > 0)
                memcpy(text, norm_text, text_len);
            text[text_len] = '\0';

            if (i > 0)
                pgtrace_query_hash->collisions++;

            return entry;
        }

        if (entry->fingerprint == fingerprint)
            return entry;
    }

    pgtrace_query_hash->dropped++;
    return NULL;
}

static double pgtrace_hash_get_baseline_latency_locked(void);

/* Byte length of text once clipped to the slot size on a character boundary. */
static int
clipped_text_len(const char *text)
{
    if (!text)
        return 0;
    return pg_mbcliplen(text, (int)strlen(text), pgtrace_max_query_text_len - 1);
}

void pgtrace_hash_record(uint64 fingerprint, const char *norm_text, double duration_ms,
                         const char *app_name, const char *user_name, const char *db_name,
                         const char *req_id, uint64 rows_scanned, uint64 rows_returned,
                         bool is_new)
{
    QueryStats *entry;
    double baseline_latency = 0.0;
    bool is_first_call;
    int text_len;
    LWLock *lock;

    if (!pgtrace_query_hash)
        return;

    /* Clip before locking so a multibyte character is never split. */
    text_len = clipped_text_len(norm_text);

    lock = hash_lock();
    LWLockAcquire(lock, LW_EXCLUSIVE);

    /* O(1): maintained incrementally below; excludes this call's contribution. */
    baseline_latency = pgtrace_hash_get_baseline_latency_locked();

    entry = find_or_create_entry(fingerprint, norm_text, text_len);
    if (entry)
    {
        double new_avg;

        /* Fill in text left empty at creation (cache eviction, or first executed by
         * a backend that never parsed it). text_len was clipped before locking. */
        if (text_len > 0)
        {
            char *text = (char *)pgtrace_hash_entry_text((uint32)(entry - hash_entries));

            if (text[0] == '\0')
            {
                memcpy(text, norm_text, text_len);
                text[text_len] = '\0';
            }
        }

        is_first_call = (entry->calls == 0);
        if (is_first_call)
            pgtrace_query_hash->baseline_count++;

        entry->calls++;
        entry->total_time_ms += duration_ms;

        new_avg = entry->total_time_ms / entry->calls;
        pgtrace_query_hash->baseline_sum += new_avg - entry->sum_avg_contrib;
        entry->sum_avg_contrib = new_avg;
        entry->last_seen = GetCurrentTimestamp();

        if (duration_ms > entry->max_time_ms)
            entry->max_time_ms = duration_ms;

        entry->is_new = is_new;

        if (app_name == NULL || app_name[0] == '\0')
            entry->empty_app_count++;

        entry->total_rows_scanned += rows_scanned;
        entry->total_rows_returned += rows_returned;

        if (app_name)
            strlcpy(entry->last_app_name, app_name, sizeof(entry->last_app_name));
        if (user_name)
            strlcpy(entry->last_user, user_name, sizeof(entry->last_user));
        if (db_name)
            strlcpy(entry->last_database, db_name, sizeof(entry->last_database));
        if (req_id)
            strlcpy(entry->last_request_id, req_id, sizeof(entry->last_request_id));

        entry->latency_samples[entry->sample_pos] = duration_ms;
        entry->sample_pos = (entry->sample_pos + 1) % PGTRACE_LATENCY_BUCKETS;
        if (entry->sample_count < PGTRACE_LATENCY_BUCKETS)
            entry->sample_count++;

        entry->is_anomalous = false;

        if (baseline_latency > 0 && duration_ms > (baseline_latency * 3.0))
            entry->is_anomalous = true;

        if (rows_returned > 0 && ((double)rows_scanned / (double)rows_returned) > 100.0)
            entry->is_anomalous = true;
    }

    LWLockRelease(lock);
}

/*
 * Counts an error against the statement, creating the entry (calls = 0) when its
 * very first execution failed; norm_text (may be NULL) is the already-clipped text
 * from the backend-local parse cache. Called on the error path: lock-only, no
 * catalog access, no palloc.
 */
void
pgtrace_hash_record_error(uint64 fingerprint, const char *norm_text, bool is_new)
{
    LWLock *lock;
    QueryStats *entry;
    int text_len;

    if (!pgtrace_query_hash || fingerprint == 0)
        return;

    text_len = clipped_text_len(norm_text);

    lock = hash_lock();
    LWLockAcquire(lock, LW_EXCLUSIVE);
    entry = find_or_create_entry(fingerprint, norm_text, text_len);
    if (entry)
    {
        entry->errors++;
        if (is_new)
            entry->is_new = true;
        entry->last_seen = GetCurrentTimestamp();
        if (text_len > 0)
        {
            char *text = (char *)pgtrace_hash_entry_text((uint32)(entry - hash_entries));

            if (text[0] == '\0')
            {
                memcpy(text, norm_text, text_len);
                text[text_len] = '\0';
            }
        }
    }
    LWLockRelease(lock);
}

/*
 * Copies the stored text for fingerprint into buf. Returns false (buf untouched) when
 * the fingerprint is not in the table. Takes the hash lock itself, so callers must not
 * hold it.
 */
bool
pgtrace_hash_lookup_text(uint64 fingerprint, char *buf, Size buflen)
{
    LWLock *lock;
    uint32 slot;
    bool found = false;

    if (!pgtrace_query_hash || buflen == 0)
        return false;

    lock = hash_lock();
    LWLockAcquire(lock, LW_SHARED);
    if (find_entry(fingerprint, &slot))
    {
        strlcpy(buf, pgtrace_hash_entry_text(slot), buflen);
        found = true;
    }
    LWLockRelease(lock);

    return found;
}

uint64
pgtrace_hash_count(void)
{
    uint64 count;
    LWLock *lock;

    if (!pgtrace_query_hash)
        return 0;

    lock = hash_lock();
    LWLockAcquire(lock, LW_SHARED);
    count = pgtrace_query_hash->num_entries;
    LWLockRelease(lock);

    return count;
}

void pgtrace_hash_reset(void)
{
    LWLock *lock;

    if (!pgtrace_query_hash)
        return;

    lock = hash_lock();
    LWLockAcquire(lock, LW_EXCLUSIVE);
    /* Texts need no clearing: a slot's text is rewritten whenever the slot is (re)used. */
    memset(hash_entries, 0, hash_entries_size());
    pgtrace_query_hash->num_entries = 0;
    pgtrace_query_hash->collisions = 0;
    pgtrace_query_hash->dropped = 0;
    pgtrace_query_hash->evicted = 0;
    pgtrace_query_hash->baseline_sum = 0.0;
    pgtrace_query_hash->baseline_count = 0;
    LWLockRelease(lock);
}

/* Caller holds the hash lock. */
static double
pgtrace_hash_get_baseline_latency_locked(void)
{
    if (pgtrace_query_hash->baseline_count == 0)
        return 0.0;
    return pgtrace_query_hash->baseline_sum / (double)pgtrace_query_hash->baseline_count;
}

double pgtrace_hash_get_baseline_latency(void)
{
    double v;
    LWLock *lock;

    if (!pgtrace_query_hash)
        return 0.0;

    lock = hash_lock();
    LWLockAcquire(lock, LW_SHARED);
    v = pgtrace_hash_get_baseline_latency_locked();
    LWLockRelease(lock);

    return v;
}

uint64
pgtrace_hash_dropped(void)
{
    uint64 n;
    LWLock *lock;

    if (!pgtrace_query_hash)
        return 0;

    lock = hash_lock();
    LWLockAcquire(lock, LW_SHARED);
    n = pgtrace_query_hash->dropped;
    LWLockRelease(lock);

    return n;
}

uint64
pgtrace_hash_evicted(void)
{
    uint64 n;
    LWLock *lock;

    if (!pgtrace_query_hash)
        return 0;

    lock = hash_lock();
    LWLockAcquire(lock, LW_SHARED);
    n = pgtrace_query_hash->evicted;
    LWLockRelease(lock);

    return n;
}
