#include <postgres.h>
#include <executor/executor.h>
#include <executor/instrument.h>
#include <utils/timestamp.h>
#include <tcop/utility.h>
#include <miscadmin.h>
#include <catalog/pg_authid.h>
#include <commands/dbcommands.h>
#include <nodes/parsenodes.h>
#include <nodes/nodeFuncs.h>
#include <access/parallel.h>
#include <access/xact.h>
#include <parser/analyze.h>
#include <mb/pg_wchar.h>
#include <utils/hsearch.h>
#include <utils/memutils.h>
#include "pgtrace.h"
#include "normalize.h"

static ExecutorStart_hook_type prev_ExecutorStart = NULL;
static ExecutorRun_hook_type prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;
static ExecutorEnd_hook_type prev_ExecutorEnd = NULL;
static post_parse_analyze_hook_type prev_post_parse_analyze = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;

/*
 * The EXPLAIN now running, if the innermost utility statement is one, for the
 * parse-text gate below: its source string and its location in it (NULL / -1
 * otherwise). Saved/restored around each ProcessUtility call, so nested utilities
 * (a DO block running EXPLAIN) unwind correctly, including on error.
 */
static const char *utility_source = NULL;
static int utility_location = -1;

/*
 * The text of this statement alone: sourceText may hold several statements (a
 * multi-statement simple query, a function body), so clip it to the statement's
 * location when the planner recorded one. Returns a palloc'd string or NULL.
 * Only used as hash input for the queryId == 0 fallback; never stored.
 */
static char *
pgtrace_statement_text(QueryDesc *qd)
{
    const char *src = qd->sourceText;
    int loc = 0;
    int len;
    int srclen;

    if (!src)
        return NULL;

    srclen = (int)strlen(src);
    len = srclen;
    if (qd->plannedstmt && qd->plannedstmt->stmt_location >= 0 &&
        qd->plannedstmt->stmt_location <= srclen)
    {
        loc = qd->plannedstmt->stmt_location;
        len = qd->plannedstmt->stmt_len;
        if (len <= 0 || len > srclen - loc)
            len = srclen - loc;
    }

    return pnstrdup(src + loc, len);
}

/*
 * Identity of a query: the core's queryId when it was computed (EnableQueryId() in
 * _PG_init makes that the default), else a fingerprint of the hand-normalized text.
 */
uint64
pgtrace_query_identity(QueryDesc *qd)
{
    uint64 id = 0;
    char *text;

    if (qd->plannedstmt)
        id = (uint64)qd->plannedstmt->queryId;
    if (id != 0)
        return id;

    text = pgtrace_statement_text(qd);
    if (!text)
        return 0;
    id = pgtrace_compute_fingerprint(text);
    pfree(text);
    return id;
}

/*
 * Backend-local cache of queryId -> normalized query text, filled at parse
 * analysis. Parsing alone never touches shared memory (so statements that are
 * only parsed or prepared cannot use up pgtrace.max_queries); ExecutorEnd takes
 * the text from here when it creates a shared entry. Bounded: when full, the
 * whole cache is thrown away and started again.
 */
#define PGTRACE_PARSE_CACHE_MAX 256

typedef struct ParseTextEntry
{
    uint64 query_id;    /* hash key */
    char *text;         /* allocated in parse_cache_cxt, already clipped */
} ParseTextEntry;

static MemoryContext parse_cache_cxt = NULL;
static HTAB *parse_cache = NULL;

static void
parse_cache_create(void)
{
    HASHCTL ctl;

    if (!parse_cache_cxt)
        parse_cache_cxt = AllocSetContextCreate(TopMemoryContext,
                                                "pgtrace parse text cache",
                                                ALLOCSET_DEFAULT_SIZES);

    memset(&ctl, 0, sizeof(ctl));
    ctl.keysize = sizeof(uint64);
    ctl.entrysize = sizeof(ParseTextEntry);
    ctl.hcxt = parse_cache_cxt;
    parse_cache = hash_create("pgtrace parse text cache", PGTRACE_PARSE_CACHE_MAX,
                              &ctl, HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
}

static const char *
parse_cache_lookup(uint64 query_id)
{
    ParseTextEntry *entry;

    if (!parse_cache)
        return NULL;
    entry = (ParseTextEntry *) hash_search(parse_cache, &query_id, HASH_FIND, NULL);
    return entry ? entry->text : NULL;
}

static void
parse_cache_store(uint64 query_id, const char *text, int len)
{
    ParseTextEntry *entry;
    bool found;
    char *copy;

    if (!parse_cache)
        parse_cache_create();
    else if (hash_get_num_entries(parse_cache) >= PGTRACE_PARSE_CACHE_MAX)
    {
        /* Resetting the context also frees the table (it lives in a child context). */
        MemoryContextReset(parse_cache_cxt);
        parse_cache = NULL;
        parse_cache_create();
    }

    copy = MemoryContextAlloc(parse_cache_cxt, len + 1);
    memcpy(copy, text, len);
    copy[len] = '\0';

    entry = (ParseTextEntry *) hash_search(parse_cache, &query_id, HASH_ENTER, &found);
    entry->text = copy;
}

/*
 * Stored query text is produced here, as pg_stat_statements does: from the parser's
 * constant locations (JumbleState), so every literal (quoted, dollar-quoted, E'',
 * numeric in any syntax) becomes $n. Kept only in the backend-local cache.
 */
static void
pgtrace_post_parse_analyze(ParseState *pstate, Query *query, JumbleState *jstate)
{
    uint64 query_id;
    int loc;
    int len;
    const char *src;
    char *text;

    if (prev_post_parse_analyze)
        prev_post_parse_analyze(pstate, query, jstate);

    query_id = (uint64)query->queryId;
    if (!pgtrace_enabled || IsParallelWorker() || !pgtrace_query_hash || !jstate || query_id == 0 ||
        query->commandType == CMD_UTILITY || !pstate->p_sourcetext)
        return;

    if (parse_cache_lookup(query_id))
        return;

    /*
     * EXPLAIN (PG 15-17) runs parse analysis on its inner query with the EXPLAIN's
     * source string but no location for the inner statement (0/0), so the text would
     * be the whole "EXPLAIN ..." and could label the row for good, although plain
     * EXPLAIN never executes it. Skip that one parse: it uses the running EXPLAIN's
     * source string (statements inside a function body or dynamic SQL parse their own
     * strings) and starts no later than the EXPLAIN does. Left empty, the text is
     * filled in by the next execution that has it. Where the server records the inner
     * statement's own location (PG 18), it starts after the keyword and is kept.
     * PREPARE / CREATE TABLE AS / DECLARE keep their text, as pg_stat_statements
     * does: that statement is what executes.
     */
    if (utility_source != NULL && pstate->p_sourcetext == utility_source &&
        query->stmt_location <= Max(utility_location, 0))
        return;

    loc = query->stmt_location;
    len = query->stmt_len;
    src = CleanQuerytext(pstate->p_sourcetext, &loc, &len);
    if (jstate->clocations_count > 0)
        text = pgtrace_generate_normalized_query(jstate, src, loc, &len);
    else
        text = pnstrdup(src, len);

    len = pg_mbcliplen(text, len, pgtrace_max_query_text_len - 1);
    parse_cache_store(query_id, text, len);
    pfree(text);
}

/*
 * Set when an executor error has been recorded, so that the enclosing executors the
 * error unwinds through (nested statements) do not record it again. Cleared when the
 * next executor starts.
 */
static bool error_attributed = false;

/*
 * Parallel workers run the leader's plan (same queryId) without parse analysis.
 * Like pg_stat_statements, record nothing in them: the leader's ExecutorEnd
 * accounts for the whole statement once.
 */
static inline bool
pgtrace_tracking(void)
{
    return pgtrace_enabled && pgtrace_query_hash != NULL && !IsParallelWorker();
}

/*
 * Plain EXPLAIN (no ANALYZE) runs ExecutorStart and ExecutorEnd without executing
 * anything: not a call, so it is neither instrumented nor recorded.
 */
static inline bool
pgtrace_explain_only(QueryDesc *queryDesc)
{
    return queryDesc->estate != NULL &&
           (queryDesc->estate->es_top_eflags & EXEC_FLAG_EXPLAIN_ONLY) != 0;
}

static void
pgtrace_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
    bool explain_only = (eflags & EXEC_FLAG_EXPLAIN_ONLY) != 0;

    /* Row counts per plan node (no timing), so ExecutorEnd can total tuples scanned. */
    if (pgtrace_tracking() && !explain_only)
        queryDesc->instrument_options |= INSTRUMENT_ROWS;

    if (prev_ExecutorStart)
        prev_ExecutorStart(queryDesc, eflags);
    else
        standard_ExecutorStart(queryDesc, eflags);

    if (!pgtrace_tracking() || explain_only)
        return;

    error_attributed = false;

    /* Statement timing (Run + Finish), as pg_stat_statements does. */
    if (queryDesc->totaltime == NULL)
    {
        MemoryContext oldcxt = MemoryContextSwitchTo(queryDesc->estate->es_query_cxt);

        queryDesc->totaltime = InstrAlloc(1, INSTRUMENT_ALL, false);
        MemoryContextSwitchTo(oldcxt);
    }
}

/*
 * Called in PG_CATCH while an error unwinds through ExecutorRun/ExecutorFinish. The
 * innermost executor records it; lock-only, no catalog access, no palloc.
 */
static void
pgtrace_record_error(uint64 fp)
{
    uint32 sqlstate;
    bool is_new;

    if (!pgtrace_enabled || error_attributed || fp == 0)
        return;
    error_attributed = true;

    sqlstate = (uint32)geterrcode();
    pgtrace_error_record(fp, sqlstate);
    /* Before the hash lock: known-set and hash locks are never nested. */
    /* Note-then-record is not atomic: a concurrent first run may briefly see
     * is_new on the stats row before/after ours; harmless and transient. */
    is_new = pgtrace_known_note(fp);
    /* Text for an entry this error creates: HASH_FIND does not allocate. */
    pgtrace_hash_record_error(fp, parse_cache_lookup(fp), is_new);
    pgtrace_metrics_record_failure();
}

/*
 * The flag only has to survive the unwind from the innermost catch out through the
 * enclosing ones, all of which run before the (sub)transaction abort. Clearing it there
 * means an error caught by an exception block (which always aborts its subtransaction)
 * cannot hide a later error of the enclosing statement.
 */
static void
pgtrace_xact_callback(XactEvent event, void *arg)
{
    if (event == XACT_EVENT_ABORT || event == XACT_EVENT_PARALLEL_ABORT)
        error_attributed = false;
}

static void
pgtrace_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                         SubTransactionId parentSubid, void *arg)
{
    if (event == SUBXACT_EVENT_ABORT_SUB)
        error_attributed = false;
}

#if PG_VERSION_NUM >= 180000
static void
pgtrace_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
#else
static void
pgtrace_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count,
                    bool execute_once)
#endif
{
    volatile uint64 fp = 0;

    /* Computed before PG_TRY: the queryId == 0 fallback pallocs. */
    if (pgtrace_tracking())
    {
        fp = pgtrace_query_identity(queryDesc);
        /* A new entry is never an unwind, so an earlier (caught) error is behind us. */
        error_attributed = false;
    }

    PG_TRY();
    {
#if PG_VERSION_NUM >= 180000
        if (prev_ExecutorRun)
            prev_ExecutorRun(queryDesc, direction, count);
        else
            standard_ExecutorRun(queryDesc, direction, count);
#else
        if (prev_ExecutorRun)
            prev_ExecutorRun(queryDesc, direction, count, execute_once);
        else
            standard_ExecutorRun(queryDesc, direction, count, execute_once);
#endif
    }
    PG_CATCH();
    {
        pgtrace_record_error(fp);
        PG_RE_THROW();
    }
    PG_END_TRY();
}

static void
pgtrace_ExecutorFinish(QueryDesc *queryDesc)
{
    volatile uint64 fp = 0;

    if (pgtrace_tracking())
    {
        fp = pgtrace_query_identity(queryDesc);
        error_attributed = false;
    }

    PG_TRY();
    {
        if (prev_ExecutorFinish)
            prev_ExecutorFinish(queryDesc);
        else
            standard_ExecutorFinish(queryDesc);
    }
    PG_CATCH();
    {
        pgtrace_record_error(fp);
        PG_RE_THROW();
    }
    PG_END_TRY();
}

/*
 * Copies src (NULL means empty) into dst, cut to dstsize - 1 bytes on a character
 * boundary and NUL-terminated. pg_mbcliplen does not allocate.
 */
static void
pgtrace_clip_copy(char *dst, Size dstsize, const char *src)
{
    int len;

    if (src == NULL)
    {
        dst[0] = '\0';
        return;
    }
    len = pg_mbcliplen(src, (int)strlen(src), (int)dstsize - 1);
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void
pgtrace_ProcessUtility(PlannedStmt *pstmt, const char *queryString, bool readOnlyTree,
                       ProcessUtilityContext context, ParamListInfo params,
                       QueryEnvironment *queryEnv, DestReceiver *dest, QueryCompletion *qc)
{
    const char *save_source = utility_source;
    int save_location = utility_location;

    if (IsA(pstmt->utilityStmt, ExplainStmt))
    {
        utility_source = queryString;
        utility_location = pstmt->stmt_location;
    }
    else
    {
        utility_source = NULL;
        utility_location = -1;
    }
    PG_TRY();
    {
        if (prev_ProcessUtility)
            prev_ProcessUtility(pstmt, queryString, readOnlyTree, context, params,
                                queryEnv, dest, qc);
        else
            standard_ProcessUtility(pstmt, queryString, readOnlyTree, context, params,
                                    queryEnv, dest, qc);
    }
    PG_FINALLY();
    {
        utility_source = save_source;
        utility_location = save_location;
    }
    PG_END_TRY();
}

/* Tuples read by scan nodes: returned plus those the node's quals filtered out. */
typedef struct ScanCount
{
    double tuples;
    bool found;
} ScanCount;

static bool
pgtrace_scan_walker(PlanState *ps, void *context)
{
    ScanCount *sc = (ScanCount *) context;

    if (ps == NULL)
        return false;

    switch (nodeTag(ps))
    {
        case T_SeqScanState:
        case T_SampleScanState:
        case T_IndexScanState:
        case T_IndexOnlyScanState:
        case T_BitmapHeapScanState:
        case T_TidScanState:
        case T_TidRangeScanState:
            sc->found = true;
            if (ps->instrument)
            {
                const Instrumentation *instr = ps->instrument;

                /* Completed loops plus the current one. Leave the live node's
                 * counters intact for EXPLAIN and other executor hooks. */
                sc->tuples += instr->ntuples + instr->tuplecount +
                              instr->nfiltered1 + instr->nfiltered2;
            }
            break;
        default:
            break;
    }

    return planstate_tree_walker(ps, pgtrace_scan_walker, context);
}

static void
pgtrace_ExecutorEnd(QueryDesc *queryDesc)
{
    double ms = 0.0;
    char app_name[PGTRACE_NAME_LEN];
    char user_name[NAMEDATALEN];
    char db_name[PGTRACE_NAME_LEN];
    char req_id[PGTRACE_REQUEST_ID_LEN];
    int64 rows_returned;
    int64 rows_scanned;
    uint64 fp;

    if (!pgtrace_tracking() || pgtrace_explain_only(queryDesc))
    {
        if (prev_ExecutorEnd)
            prev_ExecutorEnd(queryDesc);
        else
            standard_ExecutorEnd(queryDesc);
        return;
    }

    fp = pgtrace_query_identity(queryDesc);

    if (queryDesc->totaltime)
    {
        /* Make sure stats accumulation is done (as pg_stat_statements does). */
        InstrEndLoop(queryDesc->totaltime);
        ms = queryDesc->totaltime->total * 1000.0;
    }

    pgtrace_record_query(ms);

    if (fp != 0)
    {
        /* Clipped on a character boundary to the shared fields' sizes before any
         * lock is taken, so shared memory never holds a split multibyte character. */
        pgtrace_clip_copy(app_name, sizeof(app_name), application_name);
        pgtrace_clip_copy(user_name, sizeof(user_name), GetUserNameFromId(GetUserId(), false));
        pgtrace_clip_copy(db_name, sizeof(db_name), get_database_name(MyDatabaseId));
        pgtrace_clip_copy(req_id, sizeof(req_id), pgtrace_request_id);
        /* A cursor can run the executor several times before ExecutorEnd.
         * es_processed only describes the last fetch, which can even be empty. */
#if PG_VERSION_NUM >= 160000
        rows_returned = queryDesc->estate->es_total_processed;
#else
        rows_returned = queryDesc->totaltime ? (int64) queryDesc->totaltime->ntuples :
                                               queryDesc->estate->es_processed;
#endif

        rows_scanned = rows_returned;
        if (queryDesc->planstate)
        {
            ScanCount sc = {0.0, false};

            pgtrace_scan_walker(queryDesc->planstate, &sc);
            if (sc.found)
                rows_scanned = (int64) sc.tuples;
        }

        /* Recording can use the cached text directly. Neither call runs the parser. */
        {
            const char *cached = parse_cache_lookup(fp);
            /* Known lock is taken and released before the hash lock. */
            bool is_new = pgtrace_known_note(fp);

            pgtrace_hash_record(fp, cached, ms,
                                app_name, user_name, db_name, req_id,
                                rows_scanned, rows_returned, is_new);
        }

        if (ms > pgtrace_slow_query_ms)
        {
            pgtrace_slow_query_record(fp, ms,
                                      app_name, user_name, rows_returned);
        }

        if (pgtrace_enabled)
        {
            AuditOpType op_type = AUDIT_UNKNOWN;

            switch (queryDesc->operation)
            {
            case CMD_SELECT:
                op_type = AUDIT_SELECT;
                break;
            case CMD_INSERT:
                op_type = AUDIT_INSERT;
                break;
            case CMD_UPDATE:
                op_type = AUDIT_UPDATE;
                break;
            case CMD_DELETE:
                op_type = AUDIT_DELETE;
                break;
            case CMD_MERGE:
                op_type = AUDIT_MERGE;
                break;
            default:
                op_type = AUDIT_UNKNOWN;
                break;
            }

            pgtrace_audit_record(fp, op_type,
                                 user_name, db_name, rows_returned, ms);
        }
    }

    if (prev_ExecutorEnd)
        prev_ExecutorEnd(queryDesc);
    else
        standard_ExecutorEnd(queryDesc);
}
void pgtrace_init_hooks(void)
{
    RegisterXactCallback(pgtrace_xact_callback, NULL);
    RegisterSubXactCallback(pgtrace_subxact_callback, NULL);

    prev_ExecutorStart = ExecutorStart_hook;
    ExecutorStart_hook = pgtrace_ExecutorStart;

    prev_ExecutorRun = ExecutorRun_hook;
    ExecutorRun_hook = pgtrace_ExecutorRun;

    prev_ExecutorFinish = ExecutorFinish_hook;
    ExecutorFinish_hook = pgtrace_ExecutorFinish;

    prev_ExecutorEnd = ExecutorEnd_hook;
    ExecutorEnd_hook = pgtrace_ExecutorEnd;

    prev_post_parse_analyze = post_parse_analyze_hook;
    post_parse_analyze_hook = pgtrace_post_parse_analyze;

    prev_ProcessUtility = ProcessUtility_hook;
    ProcessUtility_hook = pgtrace_ProcessUtility;
}

void pgtrace_remove_hooks(void)
{
    UnregisterXactCallback(pgtrace_xact_callback, NULL);
    UnregisterSubXactCallback(pgtrace_subxact_callback, NULL);

    ExecutorStart_hook = prev_ExecutorStart;
    ExecutorRun_hook = prev_ExecutorRun;
    ExecutorFinish_hook = prev_ExecutorFinish;
    ExecutorEnd_hook = prev_ExecutorEnd;
    post_parse_analyze_hook = prev_post_parse_analyze;
    ProcessUtility_hook = prev_ProcessUtility;
}
