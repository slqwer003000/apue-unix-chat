CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Wpedantic -std=gnu11
CPPFLAGS += -D_GNU_SOURCE -Iinclude
LDLIBS = -pthread -lsqlite3 -lncursesw

BINDIR = bin
SERVER_SRC = src/server.c src/common.c src/db_pool.c src/thread_pool.c src/file_server.c

.PHONY: all clean test

all: $(BINDIR)/apue_server $(BINDIR)/apue_tui

$(BINDIR):
	mkdir -p $(BINDIR)

$(BINDIR)/apue_server: $(SERVER_SRC) include/apue.h include/db_pool.h include/thread_pool.h include/file_server.h | $(BINDIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SERVER_SRC) $(LDLIBS)

$(BINDIR)/apue_tui: src/tui.c | $(BINDIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ src/tui.c $(LDLIBS)

test: all
	python3 tests/smoke_test.py

clean:
	rm -rf $(BINDIR) apue_chat.db* /tmp/apue_test_* 
