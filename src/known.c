#include <postgres.h>
#include <storage/shmem.h>
#include <storage/lwlock.h>
#include <utils/timestamp.h>
#include "pgtrace.h"
#include "known.h"

/*
 * Set of query ids that have ever executed. Open addressing over 2 * max slots, never
 * individually invalidated (only pgtrace_known_reset() clears it), so a probe for a
 * missing key ends at the first empty slot. Lock-only, no palloc: safe on the error
 * path. Never held together with another pgtrace lock.
 */
PgTraceKnown *pgtrace_known = NULL;

static LWLock *known_lock = NULL;
static KnownEntry *known_slots = NULL;
static uint32 known_table_size = 0;

static Size
known_header_size(void)
{
    return MAXALIGN(sizeof(PgTraceKnown));
}

static Size
known_slots_size(void)
{
    return mul_size(mul_size(2, (Size)pgtrace_max_known_queries), sizeof(KnownEntry));
}

Size
pgtrace_known_shmem_size(void)
{
    return add_size(known_header_size(), known_slots_size());
}

void
pgtrace_known_request_shmem(void)
{
    RequestAddinShmemSpace(pgtrace_known_shmem_size());
    RequestNamedLWLockTranche("pgtrace_known", 1);
}

void
pgtrace_known_startup(void)
{
    bool found;
    Size size = pgtrace_known_shmem_size();

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
    pgtrace_known = ShmemInitStruct("pgtrace_known", size, &found);
    if (!found)
        memset(pgtrace_known, 0, size);
    LWLockRelease(AddinShmemInitLock);

    known_lock = &GetNamedLWLockTranche("pgtrace_known")->lock;
    known_table_size = (uint32)(2 * pgtrace_max_known_queries);
    known_slots = (KnownEntry *)((char *)pgtrace_known + known_header_size());
}

/*
 * Caller holds the lock exclusively. Returns true if added or already present
 * (*added tells which); false when full and absent.
 */
static bool
known_insert_locked(uint64 fingerprint, TimestampTz first_seen, bool *added)
{
    uint32 bucket = (uint32)(fingerprint % known_table_size);
    uint32 i;

    *added = false;
    for (i = 0; i < known_table_size; i++)
    {
        KnownEntry *e = &known_slots[(bucket + i) % known_table_size];

        if (e->fingerprint == fingerprint)
            return true;
        if (e->fingerprint == 0)
        {
            if (pgtrace_known->num_entries >= (uint64)pgtrace_max_known_queries)
                return false;
            e->fingerprint = fingerprint;
            e->first_seen = first_seen;
            pgtrace_known->num_entries++;
            *added = true;
            return true;
        }
    }
    return false;
}

bool
pgtrace_known_note(uint64 fingerprint)
{
    bool added;
    bool present;
    uint32 bucket;
    uint32 i;
    TimestampTz now;

    if (!pgtrace_known || fingerprint == 0)
        return false;

    /* Fast path: shared lock, already known. */
    bucket = (uint32)(fingerprint % known_table_size);
    LWLockAcquire(known_lock, LW_SHARED);
    for (i = 0; i < known_table_size; i++)
    {
        KnownEntry *e = &known_slots[(bucket + i) % known_table_size];

        if (e->fingerprint == fingerprint)
        {
            LWLockRelease(known_lock);
            return false;
        }
        if (e->fingerprint == 0)
            break;
    }
    LWLockRelease(known_lock);

    /* Read the clock only when inserting, and outside the lock. */
    now = GetCurrentTimestamp();
    LWLockAcquire(known_lock, LW_EXCLUSIVE);
    present = known_insert_locked(fingerprint, now, &added);
    if (!present)
        pgtrace_known->dropped++;
    LWLockRelease(known_lock);

    /* Raced with another backend that added it first: not new for us. */
    if (present && !added)
        return false;
    return true;
}

uint64
pgtrace_known_count(void)
{
    uint64 n;

    if (!pgtrace_known)
        return 0;
    LWLockAcquire(known_lock, LW_SHARED);
    n = pgtrace_known->num_entries;
    LWLockRelease(known_lock);
    return n;
}

void
pgtrace_known_reset(bool clear_entries)
{
    if (!pgtrace_known)
        return;
    LWLockAcquire(known_lock, LW_EXCLUSIVE);
    if (clear_entries)
    {
        memset(known_slots, 0, known_slots_size());
        pgtrace_known->num_entries = 0;
    }
    pgtrace_known->dropped = 0;
    LWLockRelease(known_lock);
}

/* See pgtrace_hash_snapshot for ownership and failure handling. */
int
pgtrace_known_snapshot(KnownEntry **out, bool nowait, uint32 *n)
{
    uint32 count;
    uint32 i;

    *n = 0;
    *out = NULL;
    if (nowait)
    {
        if (!LWLockConditionalAcquire(known_lock, LW_SHARED))
            return EBUSY;
    }
    else
        LWLockAcquire(known_lock, LW_SHARED);

    count = (uint32)pgtrace_known->num_entries;
    if (count > 0)
    {
        *out = malloc((Size)count * sizeof(KnownEntry));
        if (*out == NULL)
        {
            LWLockRelease(known_lock);
            return ENOMEM;
        }
    }
    for (i = 0; i < known_table_size && *n < count; i++)
        if (known_slots[i].fingerprint != 0)
            (*out)[(*n)++] = known_slots[i];
    LWLockRelease(known_lock);
    return 0;
}

bool
pgtrace_known_insert_loaded(const KnownEntry *e)
{
    bool added;

    if (!pgtrace_known || e->fingerprint == 0)
        return false;
    LWLockAcquire(known_lock, LW_EXCLUSIVE);
    known_insert_locked(e->fingerprint, e->first_seen, &added);
    LWLockRelease(known_lock);
    return added;
}

uint64
pgtrace_known_dropped(void)
{
    uint64 n;

    if (!pgtrace_known)
        return 0;
    LWLockAcquire(known_lock, LW_SHARED);
    n = pgtrace_known->dropped;
    LWLockRelease(known_lock);
    return n;
}
