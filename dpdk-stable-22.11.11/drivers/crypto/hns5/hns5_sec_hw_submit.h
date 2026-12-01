/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Huawei Technologies Co., Ltd
 *
 * Descriptor submission straight from the buffer, for pools that reserve room
 * for it (drivers/mempool/hns5).
 */

#ifndef HNS5_SEC_HW_SUBMIT_H
#define HNS5_SEC_HW_SUBMIT_H

#include <stdbool.h>
#include <rte_mbuf.h>
#include "hidrv_sec_vf_api.h"

struct hns5_sec_runtime;
struct hns5_session;
struct rte_crypto_op;

/* True when @mbuf comes from a pool served by the hns5_bmu mempool driver. */
bool hns5_sec_buf_is_bmu(const struct rte_mbuf *mbuf);

/*
 * Fill the descriptor that precedes @mbuf and hand it to POE.
 *
 * @alg carries the payload, key and IV addresses already resolved by
 * hns5_sec_build_descriptor(); for this path they all point inside the same
 * buffer as the descriptor.
 */
int hns5_sec_submit_inbuf(struct hns5_sec_runtime *r, struct rte_mbuf *mbuf,
			  sec_alg_s *alg, const struct hns5_session *sess,
			  const struct rte_crypto_op *op, uint32_t data_len,
			  uint32_t zc_entry);

/*
 * Lock-free completion attribution: read the packed owner entry ((qp id + 1) << 16
 * | ring slot) that the enqueue stored in the application mbuf's registered
 * dynfield, given the completion's PPE physical address. Returns 0 when the
 * address is not a translatable BMU buffer. No shared table or lock.
 */
uint32_t hns5_sec_zc_entry_from_pa(uint64_t pa);

#endif /* HNS5_SEC_HW_SUBMIT_H */
