#pragma once

#include <postgres.h>
#include <utils/timestamp.h>

/* Written raw to the dump file: changing this struct's layout requires bumping
 * PGTRACE_DUMP_FORMAT in persist.c. */
typedef struct KnownEntry
{
    uint64 fingerprint;     /* 0 = empty slot */
    TimestampTz first_seen;
} KnownEntry;

typedef struct PgTraceKnown
{
    uint64 num_entries;
    uint64 dropped;         /* fingerprints not remembered because the set was full */
} PgTraceKnown;

extern PgTraceKnown *pgtrace_known;

Size pgtrace_known_shmem_size(void);
void pgtrace_known_request_shmem(void);
void pgtrace_known_startup(void);
bool pgtrace_known_note(uint64 fingerprint);
uint64 pgtrace_known_count(void);
uint64 pgtrace_known_dropped(void);
void pgtrace_known_reset(void);
uint32 pgtrace_known_snapshot(KnownEntry *out, uint32 max);
bool pgtrace_known_snapshot_nowait(KnownEntry *out, uint32 max, uint32 *n);
bool pgtrace_known_insert_loaded(const KnownEntry *e);
