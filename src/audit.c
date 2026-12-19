#include <postgres.h>
#include <storage/shmem.h>
#include <storage/lwlock.h>
#include <utils/timestamp.h>
#include <miscadmin.h>
#include "audit.h"

AuditEventBuffer *pgtrace_audit_buffer = NULL;
static LWLock *audit_lock = NULL;

void pgtrace_audit_request_shmem(void)
{
    RequestAddinShmemSpace(sizeof(AuditEventBuffer));
    RequestNamedLWLockTranche("pgtrace_audit", 1);
}

void pgtrace_audit_startup(void)
{
    bool found;

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);

    pgtrace_audit_buffer = ShmemInitStruct(
        "pgtrace_audit_buffer",
        sizeof(AuditEventBuffer),
        &found);

    if (!found)
    {
        memset(pgtrace_audit_buffer, 0, sizeof(AuditEventBuffer));
    }

    LWLockRelease(AddinShmemInitLock);
    audit_lock = &GetNamedLWLockTranche("pgtrace_audit")->lock;
}

void pgtrace_audit_record(uint64 fingerprint, AuditOpType op_type,
                          const char *user, const char *database,
                          int64 rows_affected, double duration_ms)
{
    AuditEvent *entry;

    if (!pgtrace_audit_buffer)
        return;

    LWLockAcquire(audit_lock, LW_EXCLUSIVE);

    entry = &pgtrace_audit_buffer->entries[pgtrace_audit_buffer->write_pos];

    entry->fingerprint = fingerprint;
    entry->op_type = op_type;
    entry->rows_affected = rows_affected;
    entry->duration_ms = duration_ms;
    entry->timestamp = GetCurrentTimestamp();
    entry->valid = true;

    strlcpy(entry->user, user ? user : "", sizeof(entry->user));
    strlcpy(entry->database, database ? database : "", sizeof(entry->database));

    pgtrace_audit_buffer->total_events++;

    pgtrace_audit_buffer->write_pos =
        (pgtrace_audit_buffer->write_pos + 1) % PGTRACE_AUDIT_BUFFER_SIZE;

    LWLockRelease(audit_lock);
}

void
pgtrace_audit_reset(void)
{
    if (!pgtrace_audit_buffer)
        return;

    LWLockAcquire(audit_lock, LW_EXCLUSIVE);
    memset(pgtrace_audit_buffer, 0, sizeof(AuditEventBuffer));
    LWLockRelease(audit_lock);
}

uint32
pgtrace_audit_count(void)
{
    uint32 count;

    if (!pgtrace_audit_buffer)
        return 0;

    LWLockAcquire(audit_lock, LW_SHARED);

    count = (uint32)Min(pgtrace_audit_buffer->total_events, PGTRACE_AUDIT_BUFFER_SIZE);
    LWLockRelease(audit_lock);

    return count;
}
