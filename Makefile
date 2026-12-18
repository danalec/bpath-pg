EXTENSION = bpath_pg
DATA = sql/bpath_pg--0.1.0.sql sql/bpath_pg--0.1.0--0.2.0.sql sql/bpath_pg--0.2.0.sql
MODULE_big = bpath_pg

BPATH_DIR = deps/bpath

BPATH_SRCS = \
	$(BPATH_DIR)/src/bpath.c \
	$(BPATH_DIR)/src/bpath_dial.c \
	$(BPATH_DIR)/src/bpath_astar.c \
	$(BPATH_DIR)/src/bpath_routing.c \
	$(BPATH_DIR)/src/bpath_compact.c \
	$(BPATH_DIR)/src/common.c \
	$(BPATH_DIR)/src/workspace.c

OBJS = \
	src/bpath_pg.o \
	src/bpath_pg_core.o \
	$(BPATH_DIR)/src/bpath.o \
	$(BPATH_DIR)/src/bpath_dial.o \
	$(BPATH_DIR)/src/bpath_astar.o \
	$(BPATH_DIR)/src/bpath_routing.o \
	$(BPATH_DIR)/src/bpath_compact.o \
	$(BPATH_DIR)/src/common.o \
	$(BPATH_DIR)/src/workspace.o

PG_CPPFLAGS = -Isrc -I$(BPATH_DIR)/include -O3 -DNDEBUG -std=gnu99 -Wall -Wextra -Wno-declaration-after-statement
SHLIB_LINK = -lm
override with_llvm = no

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

.PHONY: test-core
test-core:
	mkdir -p build
	$(CC) -O2 -std=c99 -Wall -Wextra -Wpedantic -Werror -DNDEBUG \
		-Isrc -I$(BPATH_DIR)/include \
		tests/test_core.c src/bpath_pg_core.c $(BPATH_SRCS) \
		-lm -o build/test_core && ./build/test_core
