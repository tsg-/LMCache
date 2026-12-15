// SPDX-License-Identifier: Apache-2.0
#include "zc_blkd_core.h"

#include <fcntl.h>
#include <linux/fs.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static int fail(struct zc_shm_ctrl *c, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(c->err, sizeof(c->err), fmt, ap);
  va_end(ap);
  atomic_store(&c->ready, 2);
  return -1;
}

int zc_blkd_open(struct zc_blkd *ws, uint8_t *base) {
  static int fds[ZC_MAX_NS];
  struct zc_shm_ctrl *ctrl = (struct zc_shm_ctrl *)base;
  struct zc_storage_cfg *cfg = &ctrl->cfg;
  if (ctrl->magic != ZC_MAGIC || ctrl->version != ZC_VERSION) return fail(ctrl, "shared page magic/version mismatch");
  if (cfg->workers < 1 || cfg->workers > ZC_MAX_WORKERS) return fail(ctrl, "bad worker count %u", cfg->workers);
  if (cfg->ns_count < 1 || cfg->ns_count > ZC_MAX_NS) return fail(ctrl, "bad namespace count %u", cfg->ns_count);
  if (cfg->ring_depth < cfg->workers || cfg->ring_depth > ZC_MAX_RING_DEPTH || cfg->cq_depth < cfg->ring_depth ||
      cfg->cq_depth > 2 * ZC_MAX_RING_DEPTH)
    return fail(ctrl, "bad ring depths %u/%u", cfg->ring_depth, cfg->cq_depth);
  for (uint32_t i = 0; i < cfg->ns_count; i++) {
    struct stat pre;
    if (stat(cfg->ns[i], &pre)) return fail(ctrl, "stat %s: %s", cfg->ns[i], strerror(errno));
    // O_EXCL on a block device makes the kernel refuse it while it is mounted or
    // held by md/dm (kernel nvmet does not take it exclusively; the frontend
    // checks nvmet separately).
    int excl = cfg->writable && S_ISBLK(pre.st_mode) ? O_EXCL : 0;
    int fd = open(cfg->ns[i], (cfg->writable ? O_RDWR : O_RDONLY) | O_DIRECT | excl);
    if (fd < 0) return fail(ctrl, "open %s: %s", cfg->ns[i], strerror(errno));
    struct stat st;
    if (fstat(fd, &st)) return fail(ctrl, "fstat %s: %s", cfg->ns[i], strerror(errno));
    uint64_t bytes = (uint64_t)st.st_size;
    int lbs = ZC_ALIGN;
    if (S_ISBLK(st.st_mode) && (ioctl(fd, BLKGETSIZE64, &bytes) || ioctl(fd, BLKSSZGET, &lbs)))
      return fail(ctrl, "ioctl %s: %s", cfg->ns[i], strerror(errno));
    if (cfg->slot_size % (uint64_t)lbs) return fail(ctrl, "%s: slot size not a multiple of %d", cfg->ns[i], lbs);
    fds[i] = fd;
    ctrl->ns[i] = (struct zc_ns_info){.bytes = bytes, .lbs = (uint32_t)lbs};
  }
  uint32_t nbuf = (uint32_t)((cfg->pool_size + ZC_BUF_CHUNK - 1) / ZC_BUF_CHUNK);
  struct iovec iov[64];
  if (nbuf > 64) return fail(ctrl, "pool larger than 64 GiB");
  for (uint32_t i = 0; i < nbuf; i++) {
    uint64_t off = (uint64_t)i * ZC_BUF_CHUNK, left = cfg->pool_size - off;
    iov[i] = (struct iovec){.iov_base = base + ZC_CTRL_BYTES + off,
                            .iov_len = left < ZC_BUF_CHUNK ? left : ZC_BUF_CHUNK};
  }
  for (uint32_t w = 0; w < cfg->workers; w++) {
    struct zc_blkd *p = &ws[w];
    memset(p, 0, sizeof(*p));
    p->ctrl = ctrl;
    p->pool = base + ZC_CTRL_BYTES;
    p->fds = fds;
    p->depth = cfg->ring_depth / cfg->workers;
    if (posix_memalign((void **)&p->vbuf, ZC_ALIGN, cfg->slot_size)) return fail(ctrl, "verify buffer");
    struct io_uring_params prm = {.flags = IORING_SETUP_CQSIZE, .cq_entries = cfg->cq_depth / cfg->workers};
    int rc = io_uring_queue_init_params(p->depth, &p->uring, &prm);
    if (rc) return fail(ctrl, "io_uring_queue_init: %s", strerror(-rc));
    rc = io_uring_register_buffers(&p->uring, iov, nbuf);
    if (rc) return fail(ctrl, "io_uring_register_buffers: %s", strerror(-rc));
    zc_shm_attach_rings(base, w, &p->sq, &p->cq);
  }
  atomic_store(&ctrl->ready, 1);
  return 0;
}

static void complete(struct zc_blkd *p, uint32_t tag, int32_t res, uint16_t flags,
                     const struct zc_sq_ent *verify) {
  struct zc_cq_ent c = {.tag = tag, .res = res};
  if ((flags & ZC_REQ_FLAG_VERIFY_CRC) && verify) {
    ssize_t n = pread(p->fds[verify->ns], p->vbuf, verify->len, (off_t)verify->byte_off);
    c.crc32c = n == (ssize_t)verify->len ? zc_crc32c(p->vbuf, verify->len) : 0;
  }
  // cq_depth >= ring_depth, so this only waits for the frontend to drain;
  // after stop nothing drains, so give up instead of spinning forever.
  while (zc_ring_push(&p->cq, &c))
    if (atomic_load_explicit(&p->ctrl->stop, memory_order_relaxed)) return;
}

void zc_blkd_run(struct zc_blkd *p) {
  uint64_t reads = 0, read_bytes = 0, writes = 0, write_bytes = 0, errors = 0, busy = 0, idle = 0;
  // Each in-flight read keeps its SQ entry so a VERIFY_CRC completion can re-read it.
  struct zc_sq_ent *pending = calloc(p->depth, sizeof(*pending));
  uint32_t *free_ix = malloc(p->depth * sizeof(uint32_t)), nfree = p->depth;
  for (uint32_t i = 0; i < p->depth; i++) free_ix[i] = p->depth - 1 - i;
  uint64_t last = zc_rdtsc();
  while (!atomic_load_explicit(&p->ctrl->stop, memory_order_relaxed)) {
    int work = 0;
    struct zc_sq_ent e;
    // Take a descriptor only when an SQE is free, so none is lost.
    while (nfree && io_uring_sq_space_left(&p->uring) && zc_ring_pop(&p->sq, &e) == 0) {
      struct io_uring_sqe *sqe = io_uring_get_sqe(&p->uring);
      uint32_t ix = free_ix[--nfree];
      pending[ix] = e;
      if (e.flags & ZC_SQ_WRITE)
        io_uring_prep_write_fixed(sqe, p->fds[e.ns], p->pool + e.pool_off, e.len, e.byte_off,
                                  (int)(e.pool_off / ZC_BUF_CHUNK));
      else
        io_uring_prep_read_fixed(sqe, p->fds[e.ns], p->pool + e.pool_off, e.len, e.byte_off,
                                 (int)(e.pool_off / ZC_BUF_CHUNK));
      io_uring_sqe_set_data64(sqe, ix);
    }
    // A partial or interrupted submit leaves SQEs queued for the next loop;
    // any other error is fatal and is reported to the frontend.
    if (io_uring_sq_ready(&p->uring)) {
      int rc = io_uring_submit(&p->uring);
      if (rc > 0) {
        work = 1;
      } else if (rc != -EAGAIN && rc != -EBUSY && rc != -EINTR && rc != 0) {
        snprintf(p->ctrl->err, sizeof(p->ctrl->err), "io_uring_submit: %s", strerror(-rc));
        atomic_store(&p->ctrl->ready, 2);
        atomic_store(&p->ctrl->stop, 1);
        break;
      }
    }
    struct io_uring_cqe *cqe;
    unsigned head, n = 0;
    io_uring_for_each_cqe(&p->uring, head, cqe) {
      uint32_t ix = (uint32_t)io_uring_cqe_get_data64(cqe);
      struct zc_sq_ent *s = &pending[ix];
      if (cqe->res == (int32_t)s->len) {
        if (s->flags & ZC_SQ_WRITE) {
          writes++;
          write_bytes += s->len;
        } else {
          reads++;
          read_bytes += s->len;
        }
      } else {
        errors++;
      }
      complete(p, s->tag, cqe->res, s->flags, s);
      free_ix[nfree++] = ix;
      n++;
    }
    if (n) {
      io_uring_cq_advance(&p->uring, n);
      work = 1;
    }
    uint64_t now = zc_rdtsc();
    *(work ? &busy : &idle) += now - last;
    last = now;
  }
  struct zc_blkd_stats *st = &p->ctrl->stats;
  atomic_fetch_add(&st->reads, reads);
  atomic_fetch_add(&st->read_bytes, read_bytes);
  atomic_fetch_add(&st->writes, writes);
  atomic_fetch_add(&st->write_bytes, write_bytes);
  atomic_fetch_add(&st->errors, errors);
  atomic_fetch_add(&st->busy_tsc, busy);
  atomic_fetch_add(&st->idle_tsc, idle);
  atomic_fetch_add_explicit(&p->ctrl->workers_done, 1, memory_order_release);
  free(pending);
  free(free_ix);
}
