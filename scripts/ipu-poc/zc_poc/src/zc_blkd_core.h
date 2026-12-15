// SPDX-License-Identifier: Apache-2.0
// blkd storage engine: each worker drains its SQ ring into io_uring
// READ_FIXED on raw namespaces and posts results to its CQ ring. Used by the
// zc_blkd process and by the frontend in --mode inproc.
#pragma once
#include <liburing.h>

#include "zc_common.h"

struct zc_blkd {
  struct zc_shm_ctrl* ctrl;
  uint8_t* pool;
  const int* fds;
  struct zc_ring sq, cq;
  struct io_uring uring;
  uint8_t* vbuf;  // separate buffer for VERIFY_CRC reads, outside the pool
  uint32_t depth;
};

// Open the namespaces named in ctrl->cfg once, fill ctrl->ns, and set up one
// io_uring with the pool registered for each of the ctrl->cfg.workers entries
// of ws. base is the start of the memfd mapping. Returns 0, or -1 with
// ctrl->err set; ctrl->ready becomes 1 or 2 either way.
int zc_blkd_open(struct zc_blkd* ws, uint8_t* base);
// Serve one worker until ctrl->stop is set. The caller pins the thread.
void zc_blkd_run(struct zc_blkd* p);
