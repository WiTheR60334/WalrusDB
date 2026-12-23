# walrusdb
#
#   make              build the engine library, tools and benchmark
#   make test         build and run the unit tests and the tool tests
#   make test-crash   kill -9 the database CRASH_RUNS times and check it (default 100)
#   make bench        quick benchmark smoke run (see bench/run_bench.sh for the full suite)
#   make asan         the same tests under AddressSanitizer + UndefinedBehaviorSanitizer
#   make tsan         the same tests under ThreadSanitizer
#   make clean

CC      ?= gcc
CFLAGS  ?= -O2 -g
# Always-on flags live in WFLAGS so that `make CFLAGS=...` (used by the
# sanitizer targets) only replaces optimisation and instrumentation flags.
WFLAGS  := -std=c11 -Wall -Wextra -Wpedantic -D_POSIX_C_SOURCE=200809L -Iinclude
LDLIBS  := -pthread

BUILD   ?= build

# Engine sources. Each stage adds its layer here (storage, buffer, btree, txn, wal).
ENGINE_SRC := src/common/io.c src/common/failpoint.c \
              src/storage/crc32.c src/storage/disk.c \
              src/buffer/replacer_lru.c src/buffer/replacer_clock.c \
              src/buffer/bufpool.c \
              src/btree/node.c src/btree/btree.c src/btree/btree_check.c \
              src/btree/btree_dump.c src/wal/logrec.c src/wal/log.c src/wal/recovery.c \
              src/txn/lockmgr.c src/txn/txn.c src/walrus.c
ENGINE_OBJ := $(ENGINE_SRC:%.c=$(BUILD)/%.o)
LIB        := $(BUILD)/libwalrus.a

UNIT_TESTS := test_io test_failpoint test_disk test_bufpool test_node test_btree \
              test_wal test_lockmgr test_txn test_transactions test_walrus
UNIT_BINS  := $(UNIT_TESTS:%=$(BUILD)/tests/%)

TOOLS      := walrus-shell walrus-import walrus-check
TOOL_BINS  := $(TOOLS:%=$(BUILD)/%)

CRASH_BIN  := $(BUILD)/walrus-crash
CRASH_RUNS ?= 100

BENCH_SRC  := bench/walrus-bench.c bench/adapter_sqlite.c bench/adapter_leveldb.c \
              bench/adapter_walrus.c bench/syncs.c
BENCH_OBJ  := $(BENCH_SRC:%.c=$(BUILD)/%.o)
BENCH_BIN  := $(BUILD)/walrus-bench
BENCH_LIBS := -lsqlite3 -lleveldb

.PHONY: all test test-crash bench asan tsan clean

all: $(LIB) $(TOOL_BINS) $(UNIT_BINS) $(CRASH_BIN) $(BENCH_BIN)

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(WFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(LIB): $(ENGINE_OBJ)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(BUILD)/tests/%: $(BUILD)/tests/unit/%.o $(LIB)
	@mkdir -p $(dir $@)
	$(CC) $(WFLAGS) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

$(TOOL_BINS): $(BUILD)/%: $(BUILD)/tools/%.o $(LIB)
	$(CC) $(WFLAGS) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

$(CRASH_BIN): $(BUILD)/tests/crash/walrus-crash.o $(LIB)
	$(CC) $(WFLAGS) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)

$(BENCH_BIN): $(BENCH_OBJ) $(LIB)
	$(CC) $(WFLAGS) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(BENCH_LIBS) $(LDLIBS)

test: $(UNIT_BINS) $(TOOL_BINS)
	@set -e; for t in $(UNIT_BINS); do echo "== $$t"; $$t; done
	@echo "== tests/tools/test_tools.sh"; tests/tools/test_tools.sh $(BUILD)

test-crash: $(CRASH_BIN)
	$(CRASH_BIN) --runs $(CRASH_RUNS)

bench: $(BENCH_BIN)
	$(BENCH_BIN) --keys 20000 --ops 1000 --runs 1

# Sanitizer builds go to their own directories so they never mix with the
# normal objects. The benchmark is left out: SQLite and LevelDB are not built
# with the sanitizers.
SAN_CFLAGS := -O1 -g -fno-omit-frame-pointer

asan:
	$(MAKE) BUILD=build/asan CFLAGS="$(SAN_CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all" \
	    LDFLAGS="-fsanitize=address,undefined" test

tsan:
	$(MAKE) BUILD=build/tsan CFLAGS="$(SAN_CFLAGS) -fsanitize=thread" LDFLAGS="-fsanitize=thread" test

clean:
	rm -rf build

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
