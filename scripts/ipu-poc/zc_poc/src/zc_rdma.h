// SPDX-License-Identifier: Apache-2.0
// Thin verbs helpers shared by zc_frontend and zc_client.
#pragma once
#include <infiniband/verbs.h>

#include "zc_common.h"

struct zc_dev {
  struct ibv_context* ctx;
  struct ibv_pd* pd;
  struct ibv_port_attr port;
  union ibv_gid gid;
  int gid_idx;
};

void zc_dev_open(struct zc_dev* d, const char* name, int gid_idx);
// RC QP on a shared CQ with the given depths and 64 B of inline data.
struct ibv_qp* zc_qp_create(struct zc_dev* d, struct ibv_cq* cq,
                            uint32_t send_wr, uint32_t recv_wr);
// INIT -> RTR -> RTS toward the peer. access is the remote access granted.
void zc_qp_connect(struct zc_dev* d, struct ibv_qp* qp, uint32_t local_psn,
                   const struct zc_qp_info* peer, const uint8_t* peer_gid,
                   enum ibv_mtu mtu, int access);
