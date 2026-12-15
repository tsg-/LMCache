// SPDX-License-Identifier: Apache-2.0
#include "zc_rdma.h"

void zc_dev_open(struct zc_dev *d, const char *name, int gid_idx) {
  memset(d, 0, sizeof(*d));
  int n;
  struct ibv_device **list = ibv_get_device_list(&n);
  if (!list) zc_die_errno("ibv_get_device_list");
  for (int i = 0; i < n && !d->ctx; i++)
    if (!strcmp(ibv_get_device_name(list[i]), name)) d->ctx = ibv_open_device(list[i]);
  ibv_free_device_list(list);
  if (!d->ctx) zc_die("RDMA device %s not found", name);
  d->pd = ibv_alloc_pd(d->ctx);
  if (!d->pd) zc_die_errno("ibv_alloc_pd");
  if (ibv_query_port(d->ctx, 1, &d->port)) zc_die_errno("ibv_query_port");
  if (ibv_query_gid(d->ctx, 1, gid_idx, &d->gid)) zc_die_errno("ibv_query_gid");
  d->gid_idx = gid_idx;
}

struct ibv_qp *zc_qp_create(struct zc_dev *d, struct ibv_cq *cq, uint32_t send_wr, uint32_t recv_wr) {
  struct ibv_qp_init_attr a = {
      .send_cq = cq, .recv_cq = cq, .qp_type = IBV_QPT_RC,
      .cap = {.max_send_wr = send_wr, .max_recv_wr = recv_wr, .max_send_sge = 1,
              .max_recv_sge = 1, .max_inline_data = 64}};
  struct ibv_qp *qp = ibv_create_qp(d->pd, &a);
  if (!qp) zc_die("ibv_create_qp(send %u, recv %u): %s", send_wr, recv_wr, strerror(errno));
  if (a.cap.max_inline_data < sizeof(struct zc_get_req))  // control SENDs are inline
    zc_die("QP inline data is %u B, below the %zu B request", a.cap.max_inline_data, sizeof(struct zc_get_req));
  return qp;
}

void zc_qp_connect(struct zc_dev *d, struct ibv_qp *qp, uint32_t local_psn, const struct zc_qp_info *peer,
                   const uint8_t *peer_gid, enum ibv_mtu mtu, int access) {
  struct ibv_qp_attr a = {.qp_state = IBV_QPS_INIT, .pkey_index = 0, .port_num = 1,
                          .qp_access_flags = access};
  if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
    zc_die_errno("modify QP to INIT");
  memset(&a, 0, sizeof(a));
  a.qp_state = IBV_QPS_RTR;
  a.path_mtu = mtu;
  a.dest_qp_num = peer->qpn;
  a.rq_psn = peer->psn;
  a.max_dest_rd_atomic = 1;
  a.min_rnr_timer = 12;
  a.ah_attr.is_global = 1;
  a.ah_attr.port_num = 1;
  memcpy(a.ah_attr.grh.dgid.raw, peer_gid, 16);
  a.ah_attr.grh.sgid_index = (uint8_t)d->gid_idx;
  a.ah_attr.grh.hop_limit = 64;
  if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
                                IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER))
    zc_die_errno("modify QP to RTR");
  memset(&a, 0, sizeof(a));
  a.qp_state = IBV_QPS_RTS;
  a.sq_psn = local_psn;
  a.timeout = 14;
  a.retry_cnt = 7;
  a.rnr_retry = 7;
  a.max_rd_atomic = 1;
  if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
                                IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC))
    zc_die_errno("modify QP to RTS");
}
