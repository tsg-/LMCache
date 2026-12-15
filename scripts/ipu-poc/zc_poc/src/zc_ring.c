// SPDX-License-Identifier: Apache-2.0
#include "zc_ring.h"

#include <string.h>

int zc_ring_init(struct zc_ring_hdr *h, uint32_t depth, uint32_t esize) {
  if (depth == 0 || (depth & (depth - 1)) != 0 || esize == 0) return -1;
  atomic_store_explicit(&h->head, 0, memory_order_relaxed);
  atomic_store_explicit(&h->tail, 0, memory_order_relaxed);
  h->depth = depth;
  h->esize = esize;
  atomic_thread_fence(memory_order_release);
  return 0;
}

void zc_ring_attach(struct zc_ring *r, struct zc_ring_hdr *h, void *ents) {
  r->h = h;
  r->ents = ents;
  r->mask = h->depth - 1;
  r->esize = h->esize;
  r->cached_head = atomic_load_explicit(&h->head, memory_order_acquire);
  r->cached_tail = atomic_load_explicit(&h->tail, memory_order_acquire);
}

int zc_ring_push(struct zc_ring *r, const void *e) {
  uint64_t tail = atomic_load_explicit(&r->h->tail, memory_order_relaxed);
  if (tail - r->cached_head > r->mask) {
    r->cached_head = atomic_load_explicit(&r->h->head, memory_order_acquire);
    if (tail - r->cached_head > r->mask) return -1;
  }
  memcpy(r->ents + (size_t)(tail & r->mask) * r->esize, e, r->esize);
  atomic_store_explicit(&r->h->tail, tail + 1, memory_order_release);
  return 0;
}

int zc_ring_pop(struct zc_ring *r, void *e) {
  uint64_t head = atomic_load_explicit(&r->h->head, memory_order_relaxed);
  if (head == r->cached_tail) {
    r->cached_tail = atomic_load_explicit(&r->h->tail, memory_order_acquire);
    if (head == r->cached_tail) return -1;
  }
  memcpy(e, r->ents + (size_t)(head & r->mask) * r->esize, r->esize);
  atomic_store_explicit(&r->h->head, head + 1, memory_order_release);
  return 0;
}
