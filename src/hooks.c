#include <postgres.h>
#include <executor/executor.h>
#include <utils/timestamp.h>
#include <tcop/utility.h>
#include <miscadmin.h>
#include <catalog/pg_authid.h>
#include <commands/dbcommands.h>
#include <nodes/parsenodes.h>
#include <access/parallel.h>
#include <parser/analyze.h>
#include <mb/pg_wchar.h>
#include <utils/hsearch.h>
#include <utils/memutils.h>
#include "pgtrace.h"
#include "normalize.h"

static ExecutorStart_hook_type prev_ExecutorStart = NULL;
static ExecutorEnd_hook_type prev_ExecutorEnd = NULL;
static post_parse_analyze_hook_type prev_post_parse_analyze = NULL;

#define PGTRACE_MAX_EXECUTOR_DEPTH 32

static int executor_depth = 0;
static TimestampTz start_times[PGTRACE_MAX_EXECUTOR_DEPTH];
static uint64 fingerprints[PGTRACE_MAX_EXECUTOR_DEPTH];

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
    if (IsParallelWorker() || !pgtrace_query_hash || !jstate || query_id == 0 ||
        query->commandType == CMD_UTILITY || !pstate->p_sourcetext)
        return;

    if (parse_cache_lookup(query_id))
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
 * Parallel workers run the leader's plan (same queryId) without parse analysis.
 * Like pg_stat_statements, record nothing in them: the leader's ExecutorEnd
 * accounts for the whole statement once.
 */
static void
pgtrace_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
    if (IsParallelWorker())
    {
        if (prev_ExecutorStart)
            prev_ExecutorStart(queryDesc, eflags);
        else
            standard_ExecutorStart(queryDesc, eflags);
        return;
    }

    if (executor_depth < PGTRACE_MAX_EXECUTOR_DEPTH)
    {
        start_times[executor_depth] = GetCurrentTimestamp();
        fingerprints[executor_depth] = pgtrace_query_identity(queryDesc);
        pgtrace_set_current_fingerprint(fingerprints[executor_depth]);
    }
    executor_depth++;

    if (prev_ExecutorStart)
        prev_ExecutorStart(queryDesc, eflags);
    else
        standard_ExecutorStart(queryDesc, eflags);
}

static void
pgtrace_ExecutorEnd(QueryDesc *queryDesc)
{
    TimestampTz end;
    long secs;
    int usecs;
    long ms;
    const char *app_name;
    const char *user_name;
    const char *db_name;
    const char *req_id;
    int64 rows_returned;
    int64 rows_scanned;
    PlanState *plan_state;
    TimestampTz start;
    uint64 fp;

    if (IsParallelWorker())
    {
        if (prev_ExecutorEnd)
            prev_ExecutorEnd(queryDesc);
        else
            standard_ExecutorEnd(queryDesc);
        return;
    }

    executor_depth--;

    if (executor_depth >= 0 && executor_depth < PGTRACE_MAX_EXECUTOR_DEPTH)
    {
        start = start_times[executor_depth];
        fp = fingerprints[executor_depth];
    }
    else
    {
        start = GetCurrentTimestamp();
        fp = 0;
    }

    end = GetCurrentTimestamp();

    TimestampDifference(start, end, &secs, &usecs);
    ms = secs * 1000 + usecs / 1000;

    pgtrace_record_query(ms, false);

    /* Restore the parent query's fingerprint for error attribution */
    if (executor_depth > 0 && executor_depth <= PGTRACE_MAX_EXECUTOR_DEPTH)
        pgtrace_set_current_fingerprint(fingerprints[executor_depth - 1]);
    else
        pgtrace_set_current_fingerprint(0);

    if (fp != 0)
    {
        app_name = application_name ? application_name : "";
        user_name = GetUserNameFromId(GetUserId(), false);
        db_name = get_database_name(MyDatabaseId);
        req_id = pgtrace_request_id ? pgtrace_request_id : "";
        rows_returned = (queryDesc->estate && queryDesc->estate->es_processed) ? queryDesc->estate->es_processed : 0;

        rows_scanned = rows_returned;
        if (queryDesc->estate && queryDesc->planstate)
        {
            plan_state = queryDesc->planstate;

            if (plan_state->instrument)
            {
                rows_scanned = plan_state->instrument->tuplecount;
            }
            else
            {
                rows_scanned = rows_returned;
            }
        }

        /* Text from the parse cache, copied before the hash lock is taken; used only
         * if this creates the shared entry. Absent (evicted, or queryId == 0): empty
         * text, never the raw statement. */
        {
            const char *cached = parse_cache_lookup(fp);
            char *text = cached ? pstrdup(cached) : NULL;

            pgtrace_hash_record(fp, text, (double)ms,
                                app_name, user_name, db_name, req_id,
                                rows_scanned, rows_returned);
            if (text)
                pfree(text);
        }

        if (ms > pgtrace_slow_query_ms)
        {
            pgtrace_slow_query_record(fp, (double)ms,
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
            default:
                op_type = AUDIT_UNKNOWN;
                break;
            }

            pgtrace_audit_record(fp, op_type,
                                 user_name, db_name, rows_returned, (double)ms);
        }
    }

    if (prev_ExecutorEnd)
        prev_ExecutorEnd(queryDesc);
    else
        standard_ExecutorEnd(queryDesc);
}
void pgtrace_init_hooks(void)
{
    prev_ExecutorStart = ExecutorStart_hook;
    ExecutorStart_hook = pgtrace_ExecutorStart;

    prev_ExecutorEnd = ExecutorEnd_hook;
    ExecutorEnd_hook = pgtrace_ExecutorEnd;

    prev_post_parse_analyze = post_parse_analyze_hook;
    post_parse_analyze_hook = pgtrace_post_parse_analyze;
}

void pgtrace_remove_hooks(void)
{
    ExecutorStart_hook = prev_ExecutorStart;
    ExecutorEnd_hook = prev_ExecutorEnd;
    post_parse_analyze_hook = prev_post_parse_analyze;
}
