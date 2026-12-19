/*
 * normalize.c
 *	  Produce a normalized query text (constants replaced by $n) from a
 *	  JumbleState, exactly as pg_stat_statements does.
 *
 * generate_normalized_query(), fill_in_constant_lengths() and comp_location()
 * are ported from contrib/pg_stat_statements/pg_stat_statements.c of
 * PostgreSQL 15-18, with version differences selected by PG_VERSION_NUM.
 *
 * Portions Copyright (c) 2008-2025, PostgreSQL Global Development Group
 *
 * Permission to use, copy, modify, and distribute this software and its
 * documentation for any purpose, without fee, and without a written agreement
 * is hereby granted, provided that the above copyright notice and this
 * paragraph and the following two paragraphs appear in all copies.
 *
 * IN NO EVENT SHALL THE UNIVERSITY OF CALIFORNIA BE LIABLE TO ANY PARTY FOR
 * DIRECT, INDIRECT, SPECIAL, INCIDENTAL, OR CONSEQUENTIAL DAMAGES, INCLUDING
 * LOST PROFITS, ARISING OUT OF THE USE OF THIS SOFTWARE AND ITS
 * DOCUMENTATION, EVEN IF THE UNIVERSITY OF CALIFORNIA HAS BEEN ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * THE UNIVERSITY OF CALIFORNIA SPECIFICALLY DISCLAIMS ANY WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS FOR A PARTICULAR PURPOSE.  THE SOFTWARE PROVIDED HEREUNDER IS
 * ON AN "AS IS" BASIS, AND THE UNIVERSITY OF CALIFORNIA HAS NO OBLIGATIONS TO
 * PROVIDE MAINTENANCE, SUPPORT, UPDATES, ENHANCEMENTS, OR MODIFICATIONS.
 */
#include <postgres.h>
#include <lib/stringinfo.h>
#include <parser/scanner.h>
#include "normalize.h"

static void fill_in_constant_lengths(JumbleState *jstate, const char *query,
                                     int query_loc, int query_len);
static int comp_location(const void *a, const void *b);

/*
 * Generate a normalized version of the query string that will be used to
 * represent all similar queries.
 *
 * If query_loc > 0, then "query" has been advanced by that much compared to
 * the original string start, so the recorded locations are translated to
 * compensate.
 *
 * *query_len_p contains the input string length, and is updated with the
 * result string length on exit.
 *
 * Returns a palloc'd string.
 */
char *
pgtrace_generate_normalized_query(JumbleState *jstate, const char *query,
                                  int query_loc, int *query_len_p)
{
    StringInfoData norm_query;
    int query_len = *query_len_p;
    int len_to_wrt;         /* Length (in bytes) to write */
    int quer_loc = 0;       /* Source query byte location */
    int last_off = 0;       /* Offset from start for previous tok */
    int last_tok_len = 0;   /* Length (in bytes) of that tok */
    int num_constants_replaced = 0;
    int i;

    initStringInfo(&norm_query);

    /*
     * Get constants' lengths (core system only gives us locations).  Note
     * this also ensures the items are sorted by location.
     */
    fill_in_constant_lengths(jstate, query, query_loc, query_len);

    for (i = 0; i < jstate->clocations_count; i++)
    {
        int off;        /* Offset from start for cur tok */
        int tok_len;    /* Length (in bytes) of that tok */

#if PG_VERSION_NUM >= 180000
        /*
         * An external param with no squashed lists in the query is printed as
         * it appears in the original text.
         */
        if (jstate->clocations[i].extern_param && !jstate->has_squashed_lists)
            continue;
#endif

        off = jstate->clocations[i].location;
        /* Adjust recorded location if we're dealing with partial string */
        off -= query_loc;

        tok_len = jstate->clocations[i].length;

        if (tok_len < 0)
            continue;   /* ignore any duplicates */

        /* Copy next chunk (what precedes the next constant) */
        len_to_wrt = off - last_off;
        len_to_wrt -= last_tok_len;

        Assert(len_to_wrt >= 0);
        appendBinaryStringInfo(&norm_query, query + quer_loc, len_to_wrt);

        /* And insert a param symbol in place of the constant token */
#if PG_VERSION_NUM >= 180000
        appendStringInfo(&norm_query, "$%d%s",
                         num_constants_replaced + 1 + jstate->highest_extern_param_id,
                         jstate->clocations[i].squashed ? " /*, ... */" : "");
#else
        appendStringInfo(&norm_query, "$%d",
                         num_constants_replaced + 1 + jstate->highest_extern_param_id);
#endif
        num_constants_replaced++;

        quer_loc = off + tok_len;
        last_off = off;
        last_tok_len = tok_len;
    }

    /*
     * We've copied up until the last ignorable constant.  Copy over the
     * remaining bytes of the original query string.
     */
    len_to_wrt = query_len - quer_loc;

    Assert(len_to_wrt >= 0);
    appendBinaryStringInfo(&norm_query, query + quer_loc, len_to_wrt);

    *query_len_p = norm_query.len;
    return norm_query.data;
}

/*
 * Given a valid SQL string and an array of constant-location records, fill in
 * the textual lengths of those constants, using the core scanner so that any
 * constant syntax (floats, bit strings, quoted and dollar-quoted strings) is
 * handled.  Duplicate locations get length -1 and are ignored later.
 *
 * N.B. A '-' character at a Const location is assumed to begin a negative
 * numeric constant.
 */
static void
fill_in_constant_lengths(JumbleState *jstate, const char *query, int query_loc,
                         int query_len)
{
    LocationLen *locs;
    core_yyscan_t yyscanner;
    core_yy_extra_type yyextra;
    core_YYSTYPE yylval;
    YYLTYPE yylloc;
    char *statement = NULL;
#if PG_VERSION_NUM < 180000
    int last_loc = -1;
#endif
    int i;

    /*
     * Sort the records by location so that we can process them in order while
     * scanning the query text.
     */
    if (jstate->clocations_count > 1)
        qsort(jstate->clocations, jstate->clocations_count,
              sizeof(LocationLen), comp_location);
    locs = jstate->clocations;

    /* scanner_init copies its entire NUL-terminated input. With a batch of
     * statements, give it just this statement instead of each successive tail. */
    if (query[query_len] != '\0' && query[query_len + 1] != '\0')
        statement = pnstrdup(query, query_len);
    yyscanner = scanner_init(statement ? statement : query, &yyextra,
                             &ScanKeywords, ScanKeywordTokens);
    if (statement)
        pfree(statement);

    /* we don't want to re-emit any escape string warnings */
    yyextra.escape_string_warning = false;

    /* Search for each constant, in sequence */
    for (i = 0; i < jstate->clocations_count; i++)
    {
        int loc;
        int tok;

#if PG_VERSION_NUM >= 180000
        /* Ignore constants after the first one in the same location */
        if (i > 0 && locs[i].location == locs[i - 1].location)
        {
            locs[i].length = -1;
            continue;
        }

        if (locs[i].squashed)
            continue;   /* squashable list, ignore */

        loc = locs[i].location - query_loc;
        Assert(loc >= 0);
#else
        loc = locs[i].location;
        /* Adjust recorded location if we're dealing with partial string */
        loc -= query_loc;

        Assert(loc >= 0);

        if (loc <= last_loc)
            continue;   /* Duplicate constant, ignore */
#endif

        /* Lex tokens until we find the desired constant */
        for (;;)
        {
            tok = core_yylex(&yylval, &yylloc, yyscanner);

            /* We should not hit end-of-string, but if we do, behave sanely */
            if (tok == 0)
                break;  /* out of inner for-loop */

            /*
             * We should find the token position exactly, but if we somehow
             * run past it, work with that.
             */
            if (yylloc >= loc)
            {
                if (query[loc] == '-')
                {
                    /*
                     * It's a negative value - the one case where more than a
                     * single token is replaced, starting from the minus sign.
                     */
                    tok = core_yylex(&yylval, &yylloc, yyscanner);
                    if (tok == 0)
                        break;  /* out of inner for-loop */
                }

                /*
                 * We now rely on the assumption that flex has placed a zero
                 * byte after the text of the current token in scanbuf.
                 */
                locs[i].length = (int) strlen(yyextra.scanbuf + loc);
                break;  /* out of inner for-loop */
            }
        }

        /* If we hit end-of-string, give up, leaving remaining lengths -1 */
        if (tok == 0)
            break;

#if PG_VERSION_NUM < 180000
        last_loc = loc;
#endif
    }

    scanner_finish(yyscanner);
}

/*
 * comp_location: comparator for qsorting LocationLen structs by location
 */
static int
comp_location(const void *a, const void *b)
{
    int l = ((const LocationLen *) a)->location;
    int r = ((const LocationLen *) b)->location;

    if (l < r)
        return -1;
    if (l > r)
        return 1;
    return 0;
}
