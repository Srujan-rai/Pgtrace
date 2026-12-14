#include <postgres.h>
#include "pgtrace.h"
#include "storage/shmem.h"
#include "storage/lwlock.h"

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

    pgtrace_hash_startup();

    pgtrace_known_startup();

    pgtrace_slow_query_startup();

    pgtrace_error_startup();

    pgtrace_audit_startup();
}
