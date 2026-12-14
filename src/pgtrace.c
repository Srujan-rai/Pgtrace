#include <postgres.h>
#include <miscadmin.h>
#include <storage/ipc.h>
#if PG_VERSION_NUM >= 160000
#include <nodes/queryjumble.h>
#else
#include <utils/queryjumble.h>
#endif
#include "pgtrace.h"

PG_MODULE_MAGIC;

/* fmgr.h declares these only on some versions (no _PG_init on 15, no _PG_fini on 18);
 * an identical redeclaration is harmless elsewhere. */
extern PGDLLEXPORT void _PG_init(void);
extern PGDLLEXPORT void _PG_fini(void);

static shmem_request_hook_type prev_shmem_request_hook = NULL;
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;

static void
pgtrace_shmem_request_hook(void)
{
    if (prev_shmem_request_hook)
        prev_shmem_request_hook();

    pgtrace_shmem_request();
}

static void
pgtrace_shmem_startup_hook(void)
{
    if (prev_shmem_startup_hook)
        prev_shmem_startup_hook();

    pgtrace_shmem_startup();
}

void _PG_init(void)
{
    if (!process_shared_preload_libraries_in_progress)
        return;

    pgtrace_init_guc();

    /* Have the core compute queryId (compute_query_id = auto) for pgtrace_query_identity(). */
    EnableQueryId();

    prev_shmem_request_hook = shmem_request_hook;
    shmem_request_hook = pgtrace_shmem_request_hook;

    prev_shmem_startup_hook = shmem_startup_hook;
    shmem_startup_hook = pgtrace_shmem_startup_hook;
    pgtrace_init_hooks();

    pgtrace_saver_register();
}

void _PG_fini(void)
{
    pgtrace_remove_hooks();

    shmem_request_hook = prev_shmem_request_hook;
    shmem_startup_hook = prev_shmem_startup_hook;
}
