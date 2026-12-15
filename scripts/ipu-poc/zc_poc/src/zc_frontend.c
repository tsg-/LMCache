// SPDX-License-Identifier: Apache-2.0
// zc_frontend: target-side KV frontend for the zc_poc GET path. One poller
// owns the RDMA QPs, the key index and the slot pool; storage reads go
// through the shared SQ/CQ rings to blkd (a separate process with
// --mode ipc, a thread with --mode inproc). Serves one client run.
#include <getopt.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <dirent.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "zc_blkd_core.h"
#include "zc_rdma.h"

enum { WR_RECV = 0, WR_WRITE = 1, WR_RESP = 2 };
#define WRID(type, qp, ix) (((uint64_t)(type) << 60) | ((uint64_t)(qp) << 40) | (uint64_t)(ix))
#define WR_TYPE(w) ((uint32_t)((w) >> 60))
#define WR_QP(w) ((uint32_t)(((w) >> 40) & 0xfffff))
#define WR_IX(w) ((uint32_t)((w) & 0xffffffffffull))
#define CHAIN 128

struct opts {
  const char *dev, *listen, *blkd, *json, *ns_list;
  int gid_idx, cpu, node, hugetlb, copy, fifo, inproc, nblkd_cpus, writable;
  int blkd_cpus[ZC_MAX_WORKERS];
  uint32_t workers;
  uint64_t pool_size, slot_size, num_keys;
  uint32_t ring_depth, cq_depth, rq_depth;
};

struct hent {
  uint64_t key;
  uint64_t byte_off;
  uint32_t ns;
  uint32_t pad;
};

enum { SLOT_GET = 0, SLOT_PUT_RESERVED = 1, SLOT_PUT_WRITING = 2 };
struct slot {
  uint64_t req_id;
  uint64_t raddr;
  uint64_t key;
  uint32_t len;
  uint16_t qp;
  uint16_t flags;
  uint32_t crc;
  uint32_t state;
};

struct stats {
  uint64_t gets_ok, puts_ok, exists, busy, nokey, eio, einval, rdonly, bytes, writes, resps, loops, busy_tsc, idle_tsc;
};

static struct opts O = {.gid_idx = 0, .cpu = -1, .node = -2, .hugetlb = 1, .workers = 1,
                        .ring_depth = 2048, .cq_depth = 0, .rq_depth = 1024};
static struct hent *H;
static uint64_t Hmask;

static void usage(void) {
  fprintf(stderr,
          "usage: zc_frontend --dev IBDEV --listen IP:PORT --ns PATH[,PATH...] --slot-size SZ\n"
          "  --pool-size SZ --num-keys N [--gid-idx N] [--mode ipc|inproc] [--blkd SOCK]\n"
          "  [--ring-depth N] [--cq-depth N] [--rq-depth N] [--reuse lifo|fifo] [--copy-payload]\n"
          "  [--blkd-threads K] [--cpu N] [--blkd-cpu N[,N...]] [--numa-node N] [--no-hugetlb|--hugetlb]\n"
          "  [--allow-write] [--json PATH]\n");
  exit(2);
}

static int is_pow2(uint64_t v) { return v && !(v & (v - 1)); }

static void parse(int argc, char **argv) {
  static const struct option lo[] = {
      {"dev", 1, 0, 'd'}, {"gid-idx", 1, 0, 'g'}, {"listen", 1, 0, 'l'}, {"pool-size", 1, 0, 'p'},
      {"slot-size", 1, 0, 's'}, {"mode", 1, 0, 'm'}, {"blkd", 1, 0, 'b'}, {"ns", 1, 0, 'n'},
      {"ring-depth", 1, 0, 'r'}, {"cq-depth", 1, 0, 'q'}, {"rq-depth", 1, 0, 'R'},
      {"reuse", 1, 0, 'u'}, {"copy-payload", 0, 0, 'C'}, {"cpu", 1, 0, 'c'}, {"blkd-cpu", 1, 0, 'P'},
      {"numa-node", 1, 0, 'N'}, {"no-hugetlb", 0, 0, 'H'}, {"hugetlb", 0, 0, 'h'}, {"num-keys", 1, 0, 'k'},
      {"json", 1, 0, 'j'}, {"blkd-threads", 1, 0, 'T'}, {"allow-write", 0, 0, 'W'}, {0}};
  const char *mode = "ipc", *reuse = "lifo";
  for (int o; (o = getopt_long(argc, argv, "", lo, NULL)) != -1;) {
    switch (o) {
      case 'd': O.dev = optarg; break;
      case 'g': O.gid_idx = atoi(optarg); break;
      case 'l': O.listen = optarg; break;
      case 'p': O.pool_size = zc_parse_size(optarg); break;
      case 's': O.slot_size = zc_parse_size(optarg); break;
      case 'm': mode = optarg; break;
      case 'b': O.blkd = optarg; break;
      case 'n': O.ns_list = optarg; break;
      case 'r': O.ring_depth = (uint32_t)atoi(optarg); break;
      case 'q': O.cq_depth = (uint32_t)atoi(optarg); break;
      case 'R': O.rq_depth = (uint32_t)atoi(optarg); break;
      case 'u': reuse = optarg; break;
      case 'C': O.copy = 1; break;
      case 'c': O.cpu = atoi(optarg); break;
      case 'P': O.nblkd_cpus = zc_parse_cpus(optarg, O.blkd_cpus, ZC_MAX_WORKERS); break;
      case 'T': O.workers = (uint32_t)atoi(optarg); break;
      case 'W': O.writable = 1; break;
      case 'N': O.node = atoi(optarg); break;
      case 'H': O.hugetlb = 0; break;
      case 'h': O.hugetlb = 1; break;
      case 'k': O.num_keys = strtoull(optarg, NULL, 10); break;
      case 'j': O.json = optarg; break;
      default: usage();
    }
  }
  if (!O.dev || !O.listen || !O.ns_list || !O.slot_size || !O.pool_size || !O.num_keys) usage();
  if (!strcmp(mode, "inproc")) O.inproc = 1;
  else if (strcmp(mode, "ipc")) zc_die("--mode must be ipc or inproc");
  if (!O.inproc && !O.blkd) zc_die("--mode ipc needs --blkd SOCK");
  if (!strcmp(reuse, "fifo")) O.fifo = 1;
  else if (strcmp(reuse, "lifo")) zc_die("--reuse must be lifo or fifo");
  if (!O.cq_depth) O.cq_depth = 2 * O.ring_depth;
  if (O.copy && O.writable) zc_die("--copy-payload is a GET control; it does not apply with --allow-write");
  if (O.workers < 1 || O.workers > ZC_MAX_WORKERS || (O.workers & (O.workers - 1)))
    zc_die("--blkd-threads must be a power of two <= %d", ZC_MAX_WORKERS);
  if (O.inproc && O.nblkd_cpus && (uint32_t)O.nblkd_cpus != O.workers)
    zc_die("--blkd-cpu lists %d CPUs for %u blkd threads", O.nblkd_cpus, O.workers);
}

static void validate_static(uint64_t data_slots) {
  if (!is_pow2(O.slot_size) || O.slot_size < ZC_ALIGN || O.slot_size > ZC_BUF_CHUNK)
    zc_die("--slot-size must be a power of two between 4 KiB and 1 GiB");
  if (O.pool_size % O.slot_size || data_slots == 0)
    zc_die("--pool-size must be a non-zero multiple of --slot-size%s", O.copy ? " (two slots with --copy-payload)" : "");
  if (!is_pow2(O.ring_depth) || O.ring_depth > ZC_MAX_RING_DEPTH)
    zc_die("--ring-depth must be a power of two <= %u", ZC_MAX_RING_DEPTH);
  if (!is_pow2(O.cq_depth) || O.cq_depth < O.ring_depth || O.cq_depth > 2 * ZC_MAX_RING_DEPTH)
    zc_die("--cq-depth must be a power of two in [ring-depth, %u]", 2 * ZC_MAX_RING_DEPTH);
  if (O.ring_depth < O.workers) zc_die("--ring-depth must be at least --blkd-threads");
  uint64_t one_qp = data_slots < O.rq_depth ? data_slots : O.rq_depth;
  if (one_qp > O.ring_depth)
    zc_die("--ring-depth %u is below the %lu reads one QP can have in flight (min of slots and --rq-depth)",
           O.ring_depth, (unsigned long)one_qp);
}

static uint32_t parse_ns(struct zc_storage_cfg *cfg) {
  char *list = strdup(O.ns_list), *save = NULL;
  for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
    if (cfg->ns_count == ZC_MAX_NS) zc_die("at most %d namespaces", ZC_MAX_NS);
    if (strlen(t) >= ZC_PATH_MAX) zc_die("namespace path too long: %s", t);
    strcpy(cfg->ns[cfg->ns_count++], t);
  }
  free(list);
  return cfg->ns_count;
}

static int dir_has_entries(const char *path) {
  DIR *d = opendir(path);
  if (!d) zc_die("--allow-write cannot read %s: %s", path, strerror(errno));
  int n = 0;
  for (struct dirent *e; (e = readdir(d));) n += e->d_name[0] != '.';
  closedir(d);
  return n;
}

// Fails closed: anything it cannot read stops the run.
static dev_t dev_of(const char *path) {
  struct stat st;
  if (stat(path, &st)) zc_die("--allow-write cannot stat %s: %s", path, strerror(errno));
  return S_ISBLK(st.st_mode) ? st.st_rdev : 0;
}

// An exported namespace has no local holders and no mount, so check nvmet by
// device number. A missing nvmet configfs means nothing is exported.
static int nvmet_exports(dev_t rd) {
  const char *root = "/sys/kernel/config/nvmet/subsystems";
  DIR *subs = opendir(root);
  if (!subs) {
    if (errno == ENOENT) return 0;
    zc_die("--allow-write cannot read %s: %s", root, strerror(errno));
  }
  int found = 0;
  for (struct dirent *s; !found && (s = readdir(subs));) {
    if (s->d_name[0] == '.') continue;
    char nsdir[512];
    snprintf(nsdir, sizeof(nsdir), "%s/%s/namespaces", root, s->d_name);
    DIR *nss = opendir(nsdir);
    if (!nss) zc_die("--allow-write cannot read %s: %s", nsdir, strerror(errno));
    for (struct dirent *n; !found && (n = readdir(nss));) {
      if (n->d_name[0] == '.') continue;
      char path[1024], buf[256] = "", en[8] = "";
      snprintf(path, sizeof(path), "%s/%s/enable", nsdir, n->d_name);
      FILE *f = fopen(path, "r");
      if (!f || !fgets(en, sizeof(en), f)) zc_die("--allow-write cannot read %s", path);
      fclose(f);
      if (en[0] != '1') continue;
      snprintf(path, sizeof(path), "%s/%s/device_path", nsdir, n->d_name);
      f = fopen(path, "r");
      if (!f || !fgets(buf, sizeof(buf), f)) zc_die("--allow-write cannot read %s", path);
      fclose(f);
      buf[strcspn(buf, "\n")] = 0;
      found = dev_of(buf) == rd;
    }
    closedir(nss);
  }
  closedir(subs);
  return found;
}

// Writing a block device that something holds, mounts or exports would corrupt
// it. Devices are matched by number, covering symlinks and partitions.
static void refuse_busy_targets(const struct zc_storage_cfg *cfg) {
  for (uint32_t i = 0; i < cfg->ns_count; i++) {
    dev_t rd = dev_of(cfg->ns[i]);
    if (!rd) continue;  // a regular file: nothing else can hold it
    dev_t devs[256];
    int ndev = 0;
    devs[ndev++] = rd;
    char sys[128], path[512];
    snprintf(sys, sizeof(sys), "/sys/dev/block/%u:%u", major(rd), minor(rd));
    snprintf(path, sizeof(path), "%s/holders", sys);
    int held = dir_has_entries(path);
    DIR *d = opendir(sys);
    if (!d) zc_die("--allow-write cannot read %s: %s", sys, strerror(errno));
    for (struct dirent *e; (e = readdir(d));) {  // partitions of the device
      unsigned ma, mi;
      snprintf(path, sizeof(path), "%s/%s/partition", sys, e->d_name);
      if (e->d_name[0] == '.' || access(path, F_OK)) continue;
      snprintf(path, sizeof(path), "%s/%s/holders", sys, e->d_name);
      held += dir_has_entries(path);
      snprintf(path, sizeof(path), "%s/%s/dev", sys, e->d_name);
      FILE *f = fopen(path, "r");
      if (!f || fscanf(f, "%u:%u", &ma, &mi) != 2) zc_die("--allow-write cannot read %s", path);
      fclose(f);
      if (ndev < 256) devs[ndev++] = makedev(ma, mi);
    }
    closedir(d);
    FILE *m = fopen("/proc/self/mountinfo", "r");
    if (!m) zc_die("--allow-write cannot read /proc/self/mountinfo");
    char line[4096];
    int mounted = 0;
    while (fgets(line, sizeof(line), m)) {
      unsigned ma, mi;
      if (sscanf(line, "%*u %*u %u:%u", &ma, &mi) != 2) continue;
      for (int k = 0; k < ndev; k++) mounted |= makedev(ma, mi) == devs[k];
    }
    fclose(m);
    if (held || mounted)
      zc_die("--allow-write refuses %s: it or a partition is %s", cfg->ns[i], held ? "held (md/dm)" : "mounted");
    if (nvmet_exports(rd)) zc_die("--allow-write refuses %s: an enabled nvmet namespace exports it", cfg->ns[i]);
  }
}

// Keys are immutable: a key is absent, being written (one PUT in flight), or
// stored. GET serves only stored keys; PUT_RESERVE needs an absent key.
enum { KEY_ABSENT = 0, KEY_WRITING = 1, KEY_STORED = 2 };
static uint8_t *KEYST;

static void index_build(const struct zc_shm_ctrl *ctrl) {
  uint32_t nns = ctrl->cfg.ns_count;
  for (uint32_t i = 0; i < nns; i++) {
    uint64_t keys_i = O.num_keys > i ? (O.num_keys - i + nns - 1) / nns : 0;
    if (keys_i * O.slot_size > ctrl->ns[i].bytes)
      zc_die("--num-keys %lu puts key data past namespace %s (%lu B)", (unsigned long)O.num_keys,
             ctrl->cfg.ns[i], (unsigned long)ctrl->ns[i].bytes);
  }
  uint64_t cap = 1;
  while (cap < 2 * O.num_keys) cap <<= 1;
  H = malloc(cap * sizeof(*H));
  if (!H) zc_die("index allocation of %lu entries failed", (unsigned long)cap);
  for (uint64_t i = 0; i < cap; i++) H[i].key = UINT64_MAX;
  Hmask = cap - 1;
  for (uint64_t k = 0; k < O.num_keys; k++) {
    uint64_t h = zc_splitmix64(k) & Hmask;
    while (H[h].key != UINT64_MAX) h = (h + 1) & Hmask;
    H[h] = (struct hent){.key = k, .ns = (uint32_t)(k % nns), .byte_off = (k / nns) * O.slot_size};
  }
}

static const struct hent *index_find(uint64_t key) {
  for (uint64_t h = zc_splitmix64(key) & Hmask;; h = (h + 1) & Hmask) {
    if (H[h].key == UINT64_MAX) return NULL;  // empty, so UINT64_MAX never matches
    if (H[h].key == key) return &H[h];
  }
}

// ---- slot free list: LIFO stack or FIFO queue ----
static uint32_t *FREE, Fcap, Fhead, Fcount;
static void free_put(uint32_t s) {
  if (O.fifo) FREE[(Fhead + Fcount) % Fcap] = s;
  else FREE[Fcount] = s;
  Fcount++;
}
static int free_get(uint32_t *s) {
  if (!Fcount) return -1;
  Fcount--;
  if (O.fifo) {
    *s = FREE[Fhead];
    Fhead = (Fhead + 1) % Fcap;
  } else {
    *s = FREE[Fcount];
  }
  return 0;
}

static struct zc_blkd W[ZC_MAX_WORKERS];
static void *blkd_thread(void *arg) {
  uintptr_t w = (uintptr_t)arg;
  zc_pin_cpu(O.nblkd_cpus ? O.blkd_cpus[w] : -1);
  zc_blkd_run(&W[w]);
  return NULL;
}

int main(int argc, char **argv) {
  parse(argc, argv);
  uint64_t nslots = O.pool_size / O.slot_size, data_slots = O.copy ? nslots / 2 : nslots;
  validate_static(data_slots);
  struct zc_storage_cfg cfg = {.ring_depth = O.ring_depth, .cq_depth = O.cq_depth, .workers = O.workers,
                               .writable = (uint32_t)O.writable, .slot_size = O.slot_size,
                               .pool_size = O.pool_size};
  parse_ns(&cfg);
  if (O.writable) refuse_busy_targets(&cfg);
  int node = O.node == -2 ? zc_dev_numa_node(O.dev) : O.node;
  zc_pin_cpu(O.cpu);

  uint8_t *base;
  int memfd = zc_shm_create(O.pool_size, O.hugetlb, node, &base);
  struct zc_shm_ctrl *ctrl = (struct zc_shm_ctrl *)base;
  uint8_t *pool = base + ZC_CTRL_BYTES;
  zc_shm_init_ctrl(ctrl, &cfg);

  pthread_t pt[ZC_MAX_WORKERS];
  int psock = -1;
  if (O.inproc) {
    if (zc_blkd_open(W, base)) zc_die("%s", ctrl->err);
    for (uintptr_t w = 0; w < O.workers; w++) pthread_create(&pt[w], NULL, blkd_thread, (void *)w);
  } else {
    psock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (psock < 0) zc_die_errno("socket");
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", O.blkd);
    if (connect(psock, (struct sockaddr *)&a, sizeof(a))) zc_die_errno("connect to zc_blkd");
    uint64_t hello = ZC_MAGIC;
    char reply[sizeof(ctrl->err)];
    if (zc_send_fd(psock, memfd, &hello, sizeof(hello)) || zc_recv_all(psock, reply, sizeof(reply)))
      zc_die("zc_blkd hand-off failed");
    if (strcmp(reply, "ok")) zc_die("zc_blkd: %s", reply);
  }
  if (atomic_load_explicit(&ctrl->ready, memory_order_acquire) != 1) zc_die("blkd not ready: %s", ctrl->err);
  index_build(ctrl);
  KEYST = calloc(O.num_keys, 1);
  if (!O.writable) memset(KEYST, KEY_STORED, O.num_keys);
  struct zc_ring sq[ZC_MAX_WORKERS], cq[ZC_MAX_WORKERS];
  for (uint32_t w = 0; w < O.workers; w++) zc_shm_attach_rings(base, w, &sq[w], &cq[w]);
  uint32_t rr = 0;

  FREE = malloc(data_slots * sizeof(uint32_t));
  Fcap = (uint32_t)data_slots;
  for (uint32_t s = (uint32_t)data_slots; s-- > 0;) free_put(s);
  struct slot *slots = calloc(data_slots, sizeof(*slots));

  struct zc_dev d = {0};
  zc_dev_open(&d, O.dev, O.gid_idx);
  struct ibv_device_attr da;
  if (ibv_query_device(d.ctx, &da)) zc_die_errno("ibv_query_device");
  uint32_t send_wr = 2 * O.rq_depth + 32;
  if (send_wr > (uint32_t)da.max_qp_wr || O.rq_depth > (uint32_t)da.max_qp_wr)
    zc_die("--rq-depth %u needs %u send WRs per QP; the device allows %d", O.rq_depth, send_wr, da.max_qp_wr);
  // PUT needs clients to write into slots. One MR means one rkey for the whole pool.
  struct ibv_mr *pool_mr = ibv_reg_mr(d.pd, pool, O.pool_size,
                                      IBV_ACCESS_LOCAL_WRITE | (O.writable ? IBV_ACCESS_REMOTE_WRITE : 0));
  if (!pool_mr) zc_die_errno("ibv_reg_mr(pool)");

  double hz = zc_tsc_hz();  // 100 ms calibration, before any client is waiting
  int ls = zc_tcp_listen(O.listen);
  fprintf(stderr, "zc_frontend: %s, %lu slots of %lu B (%s%s), ring %u, node %d, listening %s\n",
          O.inproc ? "inproc" : "ipc", (unsigned long)data_slots, (unsigned long)O.slot_size,
          O.fifo ? "fifo" : "lifo", O.copy ? ", copy" : "", O.ring_depth, node, O.listen);
  int cs = accept(ls, NULL, NULL);
  if (cs < 0) zc_die_errno("accept");
  struct zc_hello_client hc;
  struct zc_hello_server hs = {.magic = ZC_MAGIC, .slot_size = O.slot_size, .num_keys = O.num_keys,
                               .credits_per_qp = O.rq_depth, .ns_count = cfg.ns_count};
  if (zc_recv_all(cs, &hc, sizeof(hc))) zc_die("client hello");
  uint32_t nqps = hc.nqps;
  uint64_t inflight_max = data_slots < (uint64_t)nqps * O.rq_depth ? data_slots : (uint64_t)nqps * O.rq_depth;
  if (hc.magic != ZC_MAGIC || hc.version != ZC_VERSION) snprintf(hs.err, sizeof(hs.err), "protocol mismatch");
  else if (nqps < 1 || nqps > ZC_MAX_QPS) snprintf(hs.err, sizeof(hs.err), "qps must be 1..%d", ZC_MAX_QPS);
  else if (hc.obj_size != O.slot_size)
    snprintf(hs.err, sizeof(hs.err), "client object size %lu differs from the frontend slot size %lu",
             (unsigned long)hc.obj_size, (unsigned long)O.slot_size);
  else if (inflight_max > O.ring_depth)
    snprintf(hs.err, sizeof(hs.err), "ring-depth %u is below the %lu reads %u QPs can have in flight",
             O.ring_depth, (unsigned long)inflight_max, nqps);
  if (hs.err[0]) {
    hs.status = 1;
    zc_send_all(cs, &hs, sizeof(hs));
    zc_die("client rejected: %s", hs.err);
  }
  int cqe = (int)(nqps * (O.rq_depth + send_wr) + 64);
  if (cqe > da.max_cqe) zc_die("CQ of %d entries exceeds the device limit %d", cqe, da.max_cqe);
  struct ibv_cq *wcq = ibv_create_cq(d.ctx, cqe, NULL, NULL, 0);
  if (!wcq) zc_die_errno("ibv_create_cq");
  struct ibv_qp **qps = calloc(nqps, sizeof(*qps));
  struct zc_get_req *rbuf = aligned_alloc(4096, ((size_t)nqps * O.rq_depth * sizeof(*rbuf) + 4095) & ~4095ul);
  struct ibv_mr *rmr = ibv_reg_mr(d.pd, rbuf, (size_t)nqps * O.rq_depth * sizeof(*rbuf), IBV_ACCESS_LOCAL_WRITE);
  if (!rbuf || !rmr) zc_die_errno("recv buffers");
  enum ibv_mtu mtu = d.port.active_mtu < (enum ibv_mtu)hc.mtu ? d.port.active_mtu : (enum ibv_mtu)hc.mtu;
  for (uint32_t q = 0; q < nqps; q++) {
    qps[q] = zc_qp_create(&d, wcq, send_wr, O.rq_depth);
    hs.qp[q] = (struct zc_qp_info){.qpn = qps[q]->qp_num, .psn = (uint32_t)zc_splitmix64(q + 1) & 0xffffff};
    zc_qp_connect(&d, qps[q], hs.qp[q].psn, &hc.qp[q], hc.gid, mtu, O.writable ? IBV_ACCESS_REMOTE_WRITE : 0);
    for (uint32_t i = 0; i < O.rq_depth; i++) {
      struct zc_get_req *b = &rbuf[(size_t)q * O.rq_depth + i];
      struct ibv_sge sg = {.addr = (uintptr_t)b, .length = sizeof(*b), .lkey = rmr->lkey};
      struct ibv_recv_wr w = {.wr_id = WRID(WR_RECV, q, i), .sg_list = &sg, .num_sge = 1}, *bad;
      if (ibv_post_recv(qps[q], &w, &bad)) zc_die_errno("ibv_post_recv");
    }
  }
  hs.nqps = nqps;
  hs.mtu = mtu;
  hs.pool_addr = (uintptr_t)pool;
  hs.pool_rkey = pool_mr->rkey;
  hs.writable = (uint32_t)O.writable;
  memcpy(hs.gid, d.gid.raw, 16);
  if (zc_send_all(cs, &hs, sizeof(hs))) zc_die("server hello");

  // per-QP chains, posted once per loop
  struct ibv_send_wr *sw = calloc((size_t)nqps * CHAIN, sizeof(*sw));
  struct ibv_sge *ss = calloc((size_t)nqps * CHAIN, sizeof(*ss));
  struct zc_get_resp *rs = calloc((size_t)nqps * CHAIN, sizeof(*rs));
  struct ibv_recv_wr *rw = calloc((size_t)nqps * CHAIN, sizeof(*rw));
  struct ibv_sge *rsg = calloc((size_t)nqps * CHAIN, sizeof(*rsg));
  uint32_t *nsw = calloc(nqps, sizeof(uint32_t)), *nrw = calloc(nqps, sizeof(uint32_t));
  struct stats st = {0};

#define FLUSH_SEND(q)                                                          \
  do {                                                                         \
    if (nsw[q]) {                                                              \
      struct ibv_send_wr *bad_;                                                \
      for (uint32_t i_ = 0; i_ + 1 < nsw[q]; i_++)                             \
        sw[(size_t)(q) * CHAIN + i_].next = &sw[(size_t)(q) * CHAIN + i_ + 1]; \
      sw[(size_t)(q) * CHAIN + nsw[q] - 1].next = NULL;                        \
      if (ibv_post_send(qps[q], &sw[(size_t)(q) * CHAIN], &bad_))              \
        zc_die("ibv_post_send: %s", strerror(errno));                          \
      nsw[q] = 0;                                                              \
    }                                                                          \
  } while (0)
#define FLUSH_RECV(q)                                                          \
  do {                                                                         \
    if (nrw[q]) {                                                              \
      struct ibv_recv_wr *bad_;                                                \
      for (uint32_t i_ = 0; i_ + 1 < nrw[q]; i_++)                             \
        rw[(size_t)(q) * CHAIN + i_].next = &rw[(size_t)(q) * CHAIN + i_ + 1]; \
      rw[(size_t)(q) * CHAIN + nrw[q] - 1].next = NULL;                        \
      if (ibv_post_recv(qps[q], &rw[(size_t)(q) * CHAIN], &bad_))              \
        zc_die("ibv_post_recv: %s", strerror(errno));                          \
      nrw[q] = 0;                                                              \
    }                                                                          \
  } while (0)

  // A response SEND is inline, so its payload only needs to live until posting.
#define REPLY(q, type_, rid, status_, crc_, len_)                                    \
  do {                                                                               \
    if (nsw[q] == CHAIN) FLUSH_SEND(q);                                              \
    size_t i_ = (size_t)(q) * CHAIN + nsw[q]++;                                      \
    rs[i_] = (struct zc_get_resp){.type = (type_), .status = (status_),              \
                                  .credits = 1, .req_id = (rid), .crc32c = (crc_),   \
                                  .len = (len_)};                                    \
    ss[i_] = (struct ibv_sge){.addr = (uintptr_t)&rs[i_], .length = sizeof(rs[i_])}; \
    sw[i_] = (struct ibv_send_wr){.wr_id = WRID(WR_RESP, q, 0), .sg_list = &ss[i_],  \
                                  .num_sge = 1, .opcode = IBV_WR_SEND,               \
                                  .send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE}; \
  } while (0)
#define RESP(q, rid, status_, crc_, len_) REPLY(q, ZC_MSG_GET_RESP, rid, status_, crc_, len_)

  struct pollfd cpf = {.fd = cs, .events = POLLIN};
  uint64_t last = zc_rdtsc(), t_start = zc_now_ns(), t_print = t_start, prev_bytes = 0;
  uint64_t slot_bytes = O.slot_size, bounce_base = data_slots * O.slot_size;
  struct ibv_wc wc[64];
  for (;;) {
    int work = 0;
    int n = ibv_poll_cq(wcq, 64, wc);
    if (n < 0) zc_die("ibv_poll_cq failed");
    for (int i = 0; i < n; i++) {
      uint64_t w = wc[i].wr_id;
      uint32_t q = WR_QP(w), ix = WR_IX(w);
      if (wc[i].status != IBV_WC_SUCCESS)
        zc_die("work completion %s (type %u qp %u ix %u vendor_err 0x%x)", ibv_wc_status_str(wc[i].status),
               WR_TYPE(w), q, ix, wc[i].vendor_err);
      if (WR_TYPE(w) == WR_RECV) {
        struct zc_get_req req = rbuf[(size_t)q * O.rq_depth + ix];
        if (nrw[q] == CHAIN) FLUSH_RECV(q);
        size_t ri = (size_t)q * CHAIN + nrw[q]++;
        rsg[ri] = (struct ibv_sge){.addr = (uintptr_t)&rbuf[(size_t)q * O.rq_depth + ix],
                                   .length = sizeof(req), .lkey = rmr->lkey};
        rw[ri] = (struct ibv_recv_wr){.wr_id = w, .sg_list = &rsg[ri], .num_sge = 1};
        uint32_t rtype = req.type == ZC_MSG_GET_REQ ? ZC_MSG_GET_RESP
                         : req.type == ZC_MSG_PUT_RESERVE ? ZC_MSG_PUT_GRANT : ZC_MSG_PUT_ACK;
        if (req.type == ZC_MSG_PUT_COMMIT) {
          struct slot *sl = req.slot < data_slots ? &slots[req.slot] : NULL;
          if (!sl || sl->state != SLOT_PUT_RESERVED || sl->key != req.key || sl->qp != q || req.len != sl->len) {
            st.einval++;
            REPLY(q, ZC_MSG_PUT_ACK, req.req_id, ZC_ST_EINVAL, 0, 0);
            continue;
          }
          const struct hent *he = index_find(req.key);
          sl->state = SLOT_PUT_WRITING;
          sl->req_id = req.req_id;
          struct zc_sq_ent e = {.tag = req.slot, .ns = (uint16_t)he->ns, .flags = ZC_SQ_WRITE, .len = req.len,
                                .byte_off = he->byte_off, .pool_off = (uint64_t)req.slot * slot_bytes};
          int pushed = -1;
          for (uint32_t t = 0; t < O.workers && pushed; t++) pushed = zc_ring_push(&sq[rr++ & (O.workers - 1)], &e);
          if (pushed) zc_die("SQ rings full on PUT commit; ring-depth validation is wrong");
          continue;
        }
        uint64_t dst = (uint64_t)req.dst_off_4k * 4096;
        if ((req.type != ZC_MSG_GET_REQ && req.type != ZC_MSG_PUT_RESERVE) || req.len == 0 ||
            req.len > slot_bytes || req.len % ZC_ALIGN ||
            (req.type == ZC_MSG_GET_REQ && dst + req.len > hc.buf_len)) {
          st.einval++;
          REPLY(q, rtype, req.req_id, ZC_ST_EINVAL, 0, 0);
          continue;
        }
        if (req.type == ZC_MSG_PUT_RESERVE && !O.writable) {
          st.rdonly++;
          REPLY(q, rtype, req.req_id, ZC_ST_RDONLY, 0, 0);
          continue;
        }
        const struct hent *he = index_find(req.key);
        uint32_t s;
        if (!he || (req.type == ZC_MSG_GET_REQ && KEYST[req.key] != KEY_STORED)) {
          st.nokey++;
          REPLY(q, rtype, req.req_id, ZC_ST_NOKEY, 0, 0);
          continue;
        }
        if (req.type == ZC_MSG_PUT_RESERVE) {
          if (KEYST[req.key] != KEY_ABSENT) {
            st.exists++;
            REPLY(q, rtype, req.req_id, ZC_ST_EXISTS, 0, 0);
            continue;
          }
          if (free_get(&s)) {
            st.busy++;
            REPLY(q, rtype, req.req_id, ZC_ST_BUSY, 0, 0);
            continue;
          }
          // The key is not readable until its NVMe write completes.
          KEYST[req.key] = KEY_WRITING;
          slots[s] = (struct slot){.req_id = req.req_id, .key = req.key, .len = req.len, .qp = (uint16_t)q,
                                   .state = SLOT_PUT_RESERVED};
          REPLY(q, rtype, req.req_id, ZC_ST_OK, s, req.len);
          continue;
        }
        if (free_get(&s)) {
          st.busy++;
          RESP(q, req.req_id, ZC_ST_BUSY, 0, 0);
          continue;
        }
        slots[s] = (struct slot){.req_id = req.req_id, .raddr = hc.buf_addr + dst, .len = req.len,
                                 .qp = (uint16_t)q, .flags = (uint16_t)req.flags, .state = SLOT_GET};
        struct zc_sq_ent e = {.tag = s, .ns = (uint16_t)he->ns, .flags = (uint16_t)req.flags,
                              .len = req.len, .byte_off = he->byte_off, .pool_off = (uint64_t)s * slot_bytes};
        int pushed = -1;
        for (uint32_t t = 0; t < O.workers && pushed; t++) pushed = zc_ring_push(&sq[rr++ & (O.workers - 1)], &e);
        if (pushed) {  // unreachable while validation holds
          free_put(s);
          st.busy++;
          RESP(q, req.req_id, ZC_ST_BUSY, 0, 0);
        }
      } else if (WR_TYPE(w) == WR_WRITE) {
        struct slot *sl = &slots[ix];
        st.writes++;
        st.gets_ok++;
        st.bytes += sl->len;
        RESP(sl->qp, sl->req_id, ZC_ST_OK, sl->crc, sl->len);
        free_put(ix);
      } else {
        st.resps++;
      }
    }
    work |= n > 0;
    struct zc_cq_ent c;
    for (uint32_t w = 0; w < O.workers; w++)
    for (int k = 0; k < 128 && zc_ring_pop(&cq[w], &c) == 0; k++) {
      struct slot *sl = &slots[c.tag];
      uint32_t q = sl->qp;
      work = 1;
      if (sl->state == SLOT_PUT_WRITING) {
        int ok = c.res == (int32_t)sl->len;
        KEYST[sl->key] = ok ? KEY_STORED : KEY_ABSENT;  // publish only after a full-length write
        if (ok) {
          st.puts_ok++;
          st.bytes += sl->len;
        } else {
          st.eio++;
        }
        REPLY(q, ZC_MSG_PUT_ACK, sl->req_id, ok ? ZC_ST_OK : ZC_ST_EIO, 0, ok ? sl->len : 0);
        free_put(c.tag);
        continue;
      }
      if (c.res != (int32_t)sl->len) {
        st.eio++;
        RESP(q, sl->req_id, ZC_ST_EIO, 0, 0);
        free_put(c.tag);
        continue;
      }
      sl->crc = c.crc32c;
      uint64_t src = (uint64_t)c.tag * slot_bytes;
      if (O.copy) {
        memcpy(pool + bounce_base + src, pool + src, sl->len);
        src += bounce_base;
      }
      if (nsw[q] == CHAIN) FLUSH_SEND(q);
      size_t i_ = (size_t)q * CHAIN + nsw[q]++;
      ss[i_] = (struct ibv_sge){.addr = (uintptr_t)(pool + src), .length = sl->len, .lkey = pool_mr->lkey};
      sw[i_] = (struct ibv_send_wr){.wr_id = WRID(WR_WRITE, q, c.tag), .sg_list = &ss[i_], .num_sge = 1,
                                    .opcode = IBV_WR_RDMA_WRITE, .send_flags = IBV_SEND_SIGNALED,
                                    .wr.rdma = {.remote_addr = sl->raddr, .rkey = hc.rkey}};
    }
    for (uint32_t q = 0; q < nqps; q++) {
      FLUSH_RECV(q);
      FLUSH_SEND(q);
    }
    uint64_t now = zc_rdtsc();
    if (work) st.busy_tsc += now - last;
    else st.idle_tsc += now - last;
    last = now;
    if ((++st.loops & 4095) == 0) {
      if (atomic_load_explicit(&ctrl->ready, memory_order_acquire) == 2) zc_die("blkd failed: %s", ctrl->err);
      uint64_t tn = zc_now_ns();
      if (tn - t_print >= 1000000000ull) {
        fprintf(stderr, "  t=%5.1fs %7.1f Gb/s busy-replies %lu slots-free %u\n", (tn - t_start) / 1e9,
                (st.bytes - prev_bytes) * 8.0 / (tn - t_print), (unsigned long)st.busy, Fcount);
        prev_bytes = st.bytes;
        t_print = tn;
      }
      if (poll(&cpf, 1, 0) > 0) {
        char b;
        if (recv(cs, &b, 1, MSG_DONTWAIT) <= 0) break;  // client finished
      }
    }
  }
  double elapsed = (zc_now_ns() - t_start) / 1e9;
  atomic_store(&ctrl->stop, 1);
  if (O.inproc)
    for (uint32_t w = 0; w < O.workers; w++) pthread_join(pt[w], NULL);
  // Workers merge their counters once, on stop; wait for them before reading.
  for (int i = 0; i < 200 && atomic_load_explicit(&ctrl->workers_done, memory_order_acquire) < O.workers; i++)
    usleep(10000);
  if (!O.inproc) close(psock);
  double busy = st.busy_tsc / hz, idle = st.idle_tsc / hz;
  struct zc_blkd_stats *ps = &ctrl->stats;
  fprintf(stderr, "zc_frontend: gets=%lu puts=%lu busy=%lu nokey=%lu eio=%lu einval=%lu poller busy %.1f%%\n",
          (unsigned long)st.gets_ok, (unsigned long)st.puts_ok, (unsigned long)st.busy, (unsigned long)st.nokey, (unsigned long)st.eio,
          (unsigned long)st.einval, busy + idle > 0 ? 100 * busy / (busy + idle) : 0);
  char pcpus[128] = "";
  for (int i = 0; i < O.nblkd_cpus; i++)
    snprintf(pcpus + strlen(pcpus), sizeof(pcpus) - strlen(pcpus), "%s%d", i ? ", " : "", O.blkd_cpus[i]);
  if (O.json) {
    FILE *f = fopen(O.json, "w");
    if (!f) zc_die_errno(O.json);
    fprintf(f,
            "{\"mode\": \"%s\", \"blkd_threads\": %u, \"reuse\": \"%s\", \"copy_payload\": %d,\n"
            " \"slot_size\": %lu, \"slots\": %lu,\n"
            " \"ring_depth\": %u, \"qps\": %u, \"numa_node\": %d, \"hugetlb\": %d, \"elapsed_s\": %.3f,\n"
            " \"writable\": %d, \"puts_ok\": %lu, \"exists\": %lu, \"rdonly\": %lu,\n"
            " \"gets_ok\": %lu, \"busy\": %lu, \"nokey\": %lu, \"eio\": %lu, \"einval\": %lu, \"bytes\": %lu,\n"
            " \"poller_busy_s\": %.3f, \"poller_idle_s\": %.3f, \"cpu\": %d, \"blkd_cpus\": [%s],\n"
            " \"blkd\": {\"reads\": %lu, \"read_bytes\": %lu, \"writes\": %lu, \"write_bytes\": %lu,"
            " \"errors\": %lu, \"busy_s\": %.3f, \"idle_s\": %.3f}}\n",
            O.inproc ? "inproc" : "ipc", O.workers, O.fifo ? "fifo" : "lifo", O.copy, (unsigned long)O.slot_size,
            (unsigned long)data_slots, O.ring_depth, nqps, node, O.hugetlb, elapsed, O.writable,
            (unsigned long)st.puts_ok, (unsigned long)st.exists, (unsigned long)st.rdonly,
            (unsigned long)st.gets_ok,
            (unsigned long)st.busy, (unsigned long)st.nokey, (unsigned long)st.eio, (unsigned long)st.einval,
            (unsigned long)st.bytes, busy, idle, O.cpu, pcpus, (unsigned long)ps->reads, (unsigned long)ps->read_bytes,
            (unsigned long)ps->writes, (unsigned long)ps->write_bytes, (unsigned long)ps->errors,
            ps->busy_tsc / hz, ps->idle_tsc / hz);
    fclose(f);
  }
  return 0;
}
