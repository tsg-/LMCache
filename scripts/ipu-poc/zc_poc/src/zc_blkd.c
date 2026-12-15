// SPDX-License-Identifier: Apache-2.0
// zc_blkd: the separate storage process. Receives the pool memfd from
// zc_frontend over a Unix socket (SCM_RIGHTS), takes its storage config from
// the shared page, and serves the rings until the frontend stops it.
#include <getopt.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "zc_blkd_core.h"

static void usage(void) {
  fprintf(stderr, "usage: zc_blkd --sock PATH [--cpu N[,N...]] [--json PATH]\n"
                  "  one CPU per worker; the worker count comes from the frontend config\n");
  exit(2);
}

static struct zc_blkd W[ZC_MAX_WORKERS];
static int CPUS[ZC_MAX_WORKERS], NCPUS;
static void *serve(void *arg) {
  uintptr_t w = (uintptr_t)arg;
  zc_pin_cpu(NCPUS ? CPUS[w] : -1);
  zc_blkd_run(&W[w]);
  return NULL;
}

int main(int argc, char **argv) {
  const char *sock_path = NULL, *json = NULL;
  static const struct option opts[] = {{"sock", 1, 0, 's'}, {"cpu", 1, 0, 'c'}, {"json", 1, 0, 'j'}, {0}};
  for (int o; (o = getopt_long(argc, argv, "", opts, NULL)) != -1;) {
    if (o == 's') sock_path = optarg;
    else if (o == 'c') NCPUS = zc_parse_cpus(optarg, CPUS, ZC_MAX_WORKERS);
    else if (o == 'j') json = optarg;
    else usage();
  }
  if (!sock_path) usage();
  int ls = socket(AF_UNIX, SOCK_STREAM, 0);
  if (ls < 0) zc_die_errno("socket");
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  snprintf(a.sun_path, sizeof(a.sun_path), "%s", sock_path);
  unlink(sock_path);
  if (bind(ls, (struct sockaddr *)&a, sizeof(a)) || listen(ls, 1)) zc_die_errno("bind unix socket");
  int s = accept(ls, NULL, NULL);
  if (s < 0) zc_die_errno("accept");
  int memfd;
  uint64_t hello;
  if (zc_recv_fd(s, &memfd, &hello, sizeof(hello)) || hello != ZC_MAGIC) zc_die("bad hello from frontend");
  uint64_t total;
  uint8_t *base = zc_shm_map(memfd, &total);
  struct zc_shm_ctrl *ctrl = (struct zc_shm_ctrl *)base;
  if (total != ZC_SHM_BYTES(ctrl->cfg.pool_size)) zc_die("memfd size does not match the shared config");
  zc_pin_cpu(NCPUS ? CPUS[0] : -1);
  char reply[sizeof(ctrl->err)] = "ok";
  int rc = 0;
  if (NCPUS && (uint32_t)NCPUS != ctrl->cfg.workers) {
    snprintf(ctrl->err, sizeof(ctrl->err), "zc_blkd has %d CPUs for %u workers", NCPUS, ctrl->cfg.workers);
    atomic_store(&ctrl->ready, 2);
    rc = -1;
  } else {
    rc = zc_blkd_open(W, base);
  }
  if (rc) snprintf(reply, sizeof(reply), "%s", ctrl->err);
  zc_send_all(s, reply, sizeof(reply));
  if (rc) zc_die("%s", ctrl->err);
  pthread_t t[ZC_MAX_WORKERS];
  for (uintptr_t w = 0; w < ctrl->cfg.workers; w++) pthread_create(&t[w], NULL, serve, (void *)w);
  struct pollfd pf = {.fd = s, .events = POLLIN};
  while (!atomic_load(&ctrl->stop)) {
    if (poll(&pf, 1, 200) > 0) break;  // frontend closed the socket
  }
  atomic_store(&ctrl->stop, 1);
  for (uint32_t w = 0; w < ctrl->cfg.workers; w++) pthread_join(t[w], NULL);
  struct zc_blkd_stats *st = &ctrl->stats;
  double hz = zc_tsc_hz(), busy = (double)st->busy_tsc / hz, idle = (double)st->idle_tsc / hz;
  fprintf(stderr, "zc_blkd: %u workers reads=%lu writes=%lu errors=%lu busy=%.1f%%%s%s\n", ctrl->cfg.workers,
          (unsigned long)st->reads, (unsigned long)st->writes, (unsigned long)st->errors,
          busy + idle > 0 ? 100 * busy / (busy + idle) : 0, ctrl->err[0] ? "; " : "", ctrl->err);
  if (json) {
    FILE *f = fopen(json, "w");
    if (f) {
      fprintf(f,
              "{\"reads\": %lu, \"read_bytes\": %lu, \"writes\": %lu, \"write_bytes\": %lu,"
              " \"errors\": %lu, \"busy_s\": %.3f, \"idle_s\": %.3f}\n",
              (unsigned long)st->reads, (unsigned long)st->read_bytes, (unsigned long)st->writes,
              (unsigned long)st->write_bytes, (unsigned long)st->errors, busy, idle);
      fclose(f);
    }
  }
  return 0;
}
