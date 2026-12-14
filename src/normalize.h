#pragma once

#include <postgres.h>
#if PG_VERSION_NUM >= 160000
#include <nodes/queryjumble.h>
#else
#include <utils/queryjumble.h>
#endif

/* Ported from pg_stat_statements; see normalize.c. */
char *pgtrace_generate_normalized_query(JumbleState *jstate, const char *query,
                                        int query_loc, int *query_len_p);
