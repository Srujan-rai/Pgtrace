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

    known_table_size = (uint32)(2 * pgtrace_max_known_queries);
    known_slots = (KnownEntry *)((char *)pgtrace_known + known_header_size());
}

static LWLock *
known_lock(void)
{
    return &GetNamedLWLockTranche("pgtrace_known")->lock;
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
    LWLock *lock;
    bool added;
    bool present;
    uint32 bucket;
    uint32 i;
    TimestampTz now;

    if (!pgtrace_known || fingerprint == 0)
        return false;

    /* Fast path: shared lock, already known. */
    lock = known_lock();
    bucket = (uint32)(fingerprint % known_table_size);
    LWLockAcquire(lock, LW_SHARED);
    for (i = 0; i < known_table_size; i++)
    {
        KnownEntry *e = &known_slots[(bucket + i) % known_table_size];

        if (e->fingerprint == fingerprint)
        {
            LWLockRelease(lock);
            return false;
        }
        if (e->fingerprint == 0)
            break;
    }
    LWLockRelease(lock);

    /* Read the clock only when inserting, and outside the lock. */
    now = GetCurrentTimestamp();
    LWLockAcquire(lock, LW_EXCLUSIVE);
    present = known_insert_locked(fingerprint, now, &added);
    if (!present)
        pgtrace_known->dropped++;
    LWLockRelease(lock);

    /* Raced with another backend that added it first: not new for us. */
    if (present && !added)
        return false;
    return true;
}

uint64
pgtrace_known_count(void)
{
    uint64 n;
    LWLock *lock;

    if (!pgtrace_known)
        return 0;
    lock = known_lock();
    LWLockAcquire(lock, LW_SHARED);
    n = pgtrace_known->num_entries;
    LWLockRelease(lock);
    return n;
}

void
pgtrace_known_reset(void)
{
    LWLock *lock;

    if (!pgtrace_known)
        return;
    lock = known_lock();
    LWLockAcquire(lock, LW_EXCLUSIVE);
    memset(known_slots, 0, known_slots_size());
    pgtrace_known->num_entries = 0;
    pgtrace_known->dropped = 0;
    LWLockRelease(lock);
}

/*
 * Copies up to max entries into out under the shared lock; sets *n. With nowait,
 * returns false (copying nothing) if the lock is not immediately free: the
 * postmaster has no PGPROC and must never wait.
 */
static bool
known_snapshot(KnownEntry *out, uint32 max, bool nowait, uint32 *n)
{
    LWLock *lock;
    uint32 i;

    *n = 0;
    if (!pgtrace_known)
        return true;
    lock = known_lock();
    if (nowait)
    {
        if (!LWLockConditionalAcquire(lock, LW_SHARED))
            return false;
    }
    else
        LWLockAcquire(lock, LW_SHARED);
    for (i = 0; i < known_table_size && *n < max; i++)
        if (known_slots[i].fingerprint != 0)
            out[(*n)++] = known_slots[i];
    LWLockRelease(lock);
    return true;
}

uint32
pgtrace_known_snapshot(KnownEntry *out, uint32 max)
{
    uint32 n;

    known_snapshot(out, max, false, &n);
    return n;
}

bool
pgtrace_known_snapshot_nowait(KnownEntry *out, uint32 max, uint32 *n)
{
    return known_snapshot(out, max, true, n);
}

bool
pgtrace_known_insert_loaded(const KnownEntry *e)
{
    LWLock *lock;
    bool added;
    bool ok;

    if (!pgtrace_known || e->fingerprint == 0)
        return false;
    lock = known_lock();
    LWLockAcquire(lock, LW_EXCLUSIVE);
    ok = known_insert_locked(e->fingerprint, e->first_seen, &added);
    LWLockRelease(lock);
    return ok;
}

uint64
pgtrace_known_dropped(void)
{
    uint64 n;
    LWLock *lock;

    if (!pgtrace_known)
        return 0;
    lock = known_lock();
    LWLockAcquire(lock, LW_SHARED);
    n = pgtrace_known->dropped;
    LWLockRelease(lock);
    return n;
}
