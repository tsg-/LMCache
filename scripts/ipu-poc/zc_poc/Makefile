# zc_poc: zero-copy target KV frontend PoC (see docs/design/v1/platform/ipu-poc/phase2-kv-frontend.md).
# make            build into build/
# make test       unit tests and local script checks
# LIBURING=<prefix> use a static liburing from <prefix> (rig hosts without liburing headers)
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -msse4.2 -D_GNU_SOURCE -std=gnu17
B := build
ifdef LIBURING
URING_CFLAGS := -I$(LIBURING)/include
URING_LIBS := $(LIBURING)/lib/liburing.a
else
URING_LIBS := -luring
endif
COMMON := src/zc_ring.c src/zc_common.c
HDRS := $(wildcard src/*.h)

all: $(B)/zc_frontend $(B)/zc_blkd $(B)/zc_client $(B)/zc_mkpattern $(B)/ring_test $(B)/common_test

$(B):
	mkdir -p $(B)
$(B)/zc_frontend: src/zc_frontend.c src/zc_blkd_core.c src/zc_rdma.c $(COMMON) $(HDRS) | $(B)
	$(CC) $(CFLAGS) $(URING_CFLAGS) -o $@ src/zc_frontend.c src/zc_blkd_core.c src/zc_rdma.c $(COMMON) -libverbs $(URING_LIBS) -lpthread
$(B)/zc_blkd: src/zc_blkd.c src/zc_blkd_core.c $(COMMON) $(HDRS) | $(B)
	$(CC) $(CFLAGS) $(URING_CFLAGS) -o $@ src/zc_blkd.c src/zc_blkd_core.c $(COMMON) $(URING_LIBS) -lpthread
$(B)/zc_client: src/zc_client.c src/zc_rdma.c $(COMMON) $(HDRS) | $(B)
	$(CC) $(CFLAGS) -o $@ src/zc_client.c src/zc_rdma.c $(COMMON) -libverbs
$(B)/zc_mkpattern: src/zc_mkpattern.c $(COMMON) $(HDRS) | $(B)
	$(CC) $(CFLAGS) -o $@ src/zc_mkpattern.c $(COMMON)
$(B)/ring_test: tests/ring_test.c src/zc_ring.c src/zc_ring.h | $(B)
	$(CC) $(CFLAGS) -o $@ tests/ring_test.c src/zc_ring.c -lpthread

$(B)/common_test: tests/common_test.c $(COMMON) $(HDRS) | $(B)
	$(CC) $(CFLAGS) -o $@ tests/common_test.c $(COMMON)

# Unit tests plus the local runner and summarizer checks; tests/e2e_cx7.sh
# needs the CX7 pair and runs separately.
test: $(B)/ring_test $(B)/common_test
	$(B)/ring_test
	$(B)/common_test
	tests/guard_test.sh
	python3 tests/summarize_test.py

clean:
	rm -rf $(B)
.PHONY: all test clean
