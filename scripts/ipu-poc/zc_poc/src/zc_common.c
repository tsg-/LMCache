// SPDX-License-Identifier: Apache-2.0
#include "zc_common.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <nmmintrin.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MFD_HUGE_2MB
#define MFD_HUGE_2MB (21u << 26)
#endif
#define ZC_MPOL_BIND 2

uint64_t zc_parse_size(const char *s) {
  // Digits, then an optional K, M or G (either case), then an optional B or iB.
  char *end;
  if (!s || *s < '0' || *s > '9') zc_die("bad size '%s'", s ? s : "");
  errno = 0;
  unsigned long long v = strtoull(s, &end, 10);
  if (errno) zc_die("bad size '%s'", s);
  int shift = 0;
  switch (*end) {
    case 'k': case 'K': shift = 10; end++; break;
    case 'm': case 'M': shift = 20; end++; break;
    case 'g': case 'G': shift = 30; end++; break;
    default: break;
  }
  if (shift && end[0] == 'i' && end[1] == 'B') end += 2;
  else if (shift && end[0] == 'B') end++;
  if (*end) zc_die("bad size '%s'", s);
  if (shift && v > (UINT64_MAX >> shift)) zc_die("size '%s' overflows", s);
  return (uint64_t)v << shift;
}

uint64_t zc_perm(uint64_t i, uint64_t n, uint64_t seed) {
  // Cycle-walk a bijection on [0, 2^k) until the value falls in [0, n): the
  // result is a permutation of [0, n). Each round is an odd multiply, an add
  // and an xorshift, all invertible modulo 2^k.
  int k = 1;
  while (k < 64 && (1ull << k) < n) k++;
  uint64_t mask = k == 64 ? ~0ull : (1ull << k) - 1, x = i;
  uint64_t mul = (zc_splitmix64(seed) | 1), add = zc_splitmix64(seed ^ 0x5eedull);
  do {
    for (int r = 0; r < 3; r++) {
      x = (x * mul + add) & mask;
      x ^= x >> ((k + 1) / 2);
    }
  } while (x >= n);
  return x;
}

uint32_t zc_crc32c(const void *buf, size_t len) {
  const uint8_t *p = buf;
  uint64_t c = 0xffffffffu;
  for (; len >= 8; len -= 8, p += 8) {
    uint64_t w;
    memcpy(&w, p, 8);
    c = _mm_crc32_u64(c, w);
  }
  for (; len; len--) c = _mm_crc32_u8((uint32_t)c, *p++);
  return (uint32_t)c ^ 0xffffffffu;
}

uint64_t zc_splitmix64(uint64_t x) {
  x += 0x9e3779b97f4a7c15ull;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

uint64_t zc_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

double zc_tsc_hz(void) {
  static double hz;
  if (hz == 0) {
    uint64_t t0 = zc_now_ns(), c0 = zc_rdtsc();
    struct timespec d = {0, 100000000};
    nanosleep(&d, NULL);
    hz = (double)(zc_rdtsc() - c0) * 1e9 / (double)(zc_now_ns() - t0);
  }
  return hz;
}

void zc_pin_cpu(int cpu) {
  if (cpu < 0) return;
  cpu_set_t s;
  CPU_ZERO(&s);
  CPU_SET(cpu, &s);
  if (sched_setaffinity(0, sizeof(s), &s)) zc_die_errno("sched_setaffinity");
}

int zc_dev_numa_node(const char *ibdev) {
  char path[256];
  snprintf(path, sizeof(path), "/sys/class/infiniband/%s/device/numa_node", ibdev);
  FILE *f = fopen(path, "r");
  int node = -1;
  if (f) {
    if (fscanf(f, "%d", &node) != 1) node = -1;
    fclose(f);
  }
  return node;
}

int zc_shm_create(uint64_t pool_size, int hugetlb, int node, uint8_t **base) {
  unsigned flags = MFD_CLOEXEC | (hugetlb ? MFD_HUGETLB | MFD_HUGE_2MB : 0);
  int fd = memfd_create("zc_pool", flags);
  if (fd < 0) zc_die_errno("memfd_create");
  uint64_t total = ZC_SHM_BYTES(pool_size);
  if (ftruncate(fd, (off_t)total)) zc_die_errno("ftruncate memfd (hugepages reserved?)");
  uint8_t *p = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) zc_die_errno("mmap memfd");
  if (node >= 1024) zc_die("NUMA node %d out of range", node);
  if (node >= 0) {
    unsigned long mask[16] = {0};
    mask[node / 64] = 1ul << (node % 64);
    if (syscall(SYS_mbind, p, total, ZC_MPOL_BIND, mask, 1024ul, 0u))
      zc_die_errno("mbind");
  }
  for (uint64_t off = 0; off < total; off += 4096) p[off] = 0;  // fault on the bound node
  *base = p;
  return fd;
}

uint8_t *zc_shm_map(int fd, uint64_t *total) {
  struct stat st;
  if (fstat(fd, &st)) zc_die_errno("fstat memfd");
  *total = (uint64_t)st.st_size;
  uint8_t *p = mmap(NULL, *total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) zc_die_errno("mmap received memfd");
  return p;
}

void zc_shm_init_ctrl(struct zc_shm_ctrl *c, const struct zc_storage_cfg *cfg) {
  memset(c, 0, sizeof(*c));
  c->magic = ZC_MAGIC;
  c->version = ZC_VERSION;
  c->cfg = *cfg;
  for (uint32_t w = 0; w < cfg->workers; w++)
    if (zc_ring_init(&c->sq[w], cfg->ring_depth / cfg->workers, sizeof(struct zc_sq_ent)) ||
        zc_ring_init(&c->cq[w], cfg->cq_depth / cfg->workers, sizeof(struct zc_cq_ent)))
      zc_die("per-worker ring depths must be powers of two");
}

void zc_shm_attach_rings(uint8_t *base, uint32_t w, struct zc_ring *sq, struct zc_ring *cq) {
  struct zc_shm_ctrl *c = (struct zc_shm_ctrl *)base;
  uint64_t sqd = c->cfg.ring_depth / c->cfg.workers, cqd = c->cfg.cq_depth / c->cfg.workers;
  zc_ring_attach(sq, &c->sq[w], base + ZC_SQ_ENTS_OFF + w * sqd * sizeof(struct zc_sq_ent));
  zc_ring_attach(cq, &c->cq[w], base + ZC_CQ_ENTS_OFF + w * cqd * sizeof(struct zc_cq_ent));
}

int zc_parse_cpus(const char *list, int *cpus, int max) {
  int n = 0;
  char *dup = strdup(list), *save = NULL;
  for (char *t = strtok_r(dup, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
    if (n == max) zc_die("at most %d CPUs in '%s'", max, list);
    cpus[n++] = atoi(t);
  }
  free(dup);
  return n;
}

int zc_send_all(int fd, const void *buf, size_t len) {
  const char *p = buf;
  while (len) {
    ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -1;
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

int zc_recv_all(int fd, void *buf, size_t len) {
  char *p = buf;
  while (len) {
    ssize_t n = recv(fd, p, len, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -1;
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

static struct addrinfo *resolve(const char *hostport, int passive) {
  char host[128];
  const char *colon = strrchr(hostport, ':');
  if (!colon || (size_t)(colon - hostport) >= sizeof(host)) zc_die("bad host:port '%s'", hostport);
  memcpy(host, hostport, (size_t)(colon - hostport));
  host[colon - hostport] = 0;
  struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM,
                           .ai_flags = passive ? AI_PASSIVE : 0}, *res;
  if (getaddrinfo(host, colon + 1, &hints, &res)) zc_die("cannot resolve '%s'", hostport);
  return res;
}

int zc_tcp_listen(const char *hostport) {
  struct addrinfo *res = resolve(hostport, 1);
  int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  if (fd < 0) zc_die_errno("socket");
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  if (bind(fd, res->ai_addr, res->ai_addrlen) || listen(fd, 1)) zc_die_errno("listen");
  freeaddrinfo(res);
  return fd;
}

int zc_tcp_connect(const char *hostport) {
  struct addrinfo *res = resolve(hostport, 0);
  int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  if (fd < 0) zc_die_errno("socket");
  if (connect(fd, res->ai_addr, res->ai_addrlen)) zc_die_errno("connect");
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  freeaddrinfo(res);
  return fd;
}

int zc_send_fd(int sock, int fd, const void *msg, size_t len) {
  char ctl[CMSG_SPACE(sizeof(int))] = {0};
  struct iovec iov = {.iov_base = (void *)msg, .iov_len = len};
  struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl,
                     .msg_controllen = sizeof(ctl)};
  struct cmsghdr *c = CMSG_FIRSTHDR(&m);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &fd, sizeof(int));
  return sendmsg(sock, &m, 0) == (ssize_t)len ? 0 : -1;
}

int zc_recv_fd(int sock, int *fd, void *msg, size_t len) {
  char ctl[CMSG_SPACE(sizeof(int))];
  struct iovec iov = {.iov_base = msg, .iov_len = len};
  struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl,
                     .msg_controllen = sizeof(ctl)};
  if (recvmsg(sock, &m, MSG_WAITALL) != (ssize_t)len || (m.msg_flags & MSG_CTRUNC)) return -1;
  struct cmsghdr *c = CMSG_FIRSTHDR(&m);
  if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len != CMSG_LEN(sizeof(int)))
    return -1;
  memcpy(fd, CMSG_DATA(c), sizeof(int));
  return 0;
}
