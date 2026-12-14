EXTENSION = pgtrace
MODULE_big = pgtrace

OBJS = \
    src/pgtrace.o \
    src/hooks.o \
    src/metrics.o \
    src/shmem.o \
    src/guc.o \
    src/fingerprint.o \
    src/query_hash.o \
    src/known.o \
    src/persist.o \
    src/slow_query.o \
    src/error_track.o \
    src/audit.o \
    src/normalize.o

DATA = pgtrace--0.3.sql pgtrace--0.4.sql pgtrace--0.3--0.4.sql pgtrace--0.5.sql pgtrace--0.4--0.5.sql

REGRESS = $(sort $(patsubst test/sql/%.sql,%,$(wildcard test/sql/*.sql)))
REGRESS_OPTS = --inputdir=test --outputdir=test

PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
