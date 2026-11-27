CC ?= cc
CFLAGS = -std=c11 -Wall -Wextra -Werror -O2
LDFLAGS =
LDLIBS =

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Linux)
LDFLAGS += -static
LDLIBS += -lutil
endif

LIB = libquietclaude.a
LIB_OBJ = src/core.o src/terminal.o src/banner.o
HDR = src/banner.h src/core.h src/quietclaude.h

MEM_SRC = src/memory/main.c src/memory/store.c src/memory/tools.c src/memory/secret.c
MEM_HDR = src/memory/store.h src/memory/tools.h src/memory/secret.h src/memory/vendor/cJSON.h src/memory/vendor/sqlite3.h src/quietclaude.h
MEM_VENDOR = src/memory/vendor/sqlite3.o src/memory/vendor/cJSON.o
# SQLite with full-text search; no extensions, no threads (one connection per process). Built for
# size (-Os): 2.0 MB instead of 2.4 MB, and stores are small enough that speed does not matter.
SQLITE_FLAGS = -DSQLITE_ENABLE_FTS5 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DQS=0 \
	-DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_DEPRECATED -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_LIKE_DOESNT_MATCH_BLOBS

all: qc qc-memory

lib: $(LIB)

$(LIB): $(LIB_OBJ)
	ar rcs $@ $(LIB_OBJ)

src/%.o: src/%.c $(HDR)
	$(CC) $(CFLAGS) -c -o $@ $<

qc: src/launcher.c src/uninstall.c src/pro_install.c $(LIB) $(HDR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/launcher.c src/uninstall.c src/pro_install.c $(LIB) $(LDLIBS)

src/memory/vendor/sqlite3.o: src/memory/vendor/sqlite3.c src/memory/vendor/sqlite3.h
	$(CC) -Os -w $(SQLITE_FLAGS) -c -o $@ src/memory/vendor/sqlite3.c

src/memory/vendor/cJSON.o: src/memory/vendor/cJSON.c src/memory/vendor/cJSON.h
	$(CC) $(CFLAGS) -c -o $@ src/memory/vendor/cJSON.c

qc-memory: $(MEM_SRC) $(MEM_HDR) $(MEM_VENDOR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(MEM_SRC) $(MEM_VENDOR) -lm

# Testing build: one extra schema step, so tests can prove an older store file is carried forward.
tests/qc-memory-testing: $(MEM_SRC) $(MEM_HDR) $(MEM_VENDOR)
	$(CC) $(CFLAGS) -DQC_MEMORY_TESTING $(LDFLAGS) -o $@ $(MEM_SRC) $(MEM_VENDOR) -lm

tests/replay: tests/replay.c $(LIB) $(HDR)
	$(CC) $(CFLAGS) -o $@ tests/replay.c $(LIB) $(LDLIBS)

test: qc qc-memory tests/qc-memory-testing tests/replay
	sh tests/run.sh

install: qc
	sh install.sh

uninstall:
	sh uninstall.sh

clean:
	rm -f qc qc-memory tests/qc-memory-testing tests/replay $(LIB) $(LIB_OBJ) $(MEM_VENDOR)

.PHONY: all lib test install uninstall clean
