#include <postgres.h>
#include <ctype.h>
#include <utils/builtins.h>
#include "fingerprint.h"

static inline bool
is_ident_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$';
}

char *
pgtrace_normalize_query(const char *query_text)
{
    size_t len;
    char *normalized;
    const char *src;
    char *dst;
    bool in_string = false;
    bool in_identifier = false;
    bool in_number = false;
    bool prev_space = false;

    if (!query_text)
        return NULL;

    len = strlen(query_text);
    normalized = palloc(len + 1);
    src = query_text;
    dst = normalized;

    while (*src)
    {
        char c = *src;

        /* Quoted identifiers are case-sensitive. Copy their contents verbatim,
         * including doubled quotes (the adjacent toggles leave us inside). */
        if (!in_string && (in_identifier || c == '"'))
        {
            if (c == '"')
                in_identifier = !in_identifier;
            *dst++ = *src++;
            in_number = false;
            prev_space = false;
            continue;
        }

        if (c == '\'')
        {
            in_string = !in_string;
            if (!in_string)
            {
                *dst++ = '?';
                prev_space = false;
            }
            src++;
            continue;
        }

        if (in_string)
        {
            src++;
            continue;
        }

        if (isdigit((unsigned char)c))
        {
            /* Digits continuing an identifier or parameter (t1, c2, $1) are kept. */
            if (!in_number && dst > normalized && is_ident_char(*(dst - 1)))
            {
                *dst++ = c;
                prev_space = false;
                src++;
                continue;
            }
            if (!in_number)
            {
                *dst++ = '?';
                in_number = true;
                prev_space = false;
            }
            src++;
            continue;
        }
        else
        {
            in_number = false;
        }

        if (isspace((unsigned char)c))
        {
            if (!prev_space)
            {
                *dst++ = ' ';
                prev_space = true;
            }
            src++;
            continue;
        }

        *dst++ = pg_ascii_tolower((unsigned char)c);
        prev_space = false;
        src++;
    }

    if (dst > normalized && *(dst - 1) == ' ')
        dst--;

    *dst = '\0';
    return normalized;
}

uint64
pgtrace_compute_fingerprint(const char *query_text)
{
    const uint64 FNV_PRIME = 0x100000001b3ULL;
    const uint64 FNV_OFFSET_BASIS = 0xcbf29ce484222325ULL;
    char *normalized;
    uint64 hash;
    const unsigned char *p;

    if (!query_text)
        return 0;

    normalized = pgtrace_normalize_query(query_text);
    if (!normalized)
        return 0;

    hash = FNV_OFFSET_BASIS;
    p = (const unsigned char *)normalized;

    while (*p)
    {
        hash ^= (uint64)(*p++);
        hash *= FNV_PRIME;
    }

    pfree(normalized);
    return hash;
}
