// SPDX-License-Identifier: Apache-2.0
// SPSC ring contract: FIFO order, full at depth, empty when drained, and
// correct hand-off across two threads through many wraparounds.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/zc_ring.h"

#define CHECK(c)                                                   \
  do {                                                             \
    if (!(c)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
      exit(1);                                                     \
    }                                                              \
  } while (0)

struct ent {
  uint64_t seq;
  uint64_t inv;
  uint64_t pad[2];
};

static void test_single_thread(void) {
  enum { DEPTH = 8 };
  static uint8_t mem[sizeof(struct zc_ring_hdr) + DEPTH * sizeof(struct ent)];
  struct zc_ring_hdr *h = (struct zc_ring_hdr *)mem;
  CHECK(zc_ring_init(h, DEPTH, sizeof(struct ent)) == 0);
  CHECK(zc_ring_init(h, 6, sizeof(struct ent)) != 0);  // not a power of two
  struct zc_ring r;
  zc_ring_attach(&r, h, mem + sizeof(*h));
  struct ent e;
  CHECK(zc_ring_pop(&r, &e) != 0);  // empty
  for (uint64_t round = 0; round < 3; round++) {
    for (uint64_t i = 0; i < DEPTH; i++) {
      e = (struct ent){.seq = round * 100 + i, .inv = ~(round * 100 + i)};
      CHECK(zc_ring_push(&r, &e) == 0);
    }
    CHECK(zc_ring_push(&r, &e) != 0);  // full
    for (uint64_t i = 0; i < DEPTH; i++) {
      CHECK(zc_ring_pop(&r, &e) == 0);
      CHECK(e.seq == round * 100 + i && e.inv == ~e.seq);
    }
    CHECK(zc_ring_pop(&r, &e) != 0);
  }
}

enum { TDEPTH = 64, N = 20000000 };
static uint8_t tmem[sizeof(struct zc_ring_hdr) + TDEPTH * sizeof(struct ent)];

static void *producer(void *arg) {
  struct zc_ring r;
  zc_ring_attach(&r, (struct zc_ring_hdr *)tmem, tmem + sizeof(struct zc_ring_hdr));
  (void)arg;
  for (uint64_t i = 0; i < N;) {
    struct ent e = {.seq = i, .inv = ~i};
    if (zc_ring_push(&r, &e) == 0) i++;
  }
  return NULL;
}

static void test_two_threads(void) {
  CHECK(zc_ring_init((struct zc_ring_hdr *)tmem, TDEPTH, sizeof(struct ent)) == 0);
  pthread_t t;
  CHECK(pthread_create(&t, NULL, producer, NULL) == 0);
  struct zc_ring r;
  zc_ring_attach(&r, (struct zc_ring_hdr *)tmem, tmem + sizeof(struct zc_ring_hdr));
  for (uint64_t i = 0; i < N;) {
    struct ent e;
    if (zc_ring_pop(&r, &e) != 0) continue;
    CHECK(e.seq == i && e.inv == ~i);
    i++;
  }
  pthread_join(t, NULL);
  struct ent e;
  CHECK(zc_ring_pop(&r, &e) != 0);
}

int main(void) {
  test_single_thread();
  test_two_threads();
  printf("ring_test: ok\n");
  return 0;
}
