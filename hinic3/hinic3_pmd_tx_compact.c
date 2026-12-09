/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2025-2026 Huawei Technologies Co., Ltd
 */

#include <rte_ether.h>
#include <rte_mbuf.h>
#include <rte_io.h>
#include <rte_net.h>
#include <rte_vxlan.h>

#include "base/hinic3_compat.h"
#include "base/hinic3_pmd_mgmt.h"
#include "base/hinic3_pmd_nic_cfg.h"
#include "base/hinic3_pmd_hwdev.h"
#include "hinic3_pmd_nic_io.h"
#include "hinic3_pmd_ethdev.h"
#include "hinic3_pmd_tx.h"

/**
 * Get send queue free wqebb cnt
 *
 * @param[in] sq
 *   Send queue
 * @return
 *   Number of free wqebb
 */
static inline u16 hinic3_get_sq_free_wqebbs(struct hinic3_txq *sq)
{
	return ((sq->q_depth -
		(((sq->prod_idx - sq->cons_idx) + sq->q_depth) & sq->q_mask)) -
		1);
}

/**
 * Update send queue local ci
 *
 * @param[in] sq
 *   Send queue
 * @param[in] wqe_cnt
 *   Number of wqebb
 */
static inline void hinic3_update_sq_local_ci(struct hinic3_txq *sq, u16 wqe_cnt)
{
	sq->cons_idx += wqe_cnt;
}

/**
 * Get send queue local ci
 *
 * @param[in] sq
 *   Send queue
 * @return
 *   Local ci
 */
static inline u16 hinic3_get_sq_local_ci(struct hinic3_txq *sq)
{
	return MASKED_QUEUE_IDX(sq, sq->cons_idx);
}

/**
 * Get send queue hardware ci
 *
 * @param[in] sq
 *   Send queue
 * @return
 *   Hardware ci
 */
static inline u16 hinic3_get_sq_hw_ci(struct hinic3_txq *sq)
{
	return MASKED_QUEUE_IDX(sq, hinic3_hw_cpu16(*(sq->ci_vaddr_base)));
}

static void *hinic3_sq_get_wqebbs(struct hinic3_txq *sq, u16 num_wqebbs, u16 *prod_idx)
{
	*prod_idx = MASKED_QUEUE_IDX(sq, sq->prod_idx);
	sq->prod_idx += num_wqebbs;

	return NIC_WQE_ADDR(sq, *prod_idx); /*lint !e701 !e647*/
}

static inline u16 hinic3_get_and_update_sq_owner(struct hinic3_txq *sq, u16 curr_pi, u16 wqebb_cnt)
{
	u16 owner = sq->owner;

	if (unlikely(curr_pi + wqebb_cnt >= sq->q_depth))
		sq->owner = !sq->owner;

	return owner;
}

/**
 * Put send queue wqe
 *
 * @param[in] sq
 *   Send queue
 * @param[in] wqe_info
 *   Wqe info
 */
static inline void hinic3_put_sq_wqe(struct hinic3_txq *sq,
				     struct hinic3_wqe_info *wqe_info)
{
	if (wqe_info->owner != sq->owner)
		sq->owner = wqe_info->owner;

	sq->prod_idx -= wqe_info->wqebb_cnt;
}

static void hinic3_set_wqe_combo_compact_task(struct hinic3_txq *sq,
					     struct hinic3_sq_wqe_combo *wqe_combo,
					     struct hinic3_wqe_info *wqe_info)
{
	u16 tmp_pi;

	wqe_combo->hdr = hinic3_sq_get_wqebbs(sq, 1, &wqe_info->pi);

	if (wqe_info->wqebb_cnt == 1) {
		/* compact wqe */
		wqe_combo->wqe_type = SQ_WQE_COMPACT_TYPE;
		wqe_combo->task_type = SQ_WQE_TASKSECT_4BYTES;
		wqe_combo->task = (struct hinic3_sq_task *)&wqe_combo->hdr->queue_info;
		wqe_info->owner = hinic3_get_and_update_sq_owner(sq, wqe_info->pi, 1);
		return;
	}

	/* extend normal wqe */
	wqe_combo->wqe_type = SQ_WQE_EXTENDED_TYPE;
	wqe_combo->task_type = SQ_WQE_TASKSECT_16BYTES;
	wqe_combo->task = hinic3_sq_get_wqebbs(sq, 1, &tmp_pi);
	if (wqe_info->sge_cnt > 1)
		wqe_combo->bds_head = hinic3_sq_get_wqebbs(sq, wqe_info->sge_cnt - 1, &tmp_pi);

	wqe_info->owner = hinic3_get_and_update_sq_owner(sq, wqe_info->pi, wqe_info->wqebb_cnt);
}

static inline void hinic3_free_cpy_mbuf(struct hinic3_nic_dev *nic_dev __rte_unused, struct rte_mbuf *cpy_skb)
{
	rte_pktmbuf_free(cpy_skb);
}

static int hinic3_xmit_mbuf_cleanup(struct hinic3_txq *txq, u32 free_cnt)
{
	struct hinic3_tx_info *tx_info = NULL;
	struct rte_mbuf *mbuf = NULL;
	struct rte_mbuf *mbuf_temp = NULL;
	struct rte_mbuf *mbuf_free[HINIC3_MAX_TX_FREE_BULK];
	struct rte_mempool *pool = NULL;
	int nb_free = 0;
	int wqebb_cnt = 0;
	u16 hw_ci, sw_ci, sq_mask;
	u32 i;

	hw_ci = hinic3_get_sq_hw_ci(txq);
	sw_ci = hinic3_get_sq_local_ci(txq);
	sq_mask = txq->q_mask;

	for (i = 0; i < free_cnt; ++i) {
		rte_prefetch0(txq->tx_info[(sw_ci + HINIC3_TX_CLEANUP_PREFETCH) &
					   sq_mask].mbuf);
		tx_info = &txq->tx_info[sw_ci];
		if (hw_ci == sw_ci ||
		    (((hw_ci - sw_ci) & sq_mask) < tx_info->wqebb_cnt))
			break;

		if (unlikely(tx_info->cpy_mbuf != NULL)) {
			hinic3_free_cpy_mbuf(txq->nic_dev, tx_info->cpy_mbuf);
			tx_info->cpy_mbuf = NULL;
		}
		sw_ci = (sw_ci + tx_info->wqebb_cnt) & sq_mask;

		wqebb_cnt += tx_info->wqebb_cnt;
		mbuf = tx_info->mbuf;

		if (likely(mbuf->nb_segs == 1)) {
			mbuf_temp = rte_pktmbuf_prefree_seg(mbuf);
			tx_info->mbuf = NULL;

			if (unlikely(mbuf_temp == NULL))
				continue;

			if (nb_free == 0)
				pool = mbuf_temp->pool;

			mbuf_free[nb_free++] = mbuf_temp;
			if (unlikely(mbuf_temp->pool != pool ||
			    nb_free >= HINIC3_MAX_TX_FREE_BULK)) {
				rte_mempool_put_bulk(pool, (void **)mbuf_free,
						     (nb_free - 1));
				nb_free = 0;
				pool = mbuf_temp->pool;
				mbuf_free[nb_free++] = mbuf_temp;
			}
		} else {
			rte_pktmbuf_free(mbuf);
			tx_info->mbuf = NULL;
		}
	}

	if (nb_free > 0)
		rte_mempool_put_bulk(pool, (void **)mbuf_free, nb_free);

	hinic3_update_sq_local_ci(txq, wqebb_cnt);

	return i;
}

static inline bool
hinic3_is_ipinip(struct rte_mbuf *mbuf)
{
	uint64_t ol_flags;
	uint32_t pkt_type;

	ol_flags = mbuf->ol_flags & HINIC3_PKT_TX_TUNNEL_MASK;
	pkt_type = mbuf->packet_type & RTE_PTYPE_TUNNEL_MASK;

	if (ol_flags == HINIC3_PKT_TX_TUNNEL_IPIP || pkt_type == RTE_PTYPE_TUNNEL_IP)
		return true;

	return false;
}

static int
hinic3_get_inner_l3_offset(struct rte_mbuf *mbuf, u16 *inner_l3_offset,
			   u8 nic_type __rte_unused)
{
	uint64_t ol_flags = mbuf->ol_flags;

	/* Tunnel flag should be deleted in outer gre checksum */
	if ((ol_flags & HINIC3_PKT_TX_TUNNEL_MASK) == HINIC3_PKT_TX_TUNNEL_GRE) {
		ol_flags &= ~ HINIC3_PKT_TX_TUNNEL_MASK;
	}

	/* Vxlan and Geneve offload */
	if ((ol_flags & HINIC3_PKT_TX_TUNNEL_MASK) &&
	   !(ol_flags & (HINIC3_PKT_TX_TUNNEL_VXLAN | HINIC3_PKT_TX_TUNNEL_GENEVE | HINIC3_PKT_TX_TUNNEL_VXLAN_GPE)))
		return -EINVAL;
#ifdef RTE_LIBRTE_ETHDEV_DEBUG
	if (rte_validate_tx_offload(mbuf) != 0)
		return -EINVAL;
#endif
	if ((ol_flags & HINIC3_PKT_TX_TUNNEL_MASK)) {
		/*
		 * For IPv6-in-IPv6 packets, ol_flags cannot be used to determine
		 * whether the delivered port offload value contains UDP and IP
		 * hardware offload flags, so it is impossible to determine how
		 * l2_len is populated. Here, the property that l2_len is 0 for
		 * IP-in-IP is used to distinguish population modes. If
		 * mbuf->l2_len == 0, the upper layer has enabled UDP and IP
		 * hardware offload flags; the inner L3 offset is then
		 * outer_l2_len + outer_l3_len.
		 */
		if (hinic3_is_ipinip(mbuf)) {
			if (mbuf->l2_len == 0)
				*inner_l3_offset = mbuf->outer_l2_len + mbuf->outer_l3_len;
			else
				*inner_l3_offset = mbuf->l2_len;
		} else if ((ol_flags & HINIC3_PKT_TX_OUTER_IP_CKSUM) ||
			  (ol_flags & HINIC3_PKT_TX_OUTER_UDP_CKSUM) ||
			  (ol_flags & HINIC3_PKT_TX_TCP_SEG)) {
			/*
			 * For this senmatic, l2_len of mbuf means
			 * len(out_udp + vxlan/geneve + in_eth)
			 */
			*inner_l3_offset = mbuf->l2_len + mbuf->outer_l2_len +
					   mbuf->outer_l3_len;
		} else {
			/*
			 * For this senmatic, l2_len of mbuf means
			 * len(out_eth + out_ip + out_udp + vxlan + in_eth)
			 */
			*inner_l3_offset = mbuf->l2_len;
		}
	} else {
		/* For non-tunnel type pkts */
		*inner_l3_offset = mbuf->l2_len;
	}

	return 0;
}

static void hinic3_tx_set_compact_task_offload(struct hinic3_wqe_info *wqe_info,
					       struct hinic3_sq_wqe_combo *wqe_combo)
{
	struct hinic3_sq_task *task = wqe_combo->task;
	struct hinic3_offload_info *offload_info = &wqe_info->offload_info;

	task->pkt_info0 = 0;
	wqe_combo->task->pkt_info0 =
			SQ_TASK_INFO_SET(offload_info->out_l3_en, OUT_L3_EN) |
			SQ_TASK_INFO_SET(offload_info->out_l4_en, OUT_L4_EN) |
			SQ_TASK_INFO_SET(offload_info->inner_l3_en, INNER_L3_EN) |
			SQ_TASK_INFO_SET(offload_info->inner_l4_en, INNER_L4_EN) |
			SQ_TASK_INFO_SET(offload_info->vlan_valid, VLAN_VALID) |
			SQ_TASK_INFO_SET(offload_info->vlan_sel, VLAN_SEL) |
			SQ_TASK_INFO_SET(offload_info->vlan_tag, VLAN_TAG);

	task->pkt_info0 = hinic3_hw_be32(task->pkt_info0);
}

static int hinic3_set_tx_offload_compact_task(struct rte_mbuf *mbuf,
					     struct hinic3_sq_wqe_combo *wqe_combo,
					     struct hinic3_wqe_info *wqe_info)
{
	uint64_t ol_flags = mbuf->ol_flags;
	struct hinic3_offload_info *offload_info = &wqe_info->offload_info;

	/* Vlan offload. */
	if (unlikely(ol_flags & HINIC3_PKT_TX_VLAN_PKT)) {
		offload_info->vlan_valid = 1;
		offload_info->vlan_tag = mbuf->vlan_tci;
		offload_info->vlan_sel = HINIC3_TX_TPID0;
	}

	if (!(ol_flags & HINIC3_TX_CKSUM_OFFLOAD_MASK))
		goto set_tx_wqe_offload;

	/* Tso offload. */
	if (ol_flags & HINIC3_PKT_TX_TCP_SEG) {
		wqe_info->queue_info.payload_offset = wqe_info->payload_offset >> 1;
		if ((wqe_info->payload_offset >> 1) > MAX_PAYLOAD_OFFSET)
			return -EINVAL;

		offload_info->inner_l3_en = 1;
		offload_info->inner_l4_en = 1;
		wqe_info->queue_info.tso = 1;
		wqe_info->queue_info.mss = mbuf->tso_segsz;
	} else {
		if (ol_flags & HINIC3_PKT_TX_IP_CKSUM)
			offload_info->inner_l3_en = 1;

		switch (ol_flags & HINIC3_PKT_TX_L4_MASK) {
		case HINIC3_PKT_TX_TCP_CKSUM:
		case HINIC3_PKT_TX_UDP_CKSUM:
		case HINIC3_PKT_TX_SCTP_CKSUM:
			offload_info->inner_l4_en = 1;
			break;
		case HINIC3_PKT_TX_L4_NO_CKSUM:
			break;
		default:
			PMD_DRV_LOG(INFO, "not support pkt type");
			return -EINVAL;
		}
	}

	switch (ol_flags & HINIC3_PKT_TX_TUNNEL_MASK) {
	case HINIC3_PKT_TX_TUNNEL_VXLAN:
	case HINIC3_PKT_TX_TUNNEL_VXLAN_GPE:
	case HINIC3_PKT_TX_TUNNEL_GENEVE:
		offload_info->encapsulation = 1;
		wqe_info->queue_info.udp_dp_en = 1;
		break;
	case HINIC3_PKT_TX_TUNNEL_IPIP:
		offload_info->encapsulation = 1;
		break;
	case 0:
		break;
	default:
		PMD_DRV_LOG(INFO, "not support tunnel pkt type");
		return -EINVAL;
	}

	if (ol_flags & HINIC3_PKT_TX_OUTER_IP_CKSUM)
		offload_info->out_l3_en = 1;

	if (ol_flags & HINIC3_PKT_TX_OUTER_UDP_CKSUM)
		offload_info->out_l4_en = 1;

set_tx_wqe_offload:
	hinic3_tx_set_compact_task_offload(wqe_info, wqe_combo);
	return 0;
}

static bool hinic3_is_tso_sge_valid(struct rte_mbuf *mbuf,
				    struct hinic3_wqe_info *wqe_info)
{
	u32 payload_len, frag_num, adjust_mss, limit_len;
	u32 i = 0, window_len = 0, no_copy_total_len = 0;
	u8 copy_mbuf_num;
	struct rte_mbuf *mbuf_pkt;
	if (unlikely(mbuf->data_len < wqe_info->payload_offset &&
		     mbuf->nb_segs > HINIC3_NONTSO_PKT_MAX_SGE)) {
		PMD_DRV_LOG(WARNING, "illegal pkt, payload offset (%u) > data len (%u).\n", 
 	 		    wqe_info->payload_offset, mbuf->data_len);
		return false;
	}
	/* 计算报文负载分片数，超过 10bit 的硬件限制就进行丢包处理 */
	payload_len = mbuf->pkt_len - wqe_info->payload_offset;
	if (unlikely(mbuf->tso_segsz == 0)) {
		PMD_DRV_LOG(ERR, "TSO segment size is zero");
		return false;
	}
	if (unlikely(mbuf->tso_segsz > SQ_CTRL_QUEUE_INFO_MSS_MASK)) {
		PMD_DRV_LOG(ERR, "TSO segment size over MSS field limit, tso_segsz: 0x%x",
			    mbuf->tso_segsz);
		return false;
	}
	frag_num = (payload_len + mbuf->tso_segsz - 1) / mbuf->tso_segsz;
	if (frag_num > MAX_TSO_NUM_FRAG) {
		PMD_DRV_LOG(WARNING, "tso frag num over hw limit, frag_num: 0x%x", frag_num);
		return false;
	}

	/* TSO SGE <= HINIC3_NONTSO_PKT_MAX_SGE: no processing */
	if (likely(mbuf->nb_segs <= HINIC3_NONTSO_PKT_MAX_SGE))
		return true;

	adjust_mss = mbuf->tso_segsz >= TX_MSS_MIN ? mbuf->tso_segsz : TX_MSS_MIN;

	/* TSO SGE > HINIC3_TSO_PKT_MAX_SGE: skip MSS check, directly trigger copy */
	if (unlikely(mbuf->nb_segs > HINIC3_TSO_PKT_MAX_SGE)) {
		goto copy;
	}

	/* Check sum of 38 SGEs < MSS (First segment < header + MSS) */
	limit_len = adjust_mss + wqe_info->payload_offset;
	mbuf_pkt = mbuf;
	while (mbuf_pkt) {
		window_len += mbuf_pkt->data_len;
		i++;
		mbuf_pkt = mbuf_pkt->next;

		if (i > HINIC3_NONTSO_PKT_MAX_SGE) {
			goto copy;
		}

		if (window_len >= limit_len) {
			if (limit_len == adjust_mss + wqe_info->payload_offset) {
				window_len -= limit_len;
				limit_len = adjust_mss;
			}
			window_len %= adjust_mss;
			i = (window_len == 0) ? 0 : 1;
		}
	}
	return true;

copy:
	mbuf_pkt = mbuf;
	for (i = 0; i < HINIC3_NON_COPY_SGE_NUM; i++) {
		no_copy_total_len += mbuf_pkt->data_len;
		mbuf_pkt = mbuf_pkt->next;
	}

	if (unlikely(mbuf->pkt_len - no_copy_total_len > HINIC3_TSO_MBUF_NUM_MAX * HINIC3_COPY_MBUF_SIZE)) {
		PMD_DRV_LOG(WARNING, "tso pkt copy len over hw limit, pkt_len: 0x%x",
			    mbuf->pkt_len);
		return false;
	}

	copy_mbuf_num = (mbuf->pkt_len - no_copy_total_len + HINIC3_COPY_MBUF_SIZE - 1) / HINIC3_COPY_MBUF_SIZE;

	/* Total SGE = 28 normal SGEs + copy mbufs */
	wqe_info->sge_cnt = HINIC3_NON_COPY_SGE_NUM + copy_mbuf_num;
	wqe_info->cpy_mbuf_cnt = copy_mbuf_num;

	return true;
}

static int
hinic3_non_tso_pkt_pre_process(struct rte_mbuf *mbuf,
			       struct hinic3_wqe_info *wqe_info,
			       u32 non_tso_max_pkt_len)
{
	u16 i, copy_mbuf_num, total_len = 0;
	struct rte_mbuf *mbuf_pkt = mbuf;
	/* Non-tso packet length must less than HINIC3_MAX_JUMBO_FRAME_SIZE */
	if (unlikely(mbuf->pkt_len > non_tso_max_pkt_len))
		return -EINVAL;

	if (likely(HINIC3_NONTSO_SEG_NUM_VALID(mbuf->nb_segs)))
		/* valid non-tso mbuf */
		return 0;

	for (i = 0; i < HINIC3_NON_COPY_SGE_NUM; i++) {
		total_len += mbuf_pkt->data_len;
		mbuf_pkt = mbuf_pkt->next;
	}

	/* Calculate required mbuf number */
	copy_mbuf_num = (mbuf->pkt_len - total_len + HINIC3_COPY_MBUF_SIZE - 1) / HINIC3_COPY_MBUF_SIZE;
	if (copy_mbuf_num > HINIC3_NONTSO_MBUF_NUM_MAX)
		return -EINVAL;

	/* Total SGE = 28 normal SGEs + copy mbufs */
	wqe_info->sge_cnt = HINIC3_NON_COPY_SGE_NUM + copy_mbuf_num;
	wqe_info->cpy_mbuf_cnt = copy_mbuf_num;

	return 0;
}

static int
hinic3_get_tx_offload_compact_task(struct rte_mbuf *mbuf,
				  struct hinic3_wqe_info *wqe_info,
				  u32 non_tso_max_pkt_len,
				  u8 nic_type)
{
	uint64_t ol_flags = mbuf->ol_flags;
	uint16_t inner_l3_offset = 0;
	int err;

	wqe_info->sge_cnt = mbuf->nb_segs;
	wqe_info->cpy_mbuf_cnt = 0;
	/* Check if the packet set available offload flags. */
	if (!(ol_flags & HINIC3_TX_OFFLOAD_MASK)) {
		wqe_info->offload = 0;
		return hinic3_non_tso_pkt_pre_process(mbuf, wqe_info, non_tso_max_pkt_len);
	}

	wqe_info->offload = 1;
	err = hinic3_get_inner_l3_offset(mbuf, &inner_l3_offset, nic_type);
	if (err)
		return err;

	/* Non-tso mbuf only check sge num. */
	if (likely(!(mbuf->ol_flags & HINIC3_PKT_TX_TCP_SEG)))
		return hinic3_non_tso_pkt_pre_process(mbuf, wqe_info, non_tso_max_pkt_len);

	/* Tso mbuf. */
	wqe_info->payload_offset =
		inner_l3_offset + mbuf->l3_len + mbuf->l4_len;

	/* Check whether can cover all tso mbuf segs or not. */
	if (unlikely(!hinic3_is_tso_sge_valid(mbuf, wqe_info)))
		return -EINVAL;

	return 0;
}

static inline void hinic3_set_buf_desc(struct hinic3_sq_bufdesc *buf_descs,
				       rte_iova_t addr, u32 len)
{
	buf_descs->hi_addr = hinic3_hw_be32(upper_32_bits(addr));
	buf_descs->lo_addr = hinic3_hw_be32(lower_32_bits(addr));
	buf_descs->len  = hinic3_hw_be32(len);
	buf_descs->rsvd = 0;
}

static inline struct rte_mbuf *hinic3_alloc_cpy_mbuf(struct hinic3_nic_dev *nic_dev)
{
	return rte_pktmbuf_alloc(nic_dev->cpy_mpool);
}

/* Optimization: Copy SGE data to multiple 4KB mbufs */
static void *hinic3_copy_tx_mbuf_multi(struct hinic3_nic_dev *nic_dev,
				  struct rte_mbuf *mbuf, struct hinic3_wqe_info *wqe_info)
{
	u8 i;
	u8 *src;
	u32 remaining_len, dst_mbuf_space, copy_size, copy_offset = 0;
	struct rte_mbuf *prev_mbuf = NULL;
	struct rte_mbuf *head_mbuf = NULL;
	struct rte_mbuf *cur_mbuf;

	if (unlikely(!nic_dev->cpy_mpool))
		return NULL;

	/* Allocate all copy mbufs and build linked list */
	for (i = 0; i < wqe_info->cpy_mbuf_cnt; i++) {
		cur_mbuf = hinic3_alloc_cpy_mbuf(nic_dev);
		if (unlikely(!cur_mbuf))
			goto err_free;

		cur_mbuf->data_off = 0;
		cur_mbuf->data_len = 0;
		cur_mbuf->pkt_len = mbuf->pkt_len;
		cur_mbuf->next = NULL;

		if (prev_mbuf == NULL) {
			head_mbuf = cur_mbuf;
		} else {
			prev_mbuf->next = cur_mbuf;
		}
		prev_mbuf = cur_mbuf;
	}

	/* Copy data to mbufs - mbuf already points to first SGE to copy */
	cur_mbuf = head_mbuf;
	while (mbuf != NULL) {
		src = (u8 *)mbuf->buf_addr + mbuf->data_off;
		remaining_len = mbuf->data_len;
		while (remaining_len > 0 && cur_mbuf != NULL) {
			dst_mbuf_space = HINIC3_COPY_MBUF_SIZE - copy_offset;
			copy_size = RTE_MIN(remaining_len, dst_mbuf_space);

			rte_memcpy((u8 *)cur_mbuf->buf_addr + copy_offset,
				   src, copy_size);

			src += copy_size;
			cur_mbuf->data_len += copy_size;
			copy_offset += copy_size;
			remaining_len -= copy_size;

			if (copy_offset >= HINIC3_COPY_MBUF_SIZE) {
				copy_offset = 0;
				cur_mbuf = cur_mbuf->next;
			}
		}
		mbuf = mbuf->next;
	}

	return head_mbuf;

err_free:
	/* Free all allocated mbufs on error */
	hinic3_free_cpy_mbuf(nic_dev, head_mbuf);
	return NULL;
}

static int hinic3_mbuf_dma_map_sge(struct hinic3_txq *txq,
				   struct rte_mbuf *mbuf,
				   struct hinic3_sq_wqe_combo *wqe_combo,
				   struct hinic3_wqe_info *wqe_info)
{
	struct hinic3_sq_wqe_desc *wqe_desc = wqe_combo->hdr;
	struct hinic3_sq_bufdesc *buf_desc = wqe_combo->bds_head;
	uint16_t nb_segs = wqe_info->sge_cnt - wqe_info->cpy_mbuf_cnt;
	rte_iova_t dma_addr;
	u32 i;
	u8 mbuf_idx;

	for (i = 0; i < nb_segs; i++) {
		if (unlikely(mbuf == NULL)) {
			txq->txq_stats.mbuf_null++;
			return -EINVAL;
		}

		if (unlikely(mbuf->data_len == 0)) {
			txq->txq_stats.sge_len0++;
			return -EINVAL;
		}

		dma_addr = rte_mbuf_data_iova(mbuf);
		if (i == 0) {
			if ((wqe_combo->wqe_type == SQ_WQE_COMPACT_TYPE) &&
			    (mbuf->data_len > COMPACT_WQE_MAX_CTRL_LEN)) {
				txq->txq_stats.sge_len_too_large++;
				return -EINVAL;
			}

			wqe_desc->hi_addr =
				hinic3_hw_be32(upper_32_bits(dma_addr));
			wqe_desc->lo_addr =
				hinic3_hw_be32(lower_32_bits(dma_addr));
			wqe_desc->ctrl_len = mbuf->data_len;
		} else {
			/*
			 * Parts of wqe is in sq bottom while parts
			 * of wqe is in sq head
			 */
			if (unlikely((u64)buf_desc == txq->sq_bot_sge_addr))
				buf_desc = (struct hinic3_sq_bufdesc *)
					   (void *)txq->sq_head_addr;

			hinic3_set_buf_desc(buf_desc, dma_addr, mbuf->data_len);
			buf_desc++;
		}

		mbuf = mbuf->next;
	}

	if (unlikely(wqe_info->cpy_mbuf_cnt != 0)) {
		/* copy invalid mbuf segs to a valid buffer, lost performance */
		txq->txq_stats.cpy_pkts += 1;
		mbuf = hinic3_copy_tx_mbuf_multi(txq->nic_dev, mbuf, wqe_info);
		if (unlikely(!mbuf))
			return -EINVAL;

		txq->tx_info[wqe_info->pi].cpy_mbuf = mbuf;

		/* Set DMA descriptors for all copy mbufs */
		for (mbuf_idx = 0; mbuf_idx < wqe_info->cpy_mbuf_cnt; mbuf_idx++) {
			dma_addr = rte_mbuf_data_iova(mbuf);
			if (unlikely(mbuf->data_len == 0)) {
				txq->txq_stats.sge_len0++;
				hinic3_free_cpy_mbuf(txq->nic_dev, txq->tx_info[wqe_info->pi].cpy_mbuf);
				txq->tx_info[wqe_info->pi].cpy_mbuf = NULL;
				return -EINVAL;
			}

			if (unlikely((u64)buf_desc == txq->sq_bot_sge_addr))
				buf_desc = (struct hinic3_sq_bufdesc *)txq->sq_head_addr;

			hinic3_set_buf_desc(buf_desc, dma_addr, mbuf->data_len);
			buf_desc++;
			mbuf = mbuf->next;
		}
	}

	return 0;
}

static int hinic3_mbuf_dma_map_single(struct hinic3_txq *txq,
					struct rte_mbuf *mbuf,
					struct hinic3_sq_wqe_combo *wqe_combo)
{
	struct hinic3_sq_wqe_desc *wqe_desc = wqe_combo->hdr;
	rte_iova_t dma_addr;

	if (unlikely(mbuf == NULL)) {
		txq->txq_stats.mbuf_null++;
		return -EINVAL;
	}

	if (unlikely(mbuf->data_len == 0)) {
		txq->txq_stats.sge_len0++;
		return -EINVAL;
	}

	dma_addr = rte_mbuf_data_iova(mbuf);
	wqe_desc->hi_addr = hinic3_hw_be32(upper_32_bits(dma_addr));
	wqe_desc->lo_addr = hinic3_hw_be32(lower_32_bits(dma_addr));
	wqe_desc->ctrl_len = mbuf->data_len;
	wqe_desc->queue_info = 0;

	return 0;
}

static void hinic3_prepare_sq_ctrl_compact_task(struct hinic3_sq_wqe_combo *wqe_combo,
					       struct hinic3_wqe_info *wqe_info)
{
	struct hinic3_queue_info *queue_info = &wqe_info->queue_info;
	struct hinic3_sq_wqe_desc *wqe_desc = wqe_combo->hdr;
	u32 *qsf = &wqe_desc->queue_info;

	wqe_desc->ctrl_len |= SQ_CTRL_SET(SQ_NORMAL_WQE, DIRECT) |
			      SQ_CTRL_SET(wqe_combo->wqe_type, EXTENDED) |
			      SQ_CTRL_SET(wqe_info->owner, OWNER);

	if (wqe_combo->wqe_type == SQ_WQE_EXTENDED_TYPE) {
		wqe_desc->ctrl_len |= SQ_CTRL_SET(wqe_info->sge_cnt, BUFDESC_NUM) |
				      SQ_CTRL_SET(wqe_combo->task_type, TASKSECT_LEN) |
				      SQ_CTRL_SET(SQ_WQE_SGL, DATA_FORMAT);

		*qsf = SQ_CTRL_QUEUE_INFO_SET(1, UC) |
		       SQ_CTRL_QUEUE_INFO_SET(queue_info->sctp, SCTP) |
		       SQ_CTRL_QUEUE_INFO_SET(queue_info->udp_dp_en, TCPUDP_CS) |
		       SQ_CTRL_QUEUE_INFO_SET(queue_info->tso, TSO) |
		       SQ_CTRL_QUEUE_INFO_SET(queue_info->ufo, UFO) |
		       SQ_CTRL_QUEUE_INFO_SET(queue_info->payload_offset, PLDOFF) |
		       SQ_CTRL_QUEUE_INFO_SET(queue_info->pkt_type, PKT_TYPE) |
		       SQ_CTRL_QUEUE_INFO_SET(queue_info->mss, MSS);

		if (!SQ_CTRL_QUEUE_INFO_GET(*qsf, MSS)) {
			*qsf |= SQ_CTRL_QUEUE_INFO_SET(TX_MSS_DEFAULT, MSS);
		} else if (SQ_CTRL_QUEUE_INFO_GET(*qsf, MSS) < TX_MSS_MIN) {
			/* MSS should not less than 80. */
			*qsf = SQ_CTRL_QUEUE_INFO_CLEAR(*qsf, MSS);
			*qsf |= SQ_CTRL_QUEUE_INFO_SET(TX_MSS_MIN, MSS);
		}
		*qsf = hinic3_hw_be32(*qsf);
	} else {
		wqe_desc->ctrl_len |= SQ_CTRL_COMPACT_QUEUE_INFO_SET(queue_info->sctp, SCTP) |
			    	      SQ_CTRL_COMPACT_QUEUE_INFO_SET(queue_info->udp_dp_en, UDP_DP_EN) |
			    	      SQ_CTRL_COMPACT_QUEUE_INFO_SET(queue_info->ufo, UFO) |
			    	      SQ_CTRL_COMPACT_QUEUE_INFO_SET(queue_info->pkt_type, PKT_TYPE);
	}

	wqe_desc->ctrl_len = hinic3_hw_be32(wqe_desc->ctrl_len);
}

u16 hinic3_xmit_pkts_compact_task(void *tx_queue, struct rte_mbuf **tx_pkts, u16 nb_pkts)
{
	struct hinic3_txq *txq = tx_queue;
	struct hinic3_nic_dev *nic_dev = txq->nic_dev;
	struct hinic3_tx_info *tx_info = NULL;
	struct rte_mbuf *mbuf_pkt = NULL;
	struct hinic3_sq_wqe_combo wqe_combo = {0};
	struct hinic3_wqe_info wqe_info = {0};
	u32 offload_err, free_cnt;
	u64 total_segments = 0;
	u64 header_len = 0;
	u64 payload_len = 0;
	u64 tx_bytes = 0;
	u16 free_wqebb_cnt, nb_tx;
	u64 tx_free_loop = 0;
	int err;

#ifdef HINIC3_XSTAT_PROF_TX
	uint64_t t1, t2;
	t1 = rte_get_tsc_cycles();
#endif

	if (unlikely(!HINIC3_TXQ_IS_STARTED(txq)))
		return 0;

	free_cnt = txq->tx_free_thresh;
	/* Reclaim tx mbuf before xmit new packets */
	if (hinic3_get_sq_free_wqebbs(txq) < txq->tx_free_thresh)
		hinic3_xmit_mbuf_cleanup(txq, free_cnt);

	/* Tx loop routine */
	for (nb_tx = 0; nb_tx < nb_pkts; nb_tx++) {
		mbuf_pkt = *tx_pkts++;
		if (unlikely(hinic3_prepare_tx_mbuf(txq, mbuf_pkt))) {
			txq->txq_stats.off_errs++;
			break;
		}
		if (unlikely(hinic3_get_tx_offload_compact_task(mbuf_pkt,
							       &wqe_info,
							       txq->non_tso_max_pkt_len,
							       txq->nic_type))) {
			txq->txq_stats.off_errs++;
			break;
		}

		wqe_info.wqebb_cnt = wqe_info.sge_cnt;
		if (likely(wqe_info.offload || wqe_info.wqebb_cnt > 1)) {
			if (txq->tx_wqe_compact_task) {
				/**
				 * One more wqebb is needed for compact task under two situations:
				 * 1. TSO: MSS field is needed, no available space for
				 *    compact task in compact wqe.
				 * 2. SGE number > 1: wqe is handlerd as extented wqe by nic.
				 */
				if (mbuf_pkt->ol_flags & HINIC3_PKT_TX_TCP_SEG || wqe_info.wqebb_cnt > 1)
					wqe_info.wqebb_cnt++;
			} else
				/* Use extended sq wqe with normal TS */
				wqe_info.wqebb_cnt++;
		}

		free_wqebb_cnt = hinic3_get_sq_free_wqebbs(txq);
		while (wqe_info.wqebb_cnt > free_wqebb_cnt) {
			/* Reclaim again */
			hinic3_xmit_mbuf_cleanup(txq, free_cnt);
			free_wqebb_cnt = hinic3_get_sq_free_wqebbs(txq);
			if ((tx_free_loop++) > nic_dev->config.tx_free_loop) {
				txq->txq_stats.tx_busy += (nb_pkts - nb_tx);
				goto end;
			}
		}

		/* Task or bd section maybe warpped for one wqe */
		hinic3_set_wqe_combo_compact_task(txq, &wqe_combo, &wqe_info);

		/* Fill tx packet offload into qsf and task field. */
		offload_err = hinic3_set_tx_offload_compact_task(mbuf_pkt, &wqe_combo, &wqe_info);
		if (unlikely(offload_err)) {
			hinic3_put_sq_wqe(txq, &wqe_info);
			txq->txq_stats.off_errs++;
			break;
		}

		/* Fill sq_wqe buf_desc and bd_desc */
		if (txq->multi_segs)
			err = hinic3_mbuf_dma_map_sge(txq, mbuf_pkt, &wqe_combo, &wqe_info);
		else
			err = hinic3_mbuf_dma_map_single(txq, mbuf_pkt, &wqe_combo);
		if (err) {
			hinic3_put_sq_wqe(txq, &wqe_info);
			txq->txq_stats.off_errs++;
			break;
		}

		/* Record tx info */
		tx_info = &txq->tx_info[wqe_info.pi];
		tx_info->mbuf = mbuf_pkt;
		tx_info->wqebb_cnt = wqe_info.wqebb_cnt;

		/*
		 * For wqe compact type, no need to prepare
		 * sq ctrl info.
		 */

		hinic3_prepare_sq_ctrl_compact_task(&wqe_combo, &wqe_info);

		if (mbuf_pkt->ol_flags & HINIC3_PKT_TX_TCP_SEG) {
			header_len = mbuf_pkt->l2_len + mbuf_pkt->l3_len + mbuf_pkt->l4_len;
			payload_len = mbuf_pkt->pkt_len - header_len;
			total_segments += (payload_len + mbuf_pkt->tso_segsz - 1) / mbuf_pkt->tso_segsz;
		} else {
			total_segments += 1;
		}

		tx_bytes += mbuf_pkt->pkt_len;
	}

end:
	/* Update txq stats */
	if (nb_tx) {
		hinic3_write_db(txq->db_addr, txq->local_qid, (int)(txq->cos),
				SQ_CFLAG_DP,
				MASKED_QUEUE_IDX(txq, txq->prod_idx));
		txq->txq_stats.packets += total_segments;
		txq->txq_stats.bytes += tx_bytes;
	}
	txq->txq_stats.burst_pkts = nb_tx;

#ifdef HINIC3_XSTAT_PROF_TX
	/* do profiling stats */
	t2 = rte_get_tsc_cycles();
	txq->txq_stats.app_tsc = t1 - txq->prof_tx_end_tsc;
	txq->prof_tx_end_tsc = t2;
	txq->txq_stats.pmd_tsc = t2 - t1;
	txq->txq_stats.burst_pkts = nb_tx;
#endif

	return nb_tx;
}
