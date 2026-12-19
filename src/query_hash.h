#pragma once

#include <postgres.h>
#include <utils/timestamp.h>
#include <storage/lwlock.h>

#define PGTRACE_REQUEST_ID_LEN 64
#define PGTRACE_NAME_LEN 64       /* app name / database fields */
#define PGTRACE_LATENCY_BUCKETS 100

/* Written raw to the dump file: changing this struct's layout requires bumping
 * PGTRACE_DUMP_FORMAT in persist.c (the size check misses same-size changes). */
typedef struct QueryStats
{
    uint64 fingerprint;
    uint64 calls;
    uint64 errors;
    double total_time_ms;
    double max_time_ms;
    TimestampTz first_seen;
    TimestampTz last_seen;
    bool valid;

    bool is_new;
    bool is_anomalous;
    uint64 empty_app_count;
    uint64 total_rows_scanned;
    uint64 total_rows_returned;

    char last_request_id[PGTRACE_REQUEST_ID_LEN];
    char last_app_name[PGTRACE_NAME_LEN];
    char last_user[NAMEDATALEN];
    char last_database[PGTRACE_NAME_LEN];

    double latency_samples[PGTRACE_LATENCY_BUCKETS];
    uint32 sample_pos;
    uint32 sample_count;

    double sum_avg_contrib; /* this entry's current avg, as counted in baseline_sum */
} QueryStats;

/*
 * Shared-memory layout (sizes come from PGC_POSTMASTER GUCs, see guc.c):
 *   PgTraceQueryHash header
 *   QueryStats entries[2 * pgtrace_max_queries]          (at MAXALIGN(sizeof header))
 *   char text[2 * pgtrace_max_queries][pgtrace_max_query_text_len]
 * Each backend derives its own pointers to entries/texts from the base address;
 * no pointers are stored in shared memory.
 */
typedef struct PgTraceQueryHash
{
    uint64 num_entries;
    uint64 collisions;
    uint64 dropped;         /* inserts refused: no victim to evict (should stay 0) */
    uint64 evicted;         /* entries evicted to make room for new queries */
    double baseline_sum;    /* sum of entries' sum_avg_contrib */
    uint64 baseline_count;  /* number of entries contributing to baseline_sum */
} PgTraceQueryHash;

extern PgTraceQueryHash *pgtrace_query_hash;

Size pgtrace_hash_shmem_size(void);
void pgtrace_hash_request_shmem(void);
void pgtrace_hash_startup(void);
/* norm_text is NULL or already clipped by the parse cache to fit a text slot. */
void pgtrace_hash_record(uint64 fingerprint, const char *norm_text, double duration_ms,
                         const char *app_name, const char *user_name, const char *db_name,
                         const char *req_id, uint64 rows_scanned, uint64 rows_returned,
                         bool is_new);
void pgtrace_hash_record_error(uint64 fingerprint, const char *norm_text, bool is_new);
uint32 pgtrace_hash_table_size(void);
QueryStats *pgtrace_hash_entry(uint32 slot);
const char *pgtrace_hash_entry_text(uint32 slot);
bool pgtrace_hash_lookup_text(uint64 fingerprint, char *buf, Size buflen);
uint64 pgtrace_hash_count(void);
uint64 pgtrace_hash_dropped(void);
uint64 pgtrace_hash_evicted(void);
void pgtrace_hash_reset(void);
double pgtrace_hash_get_baseline_latency(void);
int pgtrace_hash_snapshot(QueryStats **out, char **texts, bool nowait, uint32 *n);
bool pgtrace_hash_insert_loaded(const QueryStats *e, const char *text, int text_len);
