#include <postgres.h>
#include "pgtrace.h"
#include "storage/shmem.h"
#include "storage/lwlock.h"
#include "storage/ipc.h"
#include "miscadmin.h"

PgTraceMetrics *pgtrace_metrics = NULL;

void pgtrace_shmem_request(void)
{
    RequestAddinShmemSpace(sizeof(PgTraceMetrics));
    RequestNamedLWLockTranche("pgtrace", 1);

    pgtrace_hash_request_shmem();

    pgtrace_known_request_shmem();

    pgtrace_slow_query_request_shmem();

    pgtrace_error_request_shmem();

    pgtrace_audit_request_shmem();
}

void pgtrace_shmem_startup(void)
{
    bool found;
    bool fresh;

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);

    pgtrace_metrics = ShmemInitStruct(
        "pgtrace_metrics",
        sizeof(PgTraceMetrics),
        &found);

    if (!found)
    {
        memset(pgtrace_metrics, 0, sizeof(PgTraceMetrics));
        /* The embedded lock must be initialised: a zeroed LWLock works only until
         * two backends contend, then waiters are never woken. Borrow the tranche
         * registered by RequestNamedLWLockTranche("pgtrace", 1). */
        LWLockInitialize(&pgtrace_metrics->lock,
                         GetNamedLWLockTranche("pgtrace")->lock.tranche);
        pgtrace_metrics->start_time = GetCurrentTimestamp();
    }

    LWLockRelease(AddinShmemInitLock);

    /* All pgtrace structures live in one segment and are created together. */
    fresh = !found;

    pgtrace_hash_startup();

    pgtrace_known_startup();

    pgtrace_slow_query_startup();

    pgtrace_error_startup();

    pgtrace_audit_startup();

    /*
     * Only the postmaster saves and loads. This runs at start and again after a
     * crash reinitialisation; shmem_exit() clears on_shmem_exit callbacks before
     * the reinitialisation, so the callback is registered once per segment. A crash
     * exits with a nonzero code, so the callback writes nothing then.
     */
    if (!IsUnderPostmaster)
    {
        on_shmem_exit(pgtrace_persist_shmem_exit, (Datum)0);
        if (fresh)
            pgtrace_persist_load();
    }
}
