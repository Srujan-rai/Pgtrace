#pragma once

#define PGTRACE_DUMP_FILE "pg_stat/pgtrace.stat"

void pgtrace_persist_load(void);
void pgtrace_persist_save(void);
void pgtrace_persist_shmem_exit(int code, Datum arg);
