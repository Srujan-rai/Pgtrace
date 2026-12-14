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

        /* Safe to stop here: eviction uses backward-shift deletion, so a probe chain
         * never has a gap between an entry's home bucket and its slot. */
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
 * Removes the entry in slot hole (caller holds the hash lock exclusively) with
 * backward-shift deletion: later entries of the same probe run move back into the
 * hole, together with their text slot, so find_entry may keep stopping at the first
 * invalid slot. Index arithmetic wraps modulo hash_table_size.
 */
static void
delete_entry_locked(uint32 hole)
{
    QueryStats *victim = &hash_entries[hole];
    uint32 j = hole;

    if (victim->calls > 0)
    {
        pgtrace_query_hash->baseline_sum -= victim->sum_avg_contrib;
        pgtrace_query_hash->baseline_count--;
        if (pgtrace_query_hash->baseline_count == 0)
            pgtrace_query_hash->baseline_sum = 0.0;
    }
    pgtrace_query_hash->num_entries--;

    for (;;)
    {
        QueryStats *e;
        uint32 home;
        bool home_in_range;

        j = (j + 1) % hash_table_size;
        e = &hash_entries[j];
        if (!e->valid)
            break;

        /* e may fill the hole unless its home bucket lies cyclically in (hole, j]. */
        home = hash_bucket(e->fingerprint);
        if (hole < j)
            home_in_range = (home > hole && home <= j);
        else
            home_in_range = (home > hole || home <= j);
        if (home_in_range)
            continue;

        memcpy(&hash_entries[hole], e, sizeof(QueryStats));
        {
            const char *src = pgtrace_hash_entry_text(j);

            memcpy((char *)pgtrace_hash_entry_text(hole), src, strlen(src) + 1);
        }
        hole = j;
    }

    memset(&hash_entries[hole], 0, sizeof(QueryStats));
}

typedef struct EvictCandidate
{
    uint64 fingerprint;
    uint64 calls;
    TimestampTz last_seen;
} EvictCandidate;

static int
evict_cmp(const void *a, const void *b)
{
    const EvictCandidate *x = (const EvictCandidate *)a;
    const EvictCandidate *y = (const EvictCandidate *)b;

    if (x->calls != y->calls)
        return x->calls < y->calls ? -1 : 1;
    if (x->last_seen != y->last_seen)
        return x->last_seen < y->last_seen ? -1 : 1;
    return 0;
}

/*
 * Evicts the max(1, max_queries / 20) entries with the fewest calls (ties: oldest
 * last_seen). Caller holds the hash lock exclusively. Allocates (normal path only,
 * never the error path). Victims are picked by fingerprint because each deletion
 * may move other entries.
 */
static void
evict_entries_locked(void)
{
    EvictCandidate *cands;
    uint32 n = 0;
    uint32 nvict;
    uint32 i;

    cands = palloc(sizeof(EvictCandidate) * (Size)pgtrace_query_hash->num_entries);
    for (i = 0; i < hash_table_size && n < pgtrace_query_hash->num_entries; i++)
    {
        QueryStats *e = &hash_entries[i];

        if (!e->valid)
            continue;
        cands[n].fingerprint = e->fingerprint;
        cands[n].calls = e->calls;
        cands[n].last_seen = e->last_seen;
        n++;
    }

    qsort(cands, n, sizeof(EvictCandidate), evict_cmp);

    nvict = Min(n, (uint32)Max(1, pgtrace_max_queries / 20));
    for (i = 0; i < nvict; i++)
    {
        uint32 slot;

        if (find_entry(cands[i].fingerprint, &slot))
        {
            delete_entry_locked(slot);
            pgtrace_query_hash->evicted++;
        }
    }

    pfree(cands);
}

/*
 * Evicts the single entry with the fewest calls (ties: oldest last_seen) with a
 * linear scan. Caller holds the hash lock exclusively. Lock-only and allocation-free,
 * for the error path. Returns false when the table is empty.
 */
static bool
evict_one_locked(void)
{
    uint32 victim = 0;
    bool found = false;
    uint32 i;

    for (i = 0; i < hash_table_size; i++)
    {
        QueryStats *e = &hash_entries[i];

        if (!e->valid)
            continue;
        if (!found || e->calls < hash_entries[victim].calls ||
            (e->calls == hash_entries[victim].calls &&
             e->last_seen < hash_entries[victim].last_seen))
        {
            victim = i;
            found = true;
        }
    }

    if (!found)
        return false;
    delete_entry_locked(victim);
    pgtrace_query_hash->evicted++;
    return true;
}

/*
 * Returns the entry for fingerprint, creating it when absent. When the table already
 * holds pgtrace_max_queries entries, a new fingerprint evicts least-used entries:
 * a batch (palloc + sort) if allow_evict (normal path), else exactly one victim found
 * by a linear scan (error path: no palloc). The table has twice max_queries slots, so
 * a probe for a missing key always ends at an invalid slot.
 */
static QueryStats *
find_or_create_entry(uint64 fingerprint, const char *norm_text, int text_len,
                     bool allow_evict)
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
                if (allow_evict)
                    evict_entries_locked();
                else if (!evict_one_locked())
                {
                    pgtrace_query_hash->dropped++;
                    return NULL;
                }
                /* Deletions shift entries, so probe again from the home bucket; the
                 * fingerprint is absent, so the first invalid slot is free. */
                for (i = 0; i < hash_table_size; i++)
                {
                    idx = (bucket + i) % hash_table_size;
                    if (!hash_entries[idx].valid)
                        break;
                }
                if (i == hash_table_size)
                {
                    pgtrace_query_hash->dropped++;
                    return NULL;
                }
                entry = &hash_entries[idx];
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

    entry = find_or_create_entry(fingerprint, norm_text, text_len, true);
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
    entry = find_or_create_entry(fingerprint, norm_text, text_len, false);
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

/*
 * Copies up to max valid entries into out and their texts into texts (max slots of
 * pgtrace_max_query_text_len bytes each, NUL-terminated), under the shared lock.
 * Sets *n to the number copied. For the dump file: the caller does its I/O after this
 * returns, never under the lock. With nowait, returns false (copying nothing) if the
 * lock is not immediately free: the postmaster has no PGPROC and must never wait.
 */
static bool
hash_snapshot(QueryStats *out, char *texts, uint32 max, bool nowait, uint32 *n)
{
    LWLock *lock;
    Size tlen = (Size)pgtrace_max_query_text_len;
    uint32 i;

    *n = 0;
    if (!pgtrace_query_hash)
        return true;

    lock = hash_lock();
    if (nowait)
    {
        if (!LWLockConditionalAcquire(lock, LW_SHARED))
            return false;
    }
    else
        LWLockAcquire(lock, LW_SHARED);
    for (i = 0; i < hash_table_size && *n < max; i++)
    {
        char *dst;

        if (!hash_entries[i].valid)
            continue;
        memcpy(&out[*n], &hash_entries[i], sizeof(QueryStats));
        /* Whole slot, then terminate: robust even against a torn slot. */
        dst = texts + (Size)(*n) * tlen;
        memcpy(dst, pgtrace_hash_entry_text(i), tlen);
        dst[tlen - 1] = '\0';
        (*n)++;
    }
    LWLockRelease(lock);

    return true;
}

uint32
pgtrace_hash_snapshot(QueryStats *out, char *texts, uint32 max)
{
    uint32 n;

    hash_snapshot(out, texts, max, false, &n);
    return n;
}

bool
pgtrace_hash_snapshot_nowait(QueryStats *out, char *texts, uint32 max, uint32 *n)
{
    return hash_snapshot(out, texts, max, true, n);
}

/*
 * Inserts an entry read from the dump file (startup only). text_len must already fit
 * the slot (< pgtrace_max_query_text_len). Returns false, inserting nothing, when the
 * table already holds pgtrace_max_queries entries or the fingerprint is present.
 * Adds the entry's average to the baseline; collisions/dropped/evicted are not
 * touched (they describe the running table, not the loaded one).
 */
bool
pgtrace_hash_insert_loaded(const QueryStats *e, const char *text, int text_len)
{
    LWLock *lock;
    uint32 bucket;
    uint32 slot;
    uint32 i;
    bool ok = false;

    if (!pgtrace_query_hash || e->fingerprint == 0 ||
        text_len < 0 || text_len >= pgtrace_max_query_text_len)
        return false;

    bucket = hash_bucket(e->fingerprint);
    lock = hash_lock();
    LWLockAcquire(lock, LW_EXCLUSIVE);
    if (pgtrace_query_hash->num_entries < (uint64)pgtrace_max_queries &&
        !find_entry(e->fingerprint, &slot))
    {
        for (i = 0; i < hash_table_size; i++)
        {
            QueryStats *entry = &hash_entries[(bucket + i) % hash_table_size];
            char *dst;

            if (entry->valid)
                continue;

            memcpy(entry, e, sizeof(QueryStats));
            entry->valid = true;
            entry->sum_avg_contrib = 0.0;
            if (entry->calls > 0)
            {
                entry->sum_avg_contrib = entry->total_time_ms / entry->calls;
                pgtrace_query_hash->baseline_sum += entry->sum_avg_contrib;
                pgtrace_query_hash->baseline_count++;
            }
            pgtrace_query_hash->num_entries++;

            dst = (char *)pgtrace_hash_entry_text((bucket + i) % hash_table_size);
            if (text_len > 0)
                memcpy(dst, text, text_len);
            dst[text_len] = '\0';
            ok = true;
            break;
        }
    }
    LWLockRelease(lock);

    return ok;
}
