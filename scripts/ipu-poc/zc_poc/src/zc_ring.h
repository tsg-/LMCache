// SPDX-License-Identifier: Apache-2.0
// Single-producer single-consumer ring in shared memory. The header and the
// entry array live in a mapping both sides can see; each side keeps a local
// zc_ring handle with cached indexes.
#pragma once
#include <stdatomic.h>
#include <stdint.h>

struct zc_ring_hdr {
  _Alignas(64) _Atomic uint64_t head;  // next entry the consumer reads
  _Alignas(64) _Atomic uint64_t tail;  // next entry the producer writes
  _Alignas(64) uint32_t depth;
  uint32_t esize;
};

struct zc_ring {
  struct zc_ring_hdr* h;
  uint8_t* ents;
  uint64_t cached_head, cached_tail;
  uint32_t mask, esize;
};

// Initialize an empty ring. depth must be a power of two. Returns 0 or -1.
int zc_ring_init(struct zc_ring_hdr* h, uint32_t depth, uint32_t esize);
// Bind a local handle to an initialized ring header and its entry array.
void zc_ring_attach(struct zc_ring* r, struct zc_ring_hdr* h, void* ents);
// Copy one entry in. Returns 0, or -1 when the ring is full.
int zc_ring_push(struct zc_ring* r, const void* e);
// Copy one entry out. Returns 0, or -1 when the ring is empty.
int zc_ring_pop(struct zc_ring* r, void* e);
