// SPDX-License-Identifier: Apache-2.0
// zc_mkpattern PATH NS_INDEX BYTES: write the zc_poc test pattern to a scratch
// file so a client can check received bytes against zc_pattern_word().
#include <fcntl.h>
#include <unistd.h>

#include "zc_common.h"

int main(int argc, char **argv) {
  if (argc != 4) {
    fprintf(stderr, "usage: zc_mkpattern PATH NS_INDEX BYTES\n");
    return 2;
  }
  uint32_t ns = (uint32_t)atoi(argv[2]);
  uint64_t bytes = zc_parse_size(argv[3]);
  int fd = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) zc_die_errno(argv[1]);
  enum { CH = 1 << 20 };
  static uint64_t buf[CH / 8];
  for (uint64_t off = 0; off < bytes; off += CH) {
    for (uint64_t i = 0; i < CH / 8; i++) buf[i] = zc_pattern_word(ns, off + i * 8);
    uint64_t n = bytes - off < CH ? bytes - off : CH;
    if (write(fd, buf, n) != (ssize_t)n) zc_die_errno("write");
  }
  if (fsync(fd) || close(fd)) zc_die_errno("fsync");
  return 0;
}
