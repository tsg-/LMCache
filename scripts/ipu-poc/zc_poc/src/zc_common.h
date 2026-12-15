// SPDX-License-Identifier: Apache-2.0
// Shared definitions for zc_poc: wire protocol, shared-memory layout,
// storage config, and small helpers.
#pragma once
#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "zc_ring.h"

#define ZC_MAGIC 0x3130304350435a5aull  // "ZZCPC001"
#define ZC_VERSION 1u
#define ZC_MAX_NS 16
#define ZC_MAX_QPS 64
#define ZC_MAX_WORKERS 8
#define ZC_PATH_MAX 96
#define ZC_CTRL_BYTES \
  (2ull << 20)  // leading page: config and rings, never registered
#define ZC_BUF_CHUNK (1ull << 30)  // one io_uring fixed-buffer index per 1 GiB
// memfd size: the control page plus the pool rounded up to whole 2 MiB pages,
// so a hugetlb memfd is valid for any pool size.
#define ZC_HUGE_PAGE (2ull << 20)
#define ZC_SHM_BYTES(pool) \
  (ZC_CTRL_BYTES + (((pool) + ZC_HUGE_PAGE - 1) & ~(ZC_HUGE_PAGE - 1)))
#define ZC_ALIGN 4096u

#define zc_die(...)               \
  do {                            \
    fprintf(stderr, "error: ");   \
    fprintf(stderr, __VA_ARGS__); \
    fputc('\n', stderr);          \
    exit(1);                      \
  } while (0)
#define zc_die_errno(what) zc_die("%s: %s", what, strerror(errno))

// ---- wire protocol (RC QP, every SEND fits one 4096 B packet) ----
// PUT is push: RESERVE -> GRANT(slot) -> client RDMA WRITE into the slot ->
// client waits for its WRITE CQE -> COMMIT -> NVMe write -> ACK. Requests use
// struct zc_get_req and replies struct zc_get_resp.
enum {
  ZC_MSG_GET_REQ = 1,
  ZC_MSG_GET_RESP = 2,
  ZC_MSG_PUT_RESERVE = 3,
  ZC_MSG_PUT_GRANT = 4,
  ZC_MSG_PUT_COMMIT = 5,
  ZC_MSG_PUT_ACK = 6
};
enum {
  ZC_ST_OK = 0,
  ZC_ST_BUSY = 1,
  ZC_ST_NOKEY = 2,
  ZC_ST_EIO = 3,
  ZC_ST_EINVAL = 4,
  ZC_ST_RDONLY = 5,
  ZC_ST_EXISTS =
      6  // PUT of a key that is stored or being written: keys are immutable
};
#define ZC_REQ_FLAG_VERIFY_CRC 1u
#define ZC_SQ_WRITE 0x100u  // zc_sq_ent.flags: NVMe write from the slot

struct zc_get_req {
  uint16_t type;
  uint16_t qp;
  uint32_t flags;
  uint64_t req_id;
  uint64_t key;
  union {
    uint32_t dst_off_4k;  // GET: destination offset in the client buffer, 4 KiB
                          // units
    uint32_t slot;        // PUT_COMMIT: the granted slot
  };
  uint32_t len;
};
_Static_assert(sizeof(struct zc_get_req) == 32, "GET_REQ is 32 B");

struct zc_get_resp {
  uint16_t type;
  uint16_t status;
  uint32_t credits;  // delta: request slots returned to the client
  uint64_t req_id;
  union {
    uint32_t crc32c;  // GET_RESP: CRC of a separate non-pool read, only with
                      // VERIFY_CRC
    uint32_t slot;    // PUT_GRANT: slot the client writes into
  };
  uint32_t len;
};
_Static_assert(sizeof(struct zc_get_resp) == 24, "GET_RESP is 24 B");

// ---- TCP handshake ----
struct zc_qp_info {
  uint32_t qpn;
  uint32_t psn;
};

struct zc_hello_client {
  uint64_t magic;
  uint32_t version;
  uint32_t nqps;
  uint64_t obj_size;
  uint64_t buf_addr;
  uint64_t buf_len;
  uint32_t rkey;
  uint32_t mtu;
  uint8_t gid[16];
  struct zc_qp_info qp[ZC_MAX_QPS];
};

struct zc_hello_server {
  uint64_t magic;
  uint32_t status;  // 0 ok; otherwise err holds the reason
  uint32_t nqps;
  uint64_t slot_size;
  uint64_t num_keys;
  uint32_t credits_per_qp;
  uint32_t ns_count;
  uint32_t mtu;
  uint8_t gid[16];
  struct zc_qp_info qp[ZC_MAX_QPS];
  uint64_t pool_addr;  // PUT target: slot s is at pool_addr + s * slot_size
  uint32_t pool_rkey;
  uint32_t writable;
  char err[160];
};

// ---- storage config, shared by the frontend and blkd ----
struct zc_storage_cfg {
  uint32_t ns_count;
  uint32_t ring_depth;  // SQ ring and io_uring SQ entries
  uint32_t cq_depth;    // CQ ring and io_uring CQ entries
  uint32_t workers;     // blkd workers; each owns ring_depth/workers SQ and
                        // cq_depth/workers CQ entries
  uint32_t writable;    // open namespaces O_RDWR and accept ZC_SQ_WRITE
  uint32_t pad;
  uint64_t slot_size;
  uint64_t pool_size;
  char ns[ZC_MAX_NS][ZC_PATH_MAX];
};

// Filled by blkd after it opens the namespaces.
struct zc_ns_info {
  uint64_t bytes;
  uint32_t lbs;
  uint32_t pad;
};

struct zc_sq_ent {
  uint32_t tag;  // slot index
  uint16_t ns;
  uint16_t flags;
  uint32_t len;
  uint32_t pad;
  uint64_t byte_off;
  uint64_t pool_off;
};

struct zc_cq_ent {
  uint32_t tag;
  int32_t res;
  uint32_t crc32c;
  uint32_t pad;
};

// Merged once per worker when it stops: workers count locally so they never
// share a cache line in the poll loop.
struct zc_blkd_stats {
  _Atomic uint64_t reads, read_bytes, writes, write_bytes, errors, busy_tsc,
      idle_tsc;
};

// The leading 2 MiB of the memfd. Entry arrays follow at fixed offsets.
struct zc_shm_ctrl {
  uint64_t magic;
  uint32_t version;
  _Atomic uint32_t ready;  // 1 ok, 2 failed (err set)
  _Atomic uint32_t stop;
  _Atomic uint32_t workers_done;  // workers that merged their stats after stop
  struct zc_storage_cfg cfg;
  struct zc_ns_info ns[ZC_MAX_NS];
  struct zc_blkd_stats stats;
  char err[160];
  struct zc_ring_hdr sq[ZC_MAX_WORKERS];
  struct zc_ring_hdr cq[ZC_MAX_WORKERS];
};
#define ZC_SQ_ENTS_OFF (64u << 10)
#define ZC_MAX_RING_DEPTH 16384u
#define ZC_CQ_ENTS_OFF \
  (ZC_SQ_ENTS_OFF + ZC_MAX_RING_DEPTH * sizeof(struct zc_sq_ent))
_Static_assert(sizeof(struct zc_shm_ctrl) <= ZC_SQ_ENTS_OFF,
               "ctrl header fits");
_Static_assert(ZC_CQ_ENTS_OFF +
                       2 * ZC_MAX_RING_DEPTH * sizeof(struct zc_cq_ent) <=
                   ZC_CTRL_BYTES,
               "rings fit the leading page");

// ---- helpers (zc_common.c) ----
uint64_t zc_parse_size(
    const char* s);  // 4096, 64K, 64KB, 64KiB, 1M, 2G; dies on error
// The i-th element of a seeded pseudo-random permutation of [0, n), n >= 1.
uint64_t zc_perm(uint64_t i, uint64_t n, uint64_t seed);
uint32_t zc_crc32c(const void* buf, size_t len);
uint64_t zc_splitmix64(uint64_t x);
// The scratch pattern: the 8 B word at byte offset off (multiple of 8) of
// namespace ns.
static inline uint64_t zc_pattern_word(uint32_t ns, uint64_t off) {
  return zc_splitmix64(((uint64_t)ns << 48) ^ (off >> 3));
}
uint64_t zc_now_ns(void);
double zc_tsc_hz(void);  // measured once
static inline uint64_t zc_rdtsc(void) { return __builtin_ia32_rdtsc(); }
void zc_pin_cpu(int cpu);  // no-op when cpu < 0
int zc_dev_numa_node(const char* ibdev);
// Create a memfd of ZC_CTRL_BYTES + pool_size, bound to node (if >= 0) and
// pre-faulted. Returns the fd and sets *base.
int zc_shm_create(uint64_t pool_size, int hugetlb, int node, uint8_t** base);
uint8_t* zc_shm_map(int fd, uint64_t* total);  // map a received memfd
void zc_shm_init_ctrl(struct zc_shm_ctrl* c, const struct zc_storage_cfg* cfg);
// Attach the SQ/CQ ring pair of blkd worker w.
void zc_shm_attach_rings(uint8_t* base, uint32_t w, struct zc_ring* sq,
                         struct zc_ring* cq);
int zc_parse_cpus(const char* list, int* cpus,
                  int max);  // comma list; returns count
// TCP and Unix-socket helpers
int zc_send_all(int fd, const void* buf, size_t len);
int zc_recv_all(int fd, void* buf, size_t len);
int zc_tcp_listen(const char* hostport);
int zc_tcp_connect(const char* hostport);
int zc_send_fd(int sock, int fd, const void* msg, size_t len);
int zc_recv_fd(int sock, int* fd, void* msg, size_t len);
