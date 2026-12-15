// SPDX-License-Identifier: Apache-2.0
// zc_client: initiator-side load generator and checker for zc_frontend.
// Keeps --inflight-bytes / --obj-size operations outstanding across --qps QPs
// for --duration seconds, then runs a separate verification pass.
//   GET: GET_REQ -> frontend RDMA WRITEs the value -> GET_RESP
//   PUT: PUT_RESERVE -> PUT_GRANT(slot) -> client RDMA WRITE into the slot ->
//        WRITE CQE -> PUT_COMMIT -> PUT_ACK after the NVMe write
#include <getopt.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include "zc_rdma.h"

enum { WR_RECV = 0, WR_SEND = 1, WR_WRITE = 2 };
enum { OP_IDLE = 0, OP_GET = 1, OP_RESERVE = 2, OP_WRITING = 3, OP_COMMIT = 4 };
#define HIST_US 100000

struct opts {
  const char *dev, *server, *json;
  int gid_idx, cpu, seq, expect_pattern, put;
  uint32_t qps;
  uint64_t obj_size, inflight_bytes, key_lo, key_hi, seed, verify;
  double duration;
  int have_keys;
};
static struct opts O = {.qps = 1, .cpu = -1, .seed = 1, .duration = 10};

static void usage(void) {
  fprintf(stderr,
          "usage: zc_client --dev IBDEV --server IP:PORT --obj-size SZ --inflight-bytes SZ\n"
          "  [--op get|put] [--gid-idx N] [--qps N] [--duration S] [--keys A:B] [--pattern rand|seq]\n"
          "  [--seed N] [--verify N] [--expect-pattern] [--cpu N] [--json PATH]\n"
          "  PUT keys come from a random permutation of --keys, so each is written once before any\n"
          "  repeats. PUT verification reads back a sample of keys acknowledged during the run and\n"
          "  checks their per-block stamps.\n");
  exit(2);
}

static void parse(int argc, char **argv) {
  static const struct option lo[] = {
      {"dev", 1, 0, 'd'}, {"gid-idx", 1, 0, 'g'}, {"server", 1, 0, 's'}, {"qps", 1, 0, 'q'},
      {"obj-size", 1, 0, 'o'}, {"inflight-bytes", 1, 0, 'i'}, {"duration", 1, 0, 't'},
      {"keys", 1, 0, 'k'}, {"pattern", 1, 0, 'p'}, {"seed", 1, 0, 'S'}, {"verify", 1, 0, 'v'},
      {"expect-pattern", 0, 0, 'E'}, {"cpu", 1, 0, 'c'}, {"json", 1, 0, 'j'}, {"op", 1, 0, 'O'}, {0}};
  for (int o; (o = getopt_long(argc, argv, "", lo, NULL)) != -1;) {
    switch (o) {
      case 'd': O.dev = optarg; break;
      case 'g': O.gid_idx = atoi(optarg); break;
      case 's': O.server = optarg; break;
      case 'q': O.qps = (uint32_t)atoi(optarg); break;
      case 'o': O.obj_size = zc_parse_size(optarg); break;
      case 'i': O.inflight_bytes = zc_parse_size(optarg); break;
      case 't': O.duration = atof(optarg); break;
      case 'k':
        if (sscanf(optarg, "%lu:%lu", &O.key_lo, &O.key_hi) != 2 || O.key_hi <= O.key_lo)
          zc_die("--keys must be A:B with A < B (half-open)");
        O.have_keys = 1;
        break;
      case 'p':
        if (!strcmp(optarg, "seq")) O.seq = 1;
        else if (strcmp(optarg, "rand")) zc_die("--pattern must be rand or seq");
        break;
      case 'S': O.seed = strtoull(optarg, NULL, 10); break;
      case 'v': O.verify = strtoull(optarg, NULL, 10); break;
      case 'E': O.expect_pattern = 1; break;
      case 'c': O.cpu = atoi(optarg); break;
      case 'j': O.json = optarg; break;
      case 'O':
        if (!strcmp(optarg, "put")) O.put = 1;
        else if (strcmp(optarg, "get")) zc_die("--op must be get or put");
        break;
      default: usage();
    }
  }
  if (!O.dev || !O.server || !O.obj_size || !O.inflight_bytes) usage();
  if (O.obj_size % ZC_ALIGN) zc_die("--obj-size must be a multiple of 4 KiB");
  if (O.qps < 1 || O.qps > ZC_MAX_QPS) zc_die("--qps must be 1..%d", ZC_MAX_QPS);
}

static uint64_t rng_state, seq_next;
static int cur_put;  // the kind of op start_op issues next
static uint64_t next_key(void) {
  uint64_t span = O.key_hi - O.key_lo;
  if (O.seq) return O.key_lo + seq_next++ % span;
  // Keys are immutable, so random PUTs walk a permutation: every key is new
  // until the range is exhausted, and the LBAs stay random.
  if (O.put) return O.key_lo + zc_perm(seq_next++ % span, span, O.seed);
  rng_state = zc_splitmix64(rng_state);
  return O.key_lo + rng_state % span;
}

struct op {
  uint64_t t_issue;
  uint64_t key;
  uint32_t gen, state, slot, flags;
};

struct ctx {
  struct zc_dev d;
  struct ibv_cq *cq;
  struct ibv_qp *qp[ZC_MAX_QPS];
  struct ibv_mr *mr, *rmr;
  uint8_t *buf;
  struct zc_get_resp *rbuf;
  uint32_t credits[ZC_MAX_QPS], rq_per_qp;
  struct zc_hello_server hs;
  struct op *ops;
  uint64_t nops;
};

struct counters {
  uint64_t ok, busy, nokey, exists, errors, bytes;
};

static void post_msg(struct ctx *c, uint32_t op, uint16_t type, uint32_t flags) {
  uint32_t q = op % O.qps;
  struct op *o = &c->ops[op];
  struct zc_get_req r = {.type = type, .qp = (uint16_t)q, .flags = flags,
                         .req_id = ((uint64_t)++o->gen << 32) | op, .key = o->key, .len = (uint32_t)O.obj_size};
  if (type == ZC_MSG_PUT_COMMIT) r.slot = o->slot;
  else r.dst_off_4k = (uint32_t)((uint64_t)op * O.obj_size / 4096);
  struct ibv_sge sg = {.addr = (uintptr_t)&r, .length = sizeof(r)};
  struct ibv_send_wr w = {.wr_id = ((uint64_t)WR_SEND << 60) | op, .sg_list = &sg, .num_sge = 1,
                          .opcode = IBV_WR_SEND, .send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE},
                     *bad;
  if (!c->credits[q]) zc_die("internal: posted without credit");
  c->credits[q]--;
  if (ibv_post_send(c->qp[q], &w, &bad)) zc_die("ibv_post_send: %s", strerror(errno));
}

static void post_put_write(struct ctx *c, uint32_t op) {
  uint32_t q = op % O.qps;
  struct ibv_sge sg = {.addr = (uintptr_t)(c->buf + (uint64_t)op * O.obj_size), .length = (uint32_t)O.obj_size,
                       .lkey = c->mr->lkey};
  struct ibv_send_wr w = {.wr_id = ((uint64_t)WR_WRITE << 60) | op, .sg_list = &sg, .num_sge = 1,
                          .opcode = IBV_WR_RDMA_WRITE, .send_flags = IBV_SEND_SIGNALED,
                          .wr.rdma = {.remote_addr = c->hs.pool_addr + (uint64_t)c->ops[op].slot * O.obj_size,
                                      .rkey = c->hs.pool_rkey}},
                     *bad;
  if (ibv_post_send(c->qp[q], &w, &bad)) zc_die("ibv_post_send(WRITE): %s", strerror(errno));
}

// PUT payload stamp: the first and last word of every 4 KiB block carry the
// key and the block number, so a read-back detects swapped or torn values.
static uint64_t stamp_word(uint64_t key, uint64_t block) {
  return zc_splitmix64(key ^ (block << 48) ^ 0x5354414d50ull);
}

static void stamp(uint8_t *dst, uint64_t key) {
  uint64_t *w = (uint64_t *)dst;
  for (uint64_t b = 0; b < O.obj_size / 4096; b++) {
    w[b * 512] = stamp_word(key, b);
    w[b * 512 + 511] = ~stamp_word(key, b);
  }
}

static int check_stamp(const uint8_t *src, uint64_t key) {
  const uint64_t *w = (const uint64_t *)src;
  for (uint64_t b = 0; b < O.obj_size / 4096; b++)
    if (w[b * 512] != stamp_word(key, b) || w[b * 512 + 511] != ~stamp_word(key, b)) return -1;
  return 0;
}

static void start_op(struct ctx *c, uint32_t op, uint64_t key, uint32_t flags) {
  struct op *o = &c->ops[op];
  if (cur_put) stamp(c->buf + (uint64_t)op * O.obj_size, key);
  o->key = key;
  o->flags = flags;
  o->t_issue = zc_now_ns();
  o->state = cur_put ? OP_RESERVE : OP_GET;
  post_msg(c, op, cur_put ? ZC_MSG_PUT_RESERVE : ZC_MSG_GET_REQ, flags);
}

static void repost_recv(struct ctx *c, uint32_t q, uint32_t i) {
  struct ibv_sge sg = {.addr = (uintptr_t)&c->rbuf[q * c->rq_per_qp + i], .length = sizeof(struct zc_get_resp),
                       .lkey = c->rmr->lkey};
  struct ibv_recv_wr w = {.wr_id = ((uint64_t)WR_RECV << 60) | ((uint64_t)q << 32) | i, .sg_list = &sg,
                          .num_sge = 1},
                     *bad;
  if (ibv_post_recv(c->qp[q], &w, &bad)) zc_die("ibv_post_recv: %s", strerror(errno));
}

// Poll once and advance op state machines. Each op that finishes (success,
// BUSY or error) is appended to done[] with its final reply.
static int step(struct ctx *c, struct counters *k, uint32_t *done, struct zc_get_resp *final, int max) {
  struct ibv_wc wc[64];
  int n = ibv_poll_cq(c->cq, 64, wc), ndone = 0;
  if (n < 0) zc_die("ibv_poll_cq failed");
  for (int i = 0; i < n; i++) {
    uint64_t type = wc[i].wr_id >> 60;
    if (wc[i].status != IBV_WC_SUCCESS)
      zc_die("work completion %s (wr_id 0x%lx vendor_err 0x%x)", ibv_wc_status_str(wc[i].status),
             (unsigned long)wc[i].wr_id, wc[i].vendor_err);
    if (type == WR_SEND) continue;
    if (type == WR_WRITE) {  // the payload is in the slot: commit only now
      uint32_t op = (uint32_t)(wc[i].wr_id & 0xffffffffu);
      c->ops[op].state = OP_COMMIT;
      post_msg(c, op, ZC_MSG_PUT_COMMIT, 0);
      continue;
    }
    uint32_t q = (uint32_t)((wc[i].wr_id >> 32) & 0xfffffff), ix = (uint32_t)wc[i].wr_id;
    struct zc_get_resp r = c->rbuf[q * c->rq_per_qp + ix];
    c->credits[q] += r.credits;
    repost_recv(c, q, ix);
    uint32_t op = (uint32_t)r.req_id;
    if (op >= c->nops || (uint32_t)(r.req_id >> 32) != c->ops[op].gen)
      zc_die("reply for op %u generation %u does not match an outstanding request", op,
             (uint32_t)(r.req_id >> 32));
    struct op *o = &c->ops[op];
    if (r.type == ZC_MSG_PUT_GRANT && r.status == ZC_ST_OK) {
      o->slot = r.slot;
      o->state = OP_WRITING;
      post_put_write(c, op);
      continue;
    }
    if (r.status == ZC_ST_RDONLY) zc_die("PUT rejected: the frontend is read-only (start it with --allow-write)");
    if (r.status == ZC_ST_OK) {
      k->ok++;
      k->bytes += r.len;
    } else if (r.status == ZC_ST_BUSY) {
      k->busy++;
    } else if (r.status == ZC_ST_EXISTS) {
      k->exists++;  // keys are immutable: the caller moves on to another key
    } else if (r.status == ZC_ST_NOKEY) {
      k->nokey++;
      k->errors++;
    } else {
      k->errors++;
    }
    o->state = OP_IDLE;
    if (ndone < max) {
      done[ndone] = op;
      final[ndone] = r;
      ndone++;
    }
  }
  return ndone;
}

static uint64_t hist_pct(const uint32_t *h, uint64_t total, double p) {
  uint64_t want = (uint64_t)(p * (double)total), acc = 0;
  for (uint64_t i = 0; i < HIST_US; i++)
    if ((acc += h[i]) > want) return i;
  return HIST_US;
}

static int check_pattern(const uint8_t *src, uint64_t key, uint32_t ns_count) {
  uint64_t off = (key / ns_count) * O.obj_size;
  const uint64_t *w = (const uint64_t *)src;
  for (uint64_t j = 0; j < O.obj_size / 8; j++)
    if (w[j] != zc_pattern_word((uint32_t)(key % ns_count), off + j * 8)) return -1;
  return 0;
}

// Run one op to completion, retrying BUSY. Returns the final reply.
static struct zc_get_resp run_one(struct ctx *c, struct counters *k, uint64_t key, uint32_t flags) {
  uint32_t done[64];
  struct zc_get_resp fin[64];
  for (;;) {
    start_op(c, 0, key, flags);
    int n;
    while ((n = step(c, k, done, fin, 64)) == 0) {
    }
    if (fin[0].status != ZC_ST_BUSY) return fin[0];
  }
}

int main(int argc, char **argv) {
  parse(argc, argv);
  zc_pin_cpu(O.cpu);
  rng_state = O.seed;
  uint64_t nops = O.inflight_bytes / O.obj_size;
  if (!nops) zc_die("--inflight-bytes must hold at least one object");
  struct ctx c = {0};
  zc_dev_open(&c.d, O.dev, O.gid_idx);
  uint64_t buf_len = nops * O.obj_size;
  c.buf = mmap(NULL, buf_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (c.buf == MAP_FAILED) zc_die_errno("mmap client buffer");
  madvise(c.buf, buf_len, MADV_HUGEPAGE);
  memset(c.buf, 0, buf_len);
  c.mr = ibv_reg_mr(c.d.pd, c.buf, buf_len, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
  if (!c.mr) zc_die_errno("ibv_reg_mr(client buffer)");
  // Each op has at most one message and one WRITE outstanding.
  c.rq_per_qp = (uint32_t)((nops + O.qps - 1) / O.qps);
  c.cq = ibv_create_cq(c.d.ctx, (int)(O.qps * c.rq_per_qp * 3 + 64), NULL, NULL, 0);
  if (!c.cq) zc_die_errno("ibv_create_cq");
  size_t rb = (size_t)O.qps * c.rq_per_qp * sizeof(struct zc_get_resp);
  c.rbuf = aligned_alloc(4096, (rb + 4095) & ~4095ul);
  c.rmr = ibv_reg_mr(c.d.pd, c.rbuf, rb, IBV_ACCESS_LOCAL_WRITE);
  if (!c.rbuf || !c.rmr) zc_die_errno("recv buffers");

  struct zc_hello_client hc = {.magic = ZC_MAGIC, .version = ZC_VERSION, .nqps = O.qps,
                               .obj_size = O.obj_size, .buf_addr = (uintptr_t)c.buf, .buf_len = buf_len,
                               .rkey = c.mr->rkey, .mtu = c.d.port.active_mtu};
  memcpy(hc.gid, c.d.gid.raw, 16);
  for (uint32_t q = 0; q < O.qps; q++) {
    c.qp[q] = zc_qp_create(&c.d, c.cq, 2 * c.rq_per_qp + 16, c.rq_per_qp + 16);
    hc.qp[q] = (struct zc_qp_info){.qpn = c.qp[q]->qp_num, .psn = (uint32_t)zc_splitmix64(q + 101) & 0xffffff};
  }
  int s = zc_tcp_connect(O.server);
  struct zc_hello_server *hs = &c.hs;
  if (zc_send_all(s, &hc, sizeof(hc)) || zc_recv_all(s, hs, sizeof(*hs))) zc_die("handshake with %s", O.server);
  if (hs->status) zc_die("server rejected the run: %s", hs->err);
  if (hs->slot_size != O.obj_size)
    zc_die("server slot size %lu differs from --obj-size %lu", (unsigned long)hs->slot_size,
           (unsigned long)O.obj_size);
  if (c.rq_per_qp > hs->credits_per_qp)
    zc_die("%u outstanding ops per QP exceed the %u credits the server grants; raise --qps", c.rq_per_qp,
           hs->credits_per_qp);
  if (!O.have_keys) O.key_lo = 0, O.key_hi = hs->num_keys;
  if (O.key_hi > hs->num_keys)
    zc_die("--keys end %lu is past the server's %lu keys", (unsigned long)O.key_hi, (unsigned long)hs->num_keys);
  for (uint32_t q = 0; q < O.qps; q++) {
    zc_qp_connect(&c.d, c.qp[q], hc.qp[q].psn, &hs->qp[q], hs->gid, (enum ibv_mtu)hs->mtu,
                  IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_LOCAL_WRITE);
    for (uint32_t i = 0; i < c.rq_per_qp; i++) repost_recv(&c, q, i);
    c.credits[q] = hs->credits_per_qp;
  }

  c.ops = calloc(nops, sizeof(*c.ops));
  c.nops = nops;
  uint32_t *hist = calloc(HIST_US + 1, sizeof(uint32_t));
  struct counters k = {0};
  uint64_t outstanding = 0;
  uint64_t t0 = zc_now_ns(), t_end = t0 + (uint64_t)(O.duration * 1e9), t_last = t0;
  cur_put = O.put;
  uint64_t *sample = calloc(O.verify ? O.verify : 1, sizeof(uint64_t)), nsample = 0, acked = 0,
           srng = O.seed ^ 0xacedull;
  for (uint32_t i = 0; i < nops; i++) {
    start_op(&c, i, next_key(), 0);
    outstanding++;
  }
  uint32_t done[64];
  struct zc_get_resp fin[64];
  while (outstanding) {
    int n = step(&c, &k, done, fin, 64);
    uint64_t now = n ? zc_now_ns() : 0;
    for (int i = 0; i < n; i++) {
      uint32_t op = done[i];
      outstanding--;
      if (fin[i].status == ZC_ST_OK && O.put) {
        // Uniform sample of acknowledged keys, verified after the timed run.
        acked++;
        if (nsample < O.verify) {
          sample[nsample++] = c.ops[op].key;
        } else if (O.verify) {
          srng = zc_splitmix64(srng);
          uint64_t j = srng % acked;
          if (j < O.verify) sample[j] = c.ops[op].key;
        }
      }
      if (fin[i].status == ZC_ST_OK) {
        uint64_t us = (now - c.ops[op].t_issue) / 1000;
        hist[us < HIST_US ? us : HIST_US]++;
        t_last = now;
      }
      if (now < t_end) {
        start_op(&c, op, next_key(), 0);
        outstanding++;
      }
    }
  }
  double elapsed = (t_last - t0) / 1e9;
  struct counters timed = k;

  // Verification pass, outside the timed window, one op at a time in slot 0.
  // GET: CRC of a separate target read, plus the pattern with --expect-pattern.
  // PUT: read back a uniform sample of keys acknowledged during the timed run,
  // without rewriting them, and check their stamps and the target CRC.
  uint64_t vrng = O.seed ^ 0x5a5a5a5aull, crc_bad = 0, pat_bad = 0, vdone = 0;
  uint32_t ns_count = hs->ns_count;
  struct counters vk = {0};
  uint64_t vtotal = O.put ? nsample : O.verify;
  cur_put = 0;
  for (; vdone < vtotal; vdone++) {
    uint64_t key;
    if (O.put) {
      key = sample[vdone];
    } else {
      vrng = zc_splitmix64(vrng);
      key = O.key_lo + vrng % (O.key_hi - O.key_lo);
    }
    memset(c.buf, 0xee, O.obj_size);
    struct zc_get_resp r = run_one(&c, &vk, key, ZC_REQ_FLAG_VERIFY_CRC);
    if (r.status != ZC_ST_OK) continue;
    if (zc_crc32c(c.buf, O.obj_size) != r.crc32c) crc_bad++;
    if (O.put ? check_stamp(c.buf, key) : (O.expect_pattern && check_pattern(c.buf, key, ns_count))) pat_bad++;
  }
  k.errors += vk.errors;
  shutdown(s, SHUT_RDWR);
  close(s);

  double gbps = elapsed > 0 ? timed.bytes * 8.0 / elapsed / 1e9 : 0;
  uint64_t p50 = hist_pct(hist, timed.ok, 0.50), p99 = hist_pct(hist, timed.ok, 0.99),
           p999 = hist_pct(hist, timed.ok, 0.999);
  const char *opname = O.put ? "put" : "get";
  fprintf(stderr, "zc_client: %lu ops %.1f Gb/s (%.0f ops/s) busy=%lu nokey=%lu errors=%lu p50 %lu us p99 %lu us; "
          "verify %lu: crc mismatch %lu, pattern mismatch %lu\n", (unsigned long)timed.ok, gbps,
          elapsed > 0 ? timed.ok / elapsed : 0, (unsigned long)timed.busy, (unsigned long)timed.nokey,
          (unsigned long)k.errors, (unsigned long)p50, (unsigned long)p99, (unsigned long)vdone,
          (unsigned long)crc_bad, (unsigned long)pat_bad);
  if (O.json) {
    FILE *f = fopen(O.json, "w");
    if (!f) zc_die_errno(O.json);
    fprintf(f,
            "{\"op\": \"%s\", \"qps\": %u, \"obj_size\": %lu, \"outstanding\": %lu, \"inflight_bytes\": %lu,\n"
            " \"pattern\": \"%s\", \"elapsed_s\": %.3f, \"ops_ok\": %lu, \"busy\": %lu, \"nokey\": %lu,"
            " \"exists\": %lu,\n"
            " \"errors\": %lu, \"bytes\": %lu, \"gbps\": %.2f, \"lat_us\": {\"p50\": %lu, \"p99\": %lu, \"p999\": %lu},\n"
            " \"verify\": {\"n\": %lu, \"crc_mismatch\": %lu, \"pattern_mismatch\": %lu, \"pattern_checked\": %d}}\n",
            opname, O.qps, (unsigned long)O.obj_size, (unsigned long)nops, (unsigned long)buf_len,
            O.seq ? "seq" : "rand", elapsed, (unsigned long)timed.ok, (unsigned long)timed.busy,
            (unsigned long)timed.nokey, (unsigned long)timed.exists, (unsigned long)k.errors, (unsigned long)timed.bytes, gbps,
            (unsigned long)p50, (unsigned long)p99, (unsigned long)p999, (unsigned long)vdone,
            (unsigned long)crc_bad, (unsigned long)pat_bad, O.expect_pattern || O.put);
    fclose(f);
  }
  if (O.verify && vdone == 0) {
    fprintf(stderr, "zc_client: nothing was verified (no acknowledged %s)\n", O.put ? "PUTs" : "GETs");
    return 3;
  }
  return k.errors || crc_bad || pat_bad ? 3 : 0;
}
