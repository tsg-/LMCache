// SPDX-License-Identifier: Apache-2.0
// zc_parse_size accepts the size forms the runners use and rejects bad
// input; zc_perm is a bijection on [0, n) for any n and seed.
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/zc_common.h"

#define CHECK(c)                                                   \
  do {                                                             \
    if (!(c)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
      exit(1);                                                     \
    }                                                              \
  } while (0)

// zc_parse_size exits on bad input, so probe it in a child process.
static int parse_ok(const char *s, uint64_t *out) {
  int fd[2];
  CHECK(pipe(fd) == 0);
  pid_t pid = fork();
  if (pid == 0) {
    close(fd[0]);
    if (!freopen("/dev/null", "w", stderr)) _exit(2);
    uint64_t v = zc_parse_size(s);
    CHECK(write(fd[1], &v, sizeof(v)) == sizeof(v));
    _exit(0);
  }
  close(fd[1]);
  int st;
  ssize_t n = read(fd[0], out, sizeof(*out));
  close(fd[0]);
  waitpid(pid, &st, 0);
  return n == sizeof(*out) && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

int main(void) {
  struct { const char *s; uint64_t v; } good[] = {
      {"4096", 4096}, {"64K", 64 << 10}, {"64k", 64 << 10}, {"64KB", 64 << 10},
      {"64KiB", 64 << 10}, {"1M", 1 << 20}, {"1MiB", 1 << 20}, {"2G", 2ull << 30},
      {"1GiB", 1ull << 30}};
  for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
    uint64_t v = 0;
    CHECK(parse_ok(good[i].s, &v));
    CHECK(v == good[i].v);
  }
  const char *bad[] = {"", "-1", "1X", "K", "64KX", "99999999999G", "1.5M"};
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    uint64_t v;
    CHECK(!parse_ok(bad[i], &v));
  }
  uint64_t ns[] = {1, 2, 3, 7, 1000, 4097, 65536};
  for (size_t t = 0; t < sizeof(ns) / sizeof(ns[0]); t++) {
    uint64_t n = ns[t];
    uint8_t *seen = calloc(n, 1);
    for (uint64_t i = 0; i < n; i++) {
      uint64_t k = zc_perm(i, n, 12345);
      CHECK(k < n);
      CHECK(!seen[k]);
      seen[k] = 1;
    }
    free(seen);
  }
  CHECK(zc_perm(5, 1000, 1) != zc_perm(5, 1000, 2));  // the seed changes the order
  printf("common_test: ok\n");
  return 0;
}
