/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Huawei Technologies Co., Ltd
 *
 * Asynchronous enqueue/dequeue. enqueue builds a descriptor per op and submits
 * it through hidrv_send_sec, recording the op+segment in the in-flight ring.
 * dequeue polls POE for the ring head completion (POE is in-order, so
 * completions arrive in submission order), extracts the result and returns
 * the completed ops.
 */

#include "hns5_crypto_pmd_private.h"
#include "hns5_sec_hw_submit.h"

#include <rte_crypto_sym.h>

static inline uint16_t
ring_next(uint16_t cur, uint16_t depth)
{
	return (uint16_t)((cur + 1) % depth);
}

/*
 * The BMU pool (LP0 free list) is shared by every SEC channel, so allocation
 * and release must be serialised. Everything else - ring bookkeeping, POE
 * submission, completion reaping - belongs to one queue pair and must NOT be
 * serialised, otherwise extra queue pairs could never run in parallel.
 */

static int
sec_bmu_free(struct hns5_bmu *common, void *p)
{
	int cancel;
	int rc;

	if (hns5_bmu_lock(common, &cancel))
		return -EIO;
	rc = hns5_bmu_free(common, p);
	hns5_bmu_unlock(common, cancel);
	return rc;
}

/*
 * Per-QP buffer cache.
 *
 * Every op needs one SEC segment from the shared BMU pool. The BSP exposes
 * only single-buffer alloc/free and the pool is shared by all channels, so the
 * naive path took a global mutex plus two BSP calls per op - which serialises
 * queue pairs and caps the multi-QP speedup. Cache a few segments per QP and
 * refill in batches of HNS5_SEC_BUF_CACHE/2.
 */
static void *
sec_cache_get(struct hns5_qp *qp, uint64_t *pa)
{
	struct hns5_buf_cache *c = &qp->cache;
	struct hns5_sec_runtime *sec = qp->sec;

	if (c->count != 0) {
		qp->cache_hits++;
		c->count--;
		*pa = c->pa[c->count];
		return c->raw[c->count];
	}

	sec->cache_misses++;
	/* Refill under one lock acquisition. */
	{
		struct hns5_bmu *common = sec->common;
		unsigned int i;
		int cancel;

		if (hns5_bmu_lock(common, &cancel))
			return NULL;
		for (i = 0; i < c->limit / 2; ++i) {
			uint64_t t0 = hns5_sec_stats_en ? hns5_tsc() : 0;
			void *raw = hns5_bmu_alloc(common, pa);
			uint64_t dt = hns5_sec_stats_en ? hns5_tsc() - t0 : 0;

			sec->alloc_calls++;
			if (hns5_sec_stats_en) {
				sec->alloc_cycles += dt;
				if (dt > sec->alloc_max_cycles)
					sec->alloc_max_cycles = dt;
			}

			if (raw == NULL)
				break;
			c->raw[c->count] = raw;
			c->pa[c->count] = *pa;
			c->count++;
		}
		hns5_bmu_unlock(common, cancel);
	}

	if (c->count == 0) {
		sec->refill_fail++;
		return NULL;
	}
	sec->refill_ok++;
	c->count--;
	*pa = c->pa[c->count];
	return c->raw[c->count];
}

/*
 * Key material and the digest live in fixed areas of the segment while an op
 * is in flight. Segments are recycled - first through this queue pair's
 * cache, then through the BMU pool shared by every channel - so clear those
 * areas before a segment changes owner. The volatile walk mirrors
 * hns5_wipe() in the session layer; 96 bytes per op is negligible next to the
 * payload copies.
 */
static void
sec_segment_wipe_keys(void *raw)
{
	volatile unsigned char *v = (volatile unsigned char *)raw;
	size_t i;

	for (i = HNS5_SEC_KEY_OFFSET;
	     i < HNS5_SEC_KEY_OFFSET + HNS5_SEC_KEYMAT_SPAN_BYTES; i++)
		v[i] = 0;
}

static void
sec_cache_put(struct hns5_qp *qp, void *raw, uint64_t pa)
{
	struct hns5_buf_cache *c = &qp->cache;

	if (raw == NULL)
		return;
	sec_segment_wipe_keys(raw);
	if (c->count < c->limit) {
		c->raw[c->count] = raw;
		c->pa[c->count] = pa;
		c->count++;
		return;
	}
	qp->sec->free_to_pool++;
	if (sec_bmu_free(qp->sec->common, raw) != 0)
		qp->sec->free_fail++;
}

/*
 * Register the application's mbuf pool memory as extra BMU physical pools.
 *
 * The SEC input buffer must belong to the VF's BMU pool (hidrv_send_sec fails
 * with rc=-33 otherwise). The application owns its own mempool, so instead of
 * moving the application into our pool we register the pool's memory chunks as
 * further physical pools: the engine then accepts those addresses while the
 * application keeps its own free lists.
 */
/*
 * Fill the per queue pair buffer cache before the first operation, so the first
 * enqueue bursts never have to allocate from the BMU pool (which is what makes
 * them come up short).
 */
void
hns5_qp_cache_prefill(struct hns5_qp *qp)
{
	struct hns5_buf_cache *c;
	struct hns5_bmu *common;
	int cancel;

	if (qp == NULL || qp->sec == NULL || qp->sec->common == NULL)
		return;
	c = &qp->cache;
	if (c->limit == 0 || c->limit > HNS5_SEC_BUF_CACHE)
		return;

	/*
	 * Allocate straight into the cache. Using sec_cache_get() here would pop a
	 * buffer per iteration (and drop it), so the count would oscillate between
	 * 0 and limit/2 forever: the probe never returned and the pool leaked.
	 */
	common = qp->sec->common;
	if (hns5_bmu_lock(common, &cancel))
		return;
	while (c->count < c->limit) {
		uint64_t pa;
		void *raw = hns5_bmu_alloc(common, &pa);

		if (raw == NULL)
			break;	/* pool exhausted: keep what we have */
		c->raw[c->count] = raw;
		c->pa[c->count] = pa;
		c->count++;
	}
	hns5_bmu_unlock(common, cancel);
}

static uint16_t hns5_enqueue_impl(struct hns5_qp *qp,
				  struct rte_crypto_op **ops, uint16_t nb_ops);
static uint16_t hns5_dequeue_impl(struct hns5_qp *qp,
				  struct rte_crypto_op **ops, uint16_t nb_ops);

void
hns5_qp_cache_flush(struct hns5_qp *qp)
{
	struct hns5_buf_cache *c;

	if (qp == NULL || qp->sec == NULL || qp->sec->common == NULL)
		return;
	c = &qp->cache;
	while (c->count != 0) {
		c->count--;
		sec_segment_wipe_keys(c->raw[c->count]);
		(void)sec_bmu_free(qp->sec->common, c->raw[c->count]);
	}
}

/*
 * Ops the driver rejects before submission are queued here and handed back
 * by dequeue with their error status already set. A caller such as cperf's
 * throughput test only advances ops_enqd_total on a non-zero enqueue count,
 * so silently returning 0 for a permanently invalid op (e.g. a cipher length
 * that is not a whole block) makes it spin forever.
 *
 * Every rejection must either land here or end the burst: enqueue_burst
 * returns a count, so the accepted ops have to form a contiguous prefix.
 * Skipping one and accepting a later op makes the caller re-submit an op the
 * engine already owns, which is then completed - and freed - twice.
 */
static bool
hns5_errq_push(struct hns5_qp *qp, struct rte_crypto_op *op)
{
	uint16_t tail;

	if (qp->err_ops == NULL || qp->err_cnt >= qp->err_cap)
		return false;
	tail = (uint16_t)((qp->err_head + qp->err_cnt) % qp->err_cap);
	qp->err_ops[tail] = op;
	qp->err_cnt++;
	return true;
}

static struct rte_crypto_op *
hns5_errq_pop(struct hns5_qp *qp)
{
	struct rte_crypto_op *op = qp->err_ops[qp->err_head];

	qp->err_head = (uint16_t)((qp->err_head + 1) % qp->err_cap);
	qp->err_cnt--;
	return op;
}

uint16_t
hns5_enqueue_impl(struct hns5_qp *qp, struct rte_crypto_op **ops, uint16_t nb_ops)
{
	struct hns5_sec_runtime *sec;
	uint16_t i;
	uint16_t enqueued = 0;
	uint64_t t_begin;

	if (qp == NULL || ops == NULL || nb_ops == 0)
		return 0;
	sec = qp->sec;
	if (sec == NULL || sec->common == NULL || HNS5_BMU_POISONED(sec->common))
		return 0;
	t_begin = hns5_sec_stats_en ? hns5_tsc() : 0;

	for (i = 0; i < nb_ops; i++) {
		struct rte_crypto_op *op = ops[i];
		struct hns5_session *sess;
		struct hns5_inflight_op *slot;
		sec_alg_s alg;
		uint64_t pa = 0;
		int rc;

		if (qp->inflight == qp->depth ||
		    (qp->max_inflight != 0 &&
		     qp->inflight >= qp->max_inflight)) {
			qp->cap_hits++;
			break;
		}

		if (op == NULL || op->sym == NULL ||
		    op->sess_type != RTE_CRYPTO_OP_WITH_SESSION ||
		    op->sym->session == NULL) {
			/* A SESSIONLESS op carries its xform inline and has no
			 * session object: the private-area macro would turn the
			 * NULL session into a small non-NULL pointer and the
			 * first field read would fault. */
			hns5_stat_inc(&qp->stats.enqueue_err_count);
			/* Handing a NULL op back would crash the caller. */
			if (op == NULL)
				break;
			op->status = RTE_CRYPTO_OP_STATUS_INVALID_ARGS;
			if (hns5_errq_push(qp, op)) {
				enqueued++;
				continue;
			}
			break;
		}
		sess = (struct hns5_session *)CRYPTODEV_GET_SYM_SESS_PRIV(op->sym->session);

		/*
		 * auth and chain must carry a digest pointer: GENERATE writes the
		 * MAC there, VERIFY compares against it. Without it the dequeue
		 * path would skip the copy/compare and still report SUCCESS, so
		 * reject it here for both paths rather than only gating zero-copy.
		 */
		if (sess->op_type != HNS5_SEC_OP_CIPHER && op->sym->auth.digest.data == NULL) {
			op->status = RTE_CRYPTO_OP_STATUS_INVALID_ARGS;
			hns5_stat_inc(&qp->stats.enqueue_err_count);
			if (hns5_errq_push(qp, op)) {
				enqueued++;
				continue;
			}
			break;
		}

		slot = &qp->ring[qp->prod_head];
		slot->seg.raw = sec_cache_get(qp, &pa);
		if (slot->seg.raw == NULL) {
			op->status = RTE_CRYPTO_OP_STATUS_NOT_PROCESSED;
			hns5_stat_inc(&qp->stats.enqueue_err_count);
			break;
		}
		slot->seg.pa = pa;
		slot->seg.rt = sec;
		slot->seg.zero_copy = false;
		/*
		 * Zero-copy eligibility, decided once here so build_descriptor and
		 * the submit gate agree. Cipher, auth and cipher+auth requests from
		 * the hns5_bmu pool qualify when in place and SINGLE segment:
		 * the descriptor is built in the mbuf's BMU head and the engine works
		 * on the application bytes. Key/IV/auth key/MAC stay in the SEC segment
		 * (full DMA addresses), so no mbuf tailroom is needed. The MAC is
		 * copied/compared from the SEC segment by the driver; the digest
		 * pointer it needs is already validated above. For cipher+auth the
		 * auth range must match the cipher range (the copy path's
		 * assumption).
		 *
		 * Multi-segment requests take the copy path: the SEC engine's PPE
		 * chain handling of cperf's packed sub-buffers is not validated, so
		 * zero-copy is restricted to a single segment for now.
		 */
		if (sec->zero_copy && !sec->zc_in_disabled) {
			struct rte_mbuf *m = op->sym->m_src;
			bool is_auth = (sess->op_type == HNS5_SEC_OP_AUTH);
			bool is_chain = (sess->op_type == HNS5_SEC_OP_CIPHER_AUTH || sess->op_type == HNS5_SEC_OP_AUTH_CIPHER);
			uint32_t off = is_auth ? op->sym->auth.data.offset :
				       op->sym->cipher.data.offset;
			uint32_t len = is_auth ? op->sym->auth.data.length :
				       op->sym->cipher.data.length;
			bool range_ok = !is_chain ||
					(op->sym->auth.data.offset == off &&
					 op->sym->auth.data.length == len);
			uint32_t pkt_len = (m != NULL) ? hns5_pkt_len(m) : 0;
			/*
			 * Gate on the real payload length: the mbuf has to hold
			 * the payload, not the rounded DMA span. fill_bd rounds
			 * ppe->data_length up to a 64-byte unit for the transfer,
			 * and that tail lands in this buffer's own padding. Using
			 * the rounded span here rejected sizes such as 64016 and
			 * forced them onto the copy path, whose 15424 cap then
			 * failed the op and blocked the queue.
			 */
			uint32_t zc_span = len;

			if (m != NULL && hns5_sec_buf_is_bmu(m) &&
			    (op->sym->m_dst == NULL || op->sym->m_dst == m) &&
			    m->nb_segs == 1 && m->next == NULL &&
			    len != 0 && zc_span <= HNS5_SEC_ZC_MAX_PAYLOAD &&
			    zc_span <= 0xffffu &&
			    off <= UINT16_MAX &&
			    off <= pkt_len && len <= pkt_len - off &&
			    off <= rte_pktmbuf_data_len(m) &&
			    zc_span <= rte_pktmbuf_data_len(m) - off &&
			    range_ok) {
				slot->seg.data_pa = rte_mbuf_data_iova(m) + off;
				slot->seg.zero_copy = true;
			}
		}
		/*
		 * Clear only what this op actually depends on. The old code zeroed
		 * the whole 16 KiB segment for every op - far more memory traffic
		 * than the packet itself (64 B .. 1 KiB) and the single biggest cost
		 * in the crypto throughput numbers.
		 *
		 * Covered here:
		 *   [0, HNS5_SEC_DATA_OFFSET)     descriptor slab the engine parses
		 *                                 (hidden mbuf header + reserved
		 *                                 fields build_descriptor does not set)
		 *   digest slot                   engine writes digest_size bytes,
		 *                                 the tail must not carry stale data
		 * Not covered, on purpose:
		 *   IV   (HNS5_SEC_DATA_OFFSET)   written by build_descriptor each op
		 *   data (DATA_OFFSET+PREFIX)     fully written by copy_in_data()
		 *   keys                          fully written by build_descriptor
		 *   tail slack                    never read by the engine or us
		 */
		/*
		 * The descriptor slab only needs to be zeroed once per cached
		 * segment: every field the engine parses is either written by
		 * build_descriptor() on each op or stays zero forever. Clearing it
		 * per op was pure memory traffic on a DMA-cold 16 KiB buffer.
		 */
		if (!slot->seg.prepared) {
			memset(slot->seg.raw, 0, HNS5_SEC_DATA_OFFSET);
			memset(slot->seg.raw + HNS5_SEC_MAC_OFFSET, 0,
			       HNS5_SEC_DIGEST_CLEAR_BYTES);
			slot->seg.prepared = true;
		}

		rc = hns5_sec_build_descriptor(sec, sess, op, &slot->seg, &alg);
		if (rc) {
			sec_cache_put(qp, slot->seg.raw, slot->seg.pa);
			op->status = RTE_CRYPTO_OP_STATUS_INVALID_ARGS;
			hns5_stat_inc(&qp->stats.enqueue_err_count);
			/* Never valid on a retry: hand it back, see hns5_errq_push(). */
			if ((rc == -EINVAL || rc == -EMSGSIZE) &&
			    hns5_errq_push(qp, op)) {
				enqueued++;
				continue;
			}
			break;
		}

		slot->op = op;
		slot->used = true;
		slot->completed = false;
		rte_wmb();   /* 只需保证"清标记"先于本次提交到达内存 */

		{
			uint64_t t0 = hns5_sec_stats_en ? hns5_tsc() : 0;
			bool fell_back = false;
			int send_rc;

			/*
			 * Register ownership BEFORE submitting: the engine can complete
			 * the request (and another thread can reap it) before
			 * hidrv_send_sec() returns, and an unregistered buffer address
			 * would make the reaper drop that completion - the request would
			 * stay in flight forever and its buffer would leak. That leak
			 * only shows up on long runs.
			 */
			if (sec->priv != NULL && sec->priv->slot_map != NULL &&
			    slot->seg.pa >= sec->priv->slot_base) {
				uint64_t idx = (slot->seg.pa - sec->priv->slot_base) /
					       HNS5_BUFFER_BYTES;

				if (idx < sec->priv->slot_count)
					sec->priv->slot_map[idx] =
						((uint32_t)(qp->id + 1U) << 16) |
						(uint32_t)qp->prod_head;
			}


			/*
			 * HNS5_SEC_INBUF_SUBMIT: a buffer from the hns5_bmu
			 * mempool already carries room for the descriptor in
			 * front of the payload. Fill it in place and submit it
			 * directly, so the engine works on the application's
			 * own bytes instead of a copy inside the SEC pool.
			 */
			if (slot->seg.zero_copy) {
				struct rte_mbuf *zm = op->sym->m_src;
				/* The mbuf may carry extra room after the payload,
				 * so its data_len is not what the engine processes.
				 * Use the operation extent (offset + length), the
				 * same range the copy path transforms; key material
				 * stays in the SEC segment. */
				uint32_t extent = (sess->op_type == HNS5_SEC_OP_AUTH) ?
					op->sym->auth.data.offset +
					op->sym->auth.data.length :
					op->sym->cipher.data.offset +
					op->sym->cipher.data.length;
				uint32_t zc_entry = ((uint32_t)(qp->id + 1U) << 16) |
						    (uint32_t)qp->prod_head;

				/* the address the engine will hand back in the
				 * completion */
				slot->seg.inbuf_pa =
					rte_mbuf_data_iova(zm) -
					(uint64_t)(rte_pktmbuf_mtod(zm, char *) -
						   (char *)zm) -
					(uint64_t)HNS5_BMU_MBUFF_FROM_PPE;
				send_rc = hns5_sec_submit_inbuf(sec, zm, &alg,
								sess, op, extent,
								zc_entry);
				sec->zc_used++;
				if (sec->zc_used == 1)
					HNS5_LOG(NOTICE, "zero-copy path active: "
						 "first in-buffer submit (op_type=%u)",
						 sess->op_type);
			} else {
				send_rc = hidrv_send_sec((uint32_t)sec->sec_vf, sec->vcpu,
						   slot->seg.raw + HNS5_SEC_MBUF_OFFSET, &alg);
				sec->copy_ops++;
			}

			if (send_rc && slot->seg.zero_copy &&
			    !sec->zc_in_disabled) {
				/* Rebuild in copy mode and resubmit once (never poison
				 * for this). A full tracking table (-ENOSPC) is transient:
				 * copy this op but keep trying zero-copy. Any other refusal
				 * disables it for good so we stop retrying a broken path. */
				if (send_rc != -ENOSPC)
					sec->zc_in_disabled = 1;
				HNS5_LOG_LIMITED(WARNING, &sec->zc_refused, 5, 1000,
					"in-buffer submit refused rc=%d; falling back to "
					"the copy path", send_rc);
				slot->seg.zero_copy = false;
				sec->zc_fallback++;
				fell_back = true;
				if (hns5_sec_build_descriptor(sec, sess, op,
							      &slot->seg, &alg) != 0) {
					HNS5_LOG(ERR, "rebuild descriptor for "
						 "fallback failed");
					send_rc = -EIO;
				} else {
					send_rc = hidrv_send_sec(
						(uint32_t)sec->sec_vf, sec->vcpu,
						slot->seg.raw +
						HNS5_SEC_MBUF_OFFSET, &alg);
				}
			}
			if (send_rc) {
				HNS5_LOG_LIMITED(ERR, &sec->send_fail, 5, 1000,
					 "SEC submit failed rc=%d (zero_copy=%u)",
					 send_rc, slot->seg.zero_copy);
				sec_cache_put(qp, slot->seg.raw, slot->seg.pa);
				slot->used = false;
				op->status = RTE_CRYPTO_OP_STATUS_ERROR;
				hns5_stat_inc(&qp->stats.enqueue_err_count);
				if (!fell_back) {
					/* First failure is unexpected: stop using
					 * the device until re-initialised. */
					hns5_bmu_poison(sec->common,
						"SEC submit failed; DMA ownership uncertain");
				}
				if (sec->priv != NULL && sec->priv->slot_map != NULL &&
				    slot->seg.pa >= sec->priv->slot_base) {
					uint64_t idx = (slot->seg.pa -
							sec->priv->slot_base) /
						       HNS5_BUFFER_BYTES;

					if (idx < sec->priv->slot_count)
						sec->priv->slot_map[idx] = 0;
				}
				sec->send_fail++;
				break;
			}
			if (hns5_sec_stats_en) {
				uint64_t dt = hns5_tsc() - t0;

				sec->send_calls++;
				sec->send_cycles += dt;
				if (dt > sec->send_max_cycles)
					sec->send_max_cycles = dt;
			}
		}

		qp->in_use = true;
		qp->prod_head = ring_next(qp->prod_head, qp->depth);
		qp->inflight++;
		enqueued++;
	}

	hns5_stat_add(&qp->stats.enqueued_count, enqueued);
	if (hns5_sec_stats_en) {
		sec->enq_cycles += hns5_tsc() - t_begin;
		sec->enq_ops += enqueued;
	}
	return enqueued;
}

/*
 * Pull up to @max completions from the shared POE group and route each one to
 * the queue pair that submitted it. Only one thread may read the group at a
 * time, hence the trylock: a thread that loses it simply returns and retries
 * later (its own completions may already be in its ring).
 */
static int
hns5_reap_shared(struct hns5_dev_private *priv, struct hns5_qp *self,
		 unsigned int max)
{
	struct hns5_sec_runtime *r = &priv->sec;
	unsigned int got = 0;


	if (max == 0U)
		max = HNS5_REAP_SHARED_BATCH;
	if (r->reap_polls == 0U)
		r->reap_polls = HNS5_REAP_SHARED_POLLS;


	{
		unsigned int spin = 0;

		unsigned int limit = priv->sec.reap_spin ?
				     priv->sec.reap_spin :
				     HNS5_REAP_DEFAULT_SPIN;

		while (!rte_spinlock_trylock(&priv->reap_lock)) {
			if (++spin >= limit)
				return 0;
			rte_pause();
		}
	}

	while (got < max) {
		uint64_t pa = 0;
		uint64_t idx, entry;
		struct hns5_qp *owner;
		bool errq = false;
		int rc;

		rc = hns5_sec_fetch_completion(r, &pa, &errq,
					       r->reap_polls);
		if (rc == -ETIMEDOUT)
			break;
		if (rc != 0) {
			HNS5_LOG_LIMITED(ERR, &priv->reap_orphan, 5, 1000,
					 "unexpected completion message (rc=%d)", rc);
			continue;
		}
		got++;

		/*
		 * A zero-copy request completes with the application buffer's
		 * address, which lies OUTSIDE the SEC pool window — either below
		 * or above it (the app pool is a separate physical region). Only
		 * an address inside [slot_base, slot_base + slot_count*buffer) is
		 * a copy-path SEC segment. Checking just "pa < slot_base" missed
		 * app pools placed above the SEC pool and orphaned their
		 * completions in multi-QP mode.
		 */
		if (pa < priv->slot_base ||
		    pa >= priv->slot_base +
			  (uint64_t)priv->slot_count * HNS5_BUFFER_BYTES) {
			/*
			 * hns5_zc_dispatch: read the packed owner entry straight from
			 * the application mbuf's registered dynfield (lock-free), then
			 * dispatch in O(1) exactly like the copy-path slot_map.
			 */
			uint32_t zc_entry = hns5_sec_zc_entry_from_pa(pa);
			unsigned int zc_owner;
			uint16_t zc_slot;
			struct hns5_qp *zc_qp;

			if (zc_entry == 0U) {
				priv->reap_orphan++;
				continue;
			}
			zc_owner = (unsigned int)(zc_entry >> 16) - 1U;
			zc_slot = (uint16_t)(zc_entry & 0xffffU);
			if (zc_owner >= priv->max_qps) {
				priv->reap_orphan++;
				continue;
			}
			zc_qp = priv->qps[zc_owner];
			if (zc_qp == NULL || zc_slot >= zc_qp->depth ||
			    !zc_qp->ring[zc_slot].used) {
				priv->reap_orphan++;
				continue;
			}
			__atomic_store_n(&zc_qp->ring[zc_slot].completed, true,
					 __ATOMIC_RELEASE);
			priv->reap_dispatch++;
			continue;
		}
		idx = (pa - priv->slot_base) / HNS5_BUFFER_BYTES;
		if (idx >= priv->slot_count) {
			priv->reap_orphan++;
			continue;
		}
		entry = priv->slot_map[idx];
		if (entry == 0) {
			priv->reap_orphan++;
			continue;
		}
		{
			/* entry is written by this driver, but a stale or torn
			 * u32 must not become an index: (entry >> 16) - 1 can
			 * wrap when the queue-pair field is 0, and slot is only
			 * bounded by the ring depth of whoever owns it.
			 */
			unsigned int owner_id = (unsigned int)(entry >> 16) - 1U;
			uint16_t slot = (uint16_t)(entry & 0xffffU);

			if (owner_id >= priv->max_qps) {
				priv->reap_orphan++;
				continue;
			}
			owner = priv->qps[owner_id];
			if (owner == NULL) {
				priv->reap_orphan++;
				continue;
			}
			if (slot >= owner->depth) {
				priv->reap_orphan++;
				continue;
			}
			__atomic_store_n(&owner->ring[slot].completed, true,
					 __ATOMIC_RELEASE);
		}
		priv->reap_dispatch++;

		/*
		 * Fairness mode is only used with smooth: there the backlog makes a
		 * thread that lags behind hold up everyone else, so stopping as soon
		 * as our own request is flagged helps. In the normal mode the full
		 * batch is drained under one lock hold, which amortises the lock
		 * cost; bailing out on the first own completion costs throughput.
		 */
		if (priv->sec.reap_fair && self != NULL && self->inflight != 0 &&
		    __atomic_load_n(&self->ring[self->cons_tail].completed,
				    __ATOMIC_ACQUIRE))
			break;
	}

	rte_spinlock_unlock(&priv->reap_lock);
	return (int)got;
}

uint16_t
hns5_dequeue_impl(struct hns5_qp *qp, struct rte_crypto_op **ops, uint16_t nb_ops)
{
	struct hns5_sec_runtime *sec;
	uint16_t dequeued = 0;
	uint64_t t_begin;

	if (qp == NULL || ops == NULL || nb_ops == 0)
		return 0;
	sec = qp->sec;
	if (sec == NULL || sec->common == NULL)
		return 0;
	t_begin = hns5_sec_stats_en ? hns5_tsc() : 0;

	/* These ops never entered the ring; hand them back first. */
	while (dequeued < nb_ops && qp->err_cnt > 0)
		ops[dequeued++] = hns5_errq_pop(qp);

	while (dequeued < nb_ops && qp->inflight > 0) {
		struct hns5_inflight_op *slot = &qp->ring[qp->cons_tail];
		struct rte_crypto_op *op;
		struct hns5_session *sess;
		int rc;

		if (!slot->used)
			break;

		if (__atomic_load_n(&slot->completed, __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&slot->completed, false, __ATOMIC_RELAXED);
			/* Completion already flagged by the reaper; rc is assigned by
			 * hns5_sec_extract_result() below. */
		} else if (sec->priv != NULL && sec->priv->nb_chans > 1U &&
			   sec->reaper_qp != HNS5_REAPER_NONE &&
			   qp->id != sec->reaper_qp) {
			/*
			 * Dedicated reaper mode: only that queue pair's thread drains
			 * the shared completion group. Everyone else just checks its
			 * flag, so the lock is uncontended and the 8-thread ping-pong
			 * on it disappears. Our head is not ready yet: report nothing.
			 */
			break;
		} else if (sec->priv != NULL && sec->priv->nb_chans > 1U) {
			/* Shared group: help draining it, then re-check the flag.
			 * The reaper flags our exact ring entry by buffer address, so
			 * completion order does not matter. */
			if (hns5_reap_shared(sec->priv, qp,
					     sec->reap_batch) == 0)
				break;	/* nothing available yet */
			continue;
		} else {
			rc = hns5_sec_reap_completion(sec, &slot->seg);
			if (rc == -ETIMEDOUT)
				break;	/* no completion yet */
			if (rc == -EIO)
				break;	/* completion mismatch */
		}

		op = slot->op;
		if (op == NULL || op->sym == NULL ||
		    op->sess_type != RTE_CRYPTO_OP_WITH_SESSION ||
		    op->sym->session == NULL) {
			/* The op passed these checks at enqueue, so reaching
			 * here means its session was freed behind our back.
			 * Hand the op back as an error and release the segment
			 * without touching the session. */
			if (sec->priv != NULL && sec->priv->slot_map != NULL &&
			    slot->seg.pa >= sec->priv->slot_base) {
				uint64_t idx = (slot->seg.pa - sec->priv->slot_base) /
					       HNS5_BUFFER_BYTES;

				if (idx < sec->priv->slot_count)
					sec->priv->slot_map[idx] = 0;
			}
			sec_cache_put(qp, slot->seg.raw, slot->seg.pa);
			slot->used = false;
			qp->cons_tail = ring_next(qp->cons_tail, qp->depth);
			qp->inflight--;
			if (op != NULL) {
				op->status = RTE_CRYPTO_OP_STATUS_ERROR;
				hns5_stat_inc(&qp->stats.dequeue_err_count);
				ops[dequeued++] = op;
			}
			continue;
		}
		sess = (struct hns5_session *)CRYPTODEV_GET_SYM_SESS_PRIV(op->sym->session);
		/*
		 * The engine wrote these areas through DMA, so they are cold in the
		 * CPU cache: prefetch them before the descriptor parse, the digest
		 * compare and the copy back.
		 */
		rte_prefetch0(slot->seg.raw + HNS5_SEC_MBUF_OFFSET);
		rte_prefetch0(slot->seg.raw + HNS5_SEC_DATA_OFFSET);
		rte_prefetch0(slot->seg.raw + HNS5_SEC_DATA_OFFSET +
			      HNS5_SEC_PREFIX_BYTES);
		rte_prefetch0(slot->seg.raw + HNS5_SEC_MAC_OFFSET);
		rc = hns5_sec_extract_result(&slot->seg, sess, op);
		if (sec->priv != NULL && sec->priv->slot_map != NULL &&
		    slot->seg.pa >= sec->priv->slot_base) {
			uint64_t idx = (slot->seg.pa - sec->priv->slot_base) /
				       HNS5_BUFFER_BYTES;

			if (idx < sec->priv->slot_count)
				sec->priv->slot_map[idx] = 0;
		}
		sec_cache_put(qp, slot->seg.raw, slot->seg.pa);
		slot->used = false;
		qp->cons_tail = ring_next(qp->cons_tail, qp->depth);
		qp->inflight--;

		if (rc == 0) {
			op->status = RTE_CRYPTO_OP_STATUS_SUCCESS;
		} else if (rc == -EBADMSG) {
			op->status = RTE_CRYPTO_OP_STATUS_AUTH_FAILED;
			hns5_stat_inc(&qp->stats.dequeue_err_count);
		} else {
			op->status = RTE_CRYPTO_OP_STATUS_ERROR;
			hns5_stat_inc(&qp->stats.dequeue_err_count);
		}

		ops[dequeued++] = op;
	}

	if (dequeued != 0)
		hns5_stat_add(&qp->stats.dequeued_count, dequeued);

	qp->in_use = (qp->inflight != 0);

	if (hns5_sec_stats_en) {
		sec->deq_cycles += hns5_tsc() - t_begin;
		sec->deq_ops += dequeued;
	}

	return dequeued;

}

/*
 * Smooth mode wrappers.
 *
 * enqueue: submit what the pipeline can take, park the rest in a software
 *          backlog and still report them as accepted, so the application never
 *          sees a short burst. Only a full backlog can make enqueue fail.
 * dequeue: push the backlog first, then poll; when nothing completed yet, keep
 *          polling for a bounded number of rounds instead of returning zero
 *          immediately (the caller retries at once anyway, so this costs the
 *          same CPU but gives a stable statistic).
 */
static void
hns5_backlog_push(struct hns5_qp *qp, struct rte_crypto_op *op)
{
	if (qp->bl_cnt >= qp->bl_size)
		return;
	qp->bl[(qp->bl_head + qp->bl_cnt) % qp->bl_size] = op;
	qp->bl_cnt++;
}

static void
hns5_flush_backlog(struct hns5_qp *qp)
{
	struct rte_crypto_op *batch[32];
	uint16_t n, sent, i;

	if (qp->bl == NULL || qp->bl_cnt == 0)
		return;

	n = qp->bl_cnt;
	if (n > 32)
		n = 32;
	for (i = 0; i < n; i++)
		batch[i] = qp->bl[(qp->bl_head + i) % qp->bl_size];

	sent = hns5_enqueue_impl(qp, batch, n);
	if (sent == 0)
		return;		/* still full: keep everything queued */

	qp->bl_head = (uint16_t)((qp->bl_head + sent) % qp->bl_size);
	qp->bl_cnt = (uint16_t)(qp->bl_cnt - sent);
}

uint16_t
hns5_enqueue_burst(struct hns5_qp *qp, struct rte_crypto_op **ops,
		   uint16_t nb_ops)
{
	uint16_t done, i;
	struct hns5_sec_runtime *sec;

	if (qp == NULL || ops == NULL || nb_ops == 0)
		return 0;

	/* Push the backlog first so the pipeline is not starved by new work. */
	hns5_flush_backlog(qp);

	done = hns5_enqueue_impl(qp, ops, nb_ops);
	if (done == nb_ops || qp->bl == NULL)
		return done;

	sec = qp->sec;
	for (i = done; i < nb_ops; i++) {
		if (qp->bl_cnt >= qp->bl_size)
			break;
		hns5_backlog_push(qp, ops[i]);
		if (sec != NULL)
			sec->smooth_backlog++;
	}
	return i;
}

uint16_t
hns5_dequeue_burst(struct hns5_qp *qp, struct rte_crypto_op **ops,
		   uint16_t nb_ops)
{
	uint16_t got;
	unsigned int spin = 0;
	struct hns5_sec_runtime *sec;

	if (qp == NULL || ops == NULL || nb_ops == 0)
		return 0;

	hns5_flush_backlog(qp);
	got = hns5_dequeue_impl(qp, ops, nb_ops);
	sec = qp->sec;
	if (got != 0 || qp->bl == NULL || sec == NULL || qp->inflight == 0)
		return got;

	/*
	 * Do not spin while the backlog still holds work: spinning blocks the
	 * submission that would drain it, and the engine goes idle. Return at once
	 * so the application enqueues again, which flushes the backlog.
	 */
	if (qp->bl_cnt != 0)
		return 0;

	while (spin++ < HNS5_SEC_SMOOTH_SPIN) {
		rte_pause();
		hns5_flush_backlog(qp);
		got = hns5_dequeue_impl(qp, ops, nb_ops);
		if (got != 0)
			return got;
		if (qp->bl_cnt != 0 || qp->inflight == 0)
			break;
	}
	sec->smooth_spins++;
	return 0;
}
