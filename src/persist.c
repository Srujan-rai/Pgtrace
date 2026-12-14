#include <postgres.h>
#include <unistd.h>
#include <miscadmin.h>
#include <pgstat.h>
#include <port/pg_crc32c.h>
#include <postmaster/bgworker.h>
#include <postmaster/interrupt.h>
#include <storage/latch.h>
#include <storage/fd.h>
#include <storage/ipc.h>
#include <utils/guc.h>
#if PG_VERSION_NUM >= 170000
#include <utils/wait_event.h>
#endif
#include "pgtrace.h"

/*
 * Dump file for query stats and the known-query set, so both survive restarts.
 *
 * Layout: PersistHeader, then n_stats x {QueryStats; uint32 text_len; text bytes
 * (no terminator)}, then n_known x KnownEntry, then a pg_crc32c over everything
 * before it. Written to a per-pid temp file and moved into place with
 * durable_rename. The file holds normalized text and the same names the views
 * show, never literal values.
 *
 * Nothing here may ERROR out of startup or shutdown: problems are LOGged and the
 * file is ignored (load) or not written (save). Memory comes from malloc, so it
 * works the same in the postmaster (no transaction, no resource owner) and in a
 * background worker, and a big table never trips palloc's 1GB limit. No pgtrace
 * lock is ever held during file I/O: entries are snapshotted first.
 */

#define PGTRACE_DUMP_MAGIC 0x50475452 /* "PGTR" */
#define PGTRACE_DUMP_FORMAT 1 /* bump on any QueryStats / KnownEntry layout change */
#define PGTRACE_DUMP_MAX_TEXT 8192 /* max pgtrace.max_query_text_len */

typedef struct PersistHeader
{
    uint32 magic;
    uint32 format;
    uint32 pg_version_num;
    uint32 sizeof_query_stats;
    uint32 n_stats;
    uint32 n_known;
} PersistHeader;

typedef struct DumpWriter
{
    FILE *f;
    pg_crc32c crc;
    bool ok;
} DumpWriter;

static void
dump_write(DumpWriter *w, const void *p, size_t n)
{
    if (!w->ok || n == 0)
        return;
    if (fwrite(p, 1, n, w->f) != n)
    {
        w->ok = false;
        return;
    }
    COMP_CRC32C(w->crc, p, n);
}

/* qsort_arg comparator over snapshot indexes: calls desc, then last_seen desc. */
static int
hotness_cmp(const void *a, const void *b, void *arg)
{
    const QueryStats *stats = (const QueryStats *)arg;
    const QueryStats *x = &stats[*(const uint32 *)a];
    const QueryStats *y = &stats[*(const uint32 *)b];

    if (x->calls != y->calls)
        return x->calls > y->calls ? -1 : 1;
    if (x->last_seen != y->last_seen)
        return x->last_seen > y->last_seen ? -1 : 1;
    return 0;
}

/*
 * Snapshots the stats table and known set, then writes them to the dump file.
 * Does nothing when pgtrace.save is off. Failures are LOGged, never raised.
 */
void
pgtrace_persist_save(void)
{
    char tmpfile[MAXPGPATH];
    QueryStats *stats = NULL;
    char *texts = NULL;
    KnownEntry *known = NULL;
    uint32 max_stats = (uint32)pgtrace_max_queries;
    uint32 max_known = (uint32)pgtrace_max_known_queries;
    uint32 *order = NULL;
    PersistHeader hdr;
    DumpWriter w;
    uint32 i;

    if (!pgtrace_save || !pgtrace_query_hash || !pgtrace_known)
        return;

    stats = malloc(sizeof(QueryStats) * (Size)max_stats);
    texts = malloc((Size)max_stats * (Size)pgtrace_max_query_text_len);
    known = malloc(sizeof(KnownEntry) * (Size)max_known);
    order = malloc(sizeof(uint32) * (Size)max_stats);
    if (!stats || !texts || !known || !order)
    {
        ereport(LOG,
                (errmsg("pgtrace: out of memory, not saving \"%s\"", PGTRACE_DUMP_FILE)));
        goto done;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = PGTRACE_DUMP_MAGIC;
    hdr.format = PGTRACE_DUMP_FORMAT;
    hdr.pg_version_num = PG_VERSION_NUM;
    hdr.sizeof_query_stats = sizeof(QueryStats);
    /*
     * Each snapshot takes and releases its own lock; never nested, no I/O inside.
     * The postmaster (shutdown save) has no PGPROC, so it cannot wait for a lock:
     * after an immediate shutdown a killed backend may have left one held, and its
     * data may be torn. Then skip the save and keep the previous file.
     */
    if (!IsUnderPostmaster)
    {
        if (!pgtrace_hash_snapshot_nowait(stats, texts, max_stats, &hdr.n_stats) ||
            !pgtrace_known_snapshot_nowait(known, max_known, &hdr.n_known))
        {
            ereport(LOG,
                    (errmsg("pgtrace: lock held by a terminated process, skipping save of \"%s\"",
                            PGTRACE_DUMP_FILE)));
            goto done;
        }
    }
    else
    {
        hdr.n_stats = pgtrace_hash_snapshot(stats, texts, max_stats);
        hdr.n_known = pgtrace_known_snapshot(known, max_known);
    }

    /* Hottest first, so a server restarted with a smaller max_queries keeps them. */
    for (i = 0; i < hdr.n_stats; i++)
        order[i] = i;
    qsort_arg(order, hdr.n_stats, sizeof(uint32), hotness_cmp, stats);

    snprintf(tmpfile, sizeof(tmpfile), "%s.tmp.%d", PGTRACE_DUMP_FILE, (int)MyProcPid);
    w.f = AllocateFile(tmpfile, PG_BINARY_W);
    if (w.f == NULL)
    {
        ereport(LOG,
                (errcode_for_file_access(),
                 errmsg("pgtrace: could not create file \"%s\": %m", tmpfile)));
        goto done;
    }
    w.ok = true;
    INIT_CRC32C(w.crc);

    dump_write(&w, &hdr, sizeof(hdr));
    for (i = 0; i < hdr.n_stats; i++)
    {
        const char *text = texts + (Size)order[i] * (Size)pgtrace_max_query_text_len;
        uint32 len = (uint32)strlen(text);

        dump_write(&w, &stats[order[i]], sizeof(QueryStats));
        dump_write(&w, &len, sizeof(len));
        dump_write(&w, text, len);
    }
    dump_write(&w, known, sizeof(KnownEntry) * (Size)hdr.n_known);

    FIN_CRC32C(w.crc);
    if (w.ok && fwrite(&w.crc, 1, sizeof(w.crc), w.f) != sizeof(w.crc))
        w.ok = false;

    if (!w.ok)
    {
        ereport(LOG,
                (errcode_for_file_access(),
                 errmsg("pgtrace: could not write file \"%s\": %m", tmpfile)));
        FreeFile(w.f);
        unlink(tmpfile);
        goto done;
    }
    if (FreeFile(w.f) != 0)
    {
        ereport(LOG,
                (errcode_for_file_access(),
                 errmsg("pgtrace: could not close file \"%s\": %m", tmpfile)));
        unlink(tmpfile);
        goto done;
    }

    /* fsyncs the temp file, renames, fsyncs the directory; LOGs on failure. */
    if (durable_rename(tmpfile, PGTRACE_DUMP_FILE, LOG) != 0)
        unlink(tmpfile);

done:
    free(stats);
    free(texts);
    free(known);
    free(order);
}

/* on_shmem_exit callback, registered in the postmaster: save on clean shutdown only. */
void
pgtrace_persist_shmem_exit(int code, Datum arg)
{
    if (code != 0)
        return;
    pgtrace_persist_save();
}

typedef struct DumpReader
{
    FILE *f;
    pg_crc32c crc;
} DumpReader;

static bool
dump_read(DumpReader *r, void *p, size_t n)
{
    if (n == 0)
        return true;
    if (fread(p, 1, n, r->f) != n)
        return false;
    COMP_CRC32C(r->crc, p, n);
    return true;
}

/*
 * One pass over the file. With apply false it only validates (structure, counts,
 * CRC, no trailing bytes); with apply true it inserts into shared memory. Returns
 * NULL on success, else the reason the file is unusable. Skipped counts are set in
 * the apply pass only.
 */
static const char *
read_dump(FILE *f, bool apply, uint32 *loaded_stats, uint32 *skipped_stats,
          uint32 *clipped_texts, uint32 *loaded_known, uint32 *skipped_known)
{
    DumpReader r;
    PersistHeader hdr;
    QueryStats e;
    char text[PGTRACE_DUMP_MAX_TEXT + 1];
    pg_crc32c file_crc;
    uint32 i;

    r.f = f;
    INIT_CRC32C(r.crc);

    if (!dump_read(&r, &hdr, sizeof(hdr)))
        return "file is truncated";
    if (hdr.magic != PGTRACE_DUMP_MAGIC)
        return "bad magic number";
    if (hdr.format != PGTRACE_DUMP_FORMAT)
        return "unsupported format version";
    if (hdr.pg_version_num != PG_VERSION_NUM)
        return "written by a different PostgreSQL version";
    if (hdr.sizeof_query_stats != sizeof(QueryStats))
        return "written by an incompatible build";

    for (i = 0; i < hdr.n_stats; i++)
    {
        uint32 len;

        if (!dump_read(&r, &e, sizeof(e)) || !dump_read(&r, &len, sizeof(len)))
            return "file is truncated";
        if (len > PGTRACE_DUMP_MAX_TEXT || !dump_read(&r, text, len))
            return "file is truncated or corrupt";
        if (!e.valid || e.fingerprint == 0 ||
            e.sample_pos >= PGTRACE_LATENCY_BUCKETS ||
            e.sample_count > PGTRACE_LATENCY_BUCKETS)
            return "corrupt query entry";
        if (!apply)
            continue;

        text[len] = '\0';
        /* Fixed-width names come back as written; make sure they are terminated. */
        e.last_request_id[sizeof(e.last_request_id) - 1] = '\0';
        e.last_app_name[sizeof(e.last_app_name) - 1] = '\0';
        e.last_user[sizeof(e.last_user) - 1] = '\0';
        e.last_database[sizeof(e.last_database) - 1] = '\0';

        /*
         * pgtrace.max_query_text_len was lowered. The postmaster has no database
         * encoding, so the text cannot be clipped on a character boundary here;
         * store it empty instead, and the next execution fills it in, clipped
         * correctly by the backend.
         */
        if ((int)len >= pgtrace_max_query_text_len)
        {
            len = 0;
            (*clipped_texts)++;
        }

        if (pgtrace_hash_insert_loaded(&e, text, (int)len))
            (*loaded_stats)++;
        else
            (*skipped_stats)++;
    }

    for (i = 0; i < hdr.n_known; i++)
    {
        KnownEntry k;

        if (!dump_read(&r, &k, sizeof(k)))
            return "file is truncated";
        if (k.fingerprint == 0)
            return "corrupt known entry";
        if (!apply)
            continue;
        if (pgtrace_known_insert_loaded(&k))
            (*loaded_known)++;
        else
            (*skipped_known)++;
    }

    FIN_CRC32C(r.crc);
    if (fread(&file_crc, 1, sizeof(file_crc), f) != sizeof(file_crc))
        return "file is truncated";
    if (!EQ_CRC32C(file_crc, r.crc))
        return "checksum mismatch";
    if (fgetc(f) != EOF)
        return "trailing data after checksum";

    return NULL;
}

/*
 * Removes pg_stat/pgtrace.stat.tmp.<pid> files left by a process that died while
 * saving. Called from the postmaster at load time, when no saver can be running.
 */
static void
remove_stale_temp_files(void)
{
    DIR *dir;
    struct dirent *de;
    const char *prefix = "pgtrace.stat.tmp.";
    char path[MAXPGPATH];

    dir = AllocateDir("pg_stat");
    if (dir == NULL)
        return;
    while ((de = ReadDirExtended(dir, "pg_stat", LOG)) != NULL)
    {
        if (strncmp(de->d_name, prefix, strlen(prefix)) != 0)
            continue;
        snprintf(path, sizeof(path), "pg_stat/%s", de->d_name);
        if (unlink(path) != 0 && errno != ENOENT)
            ereport(LOG,
                    (errcode_for_file_access(),
                     errmsg("pgtrace: could not remove file \"%s\": %m", path)));
    }
    FreeDir(dir);
}

/*
 * Loads the dump file into freshly created shared memory (postmaster, at start and
 * after crash reinitialisation). The whole file is validated before anything is
 * inserted. A missing file is normal; a bad one is LOGged and ignored, never fatal.
 * Entries beyond the current capacity are skipped. The file is kept: after a crash
 * the last saved copy is loaded again.
 */
void
pgtrace_persist_load(void)
{
    FILE *f;
    const char *bad;
    uint32 loaded_stats = 0;
    uint32 skipped_stats = 0;
    uint32 clipped_texts = 0;
    uint32 loaded_known = 0;
    uint32 skipped_known = 0;

    remove_stale_temp_files();

    if (!pgtrace_save || !pgtrace_query_hash || !pgtrace_known)
        return;

    f = AllocateFile(PGTRACE_DUMP_FILE, PG_BINARY_R);
    if (f == NULL)
    {
        if (errno != ENOENT)
            ereport(LOG,
                    (errcode_for_file_access(),
                     errmsg("pgtrace: ignoring file \"%s\": could not open: %m",
                            PGTRACE_DUMP_FILE)));
        return;
    }

    bad = read_dump(f, false, NULL, NULL, NULL, NULL, NULL);
    if (bad == NULL)
    {
        if (fseek(f, 0, SEEK_SET) != 0)
            bad = "could not rewind";
        else
            bad = read_dump(f, true, &loaded_stats, &skipped_stats, &clipped_texts,
                            &loaded_known, &skipped_known);
        if (bad != NULL)
        {
            /* Changed under us between passes: drop whatever got in. */
            pgtrace_hash_reset();
            pgtrace_known_reset();
        }
    }
    FreeFile(f);

    if (bad != NULL)
    {
        ereport(LOG,
                (errmsg("pgtrace: ignoring file \"%s\": %s", PGTRACE_DUMP_FILE, bad)));
        return;
    }

    ereport(LOG,
            (errmsg("pgtrace: loaded %u queries and %u known query ids from \"%s\"",
                    loaded_stats, loaded_known, PGTRACE_DUMP_FILE)));
    if (skipped_stats > 0 || skipped_known > 0)
        ereport(LOG,
                (errmsg("pgtrace: skipped %u queries and %u known query ids from \"%s\" (over pgtrace.max_queries / pgtrace.max_known_queries, or duplicate)",
                        skipped_stats, skipped_known, PGTRACE_DUMP_FILE)));
    if (clipped_texts > 0)
        ereport(LOG,
                (errmsg("pgtrace: %u loaded query texts were longer than pgtrace.max_query_text_len and are empty until the query runs again",
                        clipped_texts)));
}

/*
 * Background worker "pgtrace saver": writes the dump file every
 * pgtrace.save_interval seconds, so a crash (no shutdown save) loses at most one
 * interval. Interval 0 turns periodic saves off; the worker then only waits for
 * signals. SIGTERM exits without saving: on a clean shutdown the postmaster saves
 * after all backends are gone, which is more complete. pgtrace_persist_save()
 * uses malloc and AllocateFile/durable_rename, which need no transaction or
 * resource owner, and it re-checks pgtrace.save on every call.
 */
void
pgtrace_saver_register(void)
{
    BackgroundWorker worker;

    memset(&worker, 0, sizeof(worker));
    /* A connection to no database (like the logical replication launcher) only so
     * the worker gets a backend status entry and shows in pg_stat_activity. */
    worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker.bgw_start_time = BgWorkerStart_ConsistentState;
    worker.bgw_restart_time = 60;
    strlcpy(worker.bgw_library_name, "pgtrace", BGW_MAXLEN);
    strlcpy(worker.bgw_function_name, "pgtrace_saver_main", BGW_MAXLEN);
    strlcpy(worker.bgw_name, "pgtrace saver", BGW_MAXLEN);
    strlcpy(worker.bgw_type, "pgtrace saver", BGW_MAXLEN);
    RegisterBackgroundWorker(&worker);
}

void
pgtrace_saver_main(Datum arg)
{
    TimestampTz last_save;
    uint32 wait_event;

    pqsignal(SIGHUP, SignalHandlerForConfigReload);
    pqsignal(SIGTERM, SignalHandlerForShutdownRequest);
    BackgroundWorkerUnblockSignals();
    BackgroundWorkerInitializeConnection(NULL, NULL, 0);

#if PG_VERSION_NUM >= 170000
    wait_event = WaitEventExtensionNew("PgTraceSaverMain");
#else
    wait_event = PG_WAIT_EXTENSION;
#endif

    last_save = GetCurrentTimestamp();
    for (;;)
    {
        int flags = WL_LATCH_SET | WL_EXIT_ON_PM_DEATH;
        long timeout = -1;

        if (ShutdownRequestPending)
            proc_exit(0);
        if (ConfigReloadPending)
        {
            ConfigReloadPending = false;
            ProcessConfigFile(PGC_SIGHUP);
        }

        if (pgtrace_save_interval > 0)
        {
            TimestampTz now = GetCurrentTimestamp();
            long interval_ms = (long)pgtrace_save_interval * 1000L;
            long elapsed_ms = TimestampDifferenceMilliseconds(last_save, now);

            if (elapsed_ms >= interval_ms)
            {
                pgtrace_persist_save();
                last_save = GetCurrentTimestamp();
                elapsed_ms = 0;
            }
            timeout = interval_ms - elapsed_ms;
            flags |= WL_TIMEOUT;
        }

        (void)WaitLatch(MyLatch, flags, timeout, wait_event);
        ResetLatch(MyLatch);
        /* Absorbs proc-signal barriers: DROP DATABASE waits for every process. */
        CHECK_FOR_INTERRUPTS();
    }
}
