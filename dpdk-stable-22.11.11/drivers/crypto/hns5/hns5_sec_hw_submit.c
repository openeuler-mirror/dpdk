/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Huawei Technologies Co., Ltd
 *
 * Build a SEC descriptor inside the buffer that holds the payload.
 *
 * The BSP's hidrv_send_sec() derives the descriptor location from the buffer
 * address it is handed, which ties every request to the SEC pool and forces
 * each payload to be copied there first. A buffer obtained from the hns5_bmu
 * mempool driver already reserves room for the descriptor in front of the
 * mbuf (drivers/mempool/hns5/hns5_mempool.h), so for those buffers the
 * descriptor can be filled in place and submitted directly to POE. The engine
 * then reads and writes the payload where the application put it, which is
 * what makes the operation zero copy.
 */

#include <dlfcn.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>

#include <rte_mbuf.h>
#include <rte_mbuf_dyn.h>
#include <rte_mempool.h>

#include "hns5_sec_hw_submit.h"
#include "hns5_crypto_pmd_private.h"
#include "hns5_sec_hw_bd.h"
#include "hns5_mempool.h"   /* hns5_bmu_phys2virt + BMU head offset macros */

#include "ndrv_poe_vf_api.h"
#include "poe_bd_type.h"
#include "poe_type_api.h"
#include "node_code_api.h"

/*
 * Distance between the PPE descriptor and the SEC descriptor inside one
 * buffer. The link-time BSP library is a stub without this symbol, so it is
 * resolved from the real library on first use and defaults to the layout the
 * mempool driver reserves (one 64-byte descriptor between them).
 */
typedef unsigned int (*hns5_ppe_sec_bd_offset_fn)(void);

static uint32_t
hns5_ppe_sec_bd_offset(void)
{
	static hns5_ppe_sec_bd_offset_fn fn = NULL;
	static bool looked_up = false;

	if (!looked_up) {
		looked_up = true;
		fn = (hns5_ppe_sec_bd_offset_fn)dlsym(RTLD_DEFAULT,
					"ndrv_sec_vf_get_ppe_sec_bd_offset");
	}
	if (fn == NULL)
		return HNS5_BMU_MBUFF_FROM_PPE - HNS5_BMU_MBUFF_FROM_SEC;
	return fn();
}

/*
 * Owner entry slot in the mbuf. It must be reserved through the dynfield
 * allocator: the same reserved area serves the event crypto adapter, flow
 * metadata and IP reassembly, so a hardcoded dynfield1[0] would be handed to
 * one of them as well and the two would overwrite each other. Registering by
 * name is idempotent, so every channel and the secondary process get the same
 * offset. -1 means the area is exhausted and zero copy cannot be used.
 */
static int
hns5_zc_field_offset(void)
{
	static int off = -1;

	if (off < 0) {
		static const struct rte_mbuf_dynfield desc = {
			.name = "hns5_sec_zc_entry",
			.size = sizeof(uint32_t),
			.align = __alignof__(uint32_t),
			.flags = 0,
		};

		off = rte_mbuf_dynfield_register(&desc);
	}
	return off;
}

/* A single Poe descriptor covers 32 words; two units are advertised. */
#define HNS5_SEC_BD_T_LEN    0x18u
#define HNS5_SEC_BD_T_TAG    0x2u
#define HNS5_SEC_BD_DSC_LEN  0x2u
/* Descriptor format tag the engine expects (BSP: SEC_DEFAULT_BD_TYPE). */
#define HNS5_SEC_BD_TYPE     3u
/* SEC_TT_DEFAULT: the ordering type the BSP sends for a plain operation. */
#define HNS5_SEC_ORDER_TYPE_DEFAULT 0u
/* Fixed value the hardware expects for the nonce length field. */
#define HNS5_SEC_BD_NONCE_LEN 11u
/* Offset granularity between the cipher and auth material. */
#define HNS5_SEC_BD_KEY_GRAN  128u
/* sec_bd is 128 bytes; key and IV are parked in the slot after it. */
#define HNS5_SEC_BD_BYTES      128u
#define HNS5_SEC_INBUF_KEY_LEN 16u
#define HNS5_SEC_INBUF_IV_LEN  16u
#define HNS5_SEC_INBUF_IV_OFF  32u
/*
 * Address handed to the BSP so that its own layout arithmetic lands on the
 * descriptors this pool reserves: ppe = addr - 192, sec_bd = addr - 128.
 */
#define HNS5_SEC_ADDR_FROM_PPE 256u

static const struct rte_mempool_ops *bmu_ops = NULL;

bool
hns5_sec_buf_is_bmu(const struct rte_mbuf *mbuf)
{
	const struct rte_mempool_ops *ops;

	if (mbuf == NULL || mbuf->pool == NULL)
		return false;

	ops = rte_mempool_get_ops(mbuf->pool->ops_index);
	if (ops == NULL)
		return false;

	if (bmu_ops == NULL) {
		if (strcmp(ops->name, "hns5_bmu") != 0)
			return false;
		bmu_ops = ops;
	}

	return ops == bmu_ops;
}


/*
 * Lock-free completion attribution: the enqueue stores the packed owner entry
 * ((qp id + 1) << 16 | ring slot) in the application mbuf's registered dynfield,
 * and the reaper reads it back from the completion address. Each mbuf belongs to
 * its own in-flight op, so there is no shared table and no lock — unlike a global
 * hash table this scales across queue pairs without contention.
 *
 * The entry lives in the rte_mbuf itself (past the BMU head), NOT in the SA region
 * of the head: the SEC engine's descriptor/write-back can extend into the SA area,
 * so storing metadata there risked corrupting the BD and stalling the engine. The
 * rte_mbuf struct is software-only metadata the engine never DMAs.
 */
uint32_t
hns5_sec_zc_entry_from_pa(uint64_t pa)
{
	void *ppe = hns5_bmu_phys2virt(pa);
	struct rte_mbuf *m;
	int off = hns5_zc_field_offset();

	if (ppe == NULL || off < 0)
		return 0U;
	m = (struct rte_mbuf *)((char *)ppe + MBUFF_FROM_PPE_OFFSET);
	rte_rmb();   /* completion observed; read the entry the enqueue stored */
	return *RTE_MBUF_DYNFIELD(m, off, uint32_t *);
}

/*
 * POE expects offsets relative to the descriptor base, while sec_alg_s carries
 * them relative to the payload. Mirrors hidrv_sec_adjust_offset().
 */
static uint32_t
hns5_sec_adjust_offset(uint64_t ppe_pa, uint32_t data_offset, uint64_t base,
		       uint32_t offset)
{
	return (uint32_t)(base - ppe_pa - data_offset + offset);
}

/*
 * The BD a_alg field carries the HARDWARE encoding, but sec_alg_s (and the
 * driver's HNS5_SEC_AUTH_* constants) use the BSP API index. hidrv_send_sec
 * translates API->HW through g_sec_auth_params; this direct BD write must do
 * the same map itself. Values from the BSP table (SM3 0xB->0x25, HMAC-SM3
 * 0xC->0x26, HMAC-SHA256 0xF->0x11; SHA-256 0x1 is identical).
 */
static uint32_t
hns5_sec_hw_auth_alg(uint32_t api_alg)
{
	switch (api_alg) {
	case HNS5_SEC_AUTH_SM3:
		return 0x25u;
	case HNS5_SEC_AUTH_HMAC_SM3:
		return 0x26u;
	case HNS5_SEC_AUTH_HMAC_SHA256:
		return 0x11u;
	default:
		return api_alg;
	}
}

static void
hns5_sec_fill_bd(struct sec_bd *bd, const sec_alg_s *alg, uint64_t ppe_pa,
		 uint64_t payload_pa, uint32_t payload_len,
		 uint32_t completion_vqi, uint32_t error_vqi,
		 uint32_t auth_mode)
{
	/*
	 * independent ppe_bd: the 64-byte block the submit message points at.
	 * The layout is |ppe_bd 64|sec_bd 128|, so it sits 64 bytes before the
	 * SEC descriptor.
	 */
	struct sec_ppe_header *ppe = (struct sec_ppe_header *)(void *)
		((uint8_t *)bd - 64);
	struct sec_poe_qm_comm_bd *pqc = &bd->poe_bd.pqc_bd;
	struct sec_bd_common *c = &bd->common_bd;
	uint32_t data_offset = (uint32_t)(payload_pa - ppe_pa);

	memset(bd, 0, sizeof(*bd));
	memset(ppe, 0, 32);
	/* mirror the header inside the SEC descriptor, as the BSP does */

	/* ---- standalone block: only the address and length fields ---- */
	ppe->ref_itself_addr_l = (uint32_t)ppe_pa;
	ppe->ref_itself_addr_h = (uint32_t)(ppe_pa >> 32) & 0xffff;
	ppe->next_addr_l = 0;
	ppe->next_addr_h = 0;
	/* The PPE works on 64-byte units. cipher_len/auth_len below stay at
	 * the real payload length; only the DMA span is rounded up. */
	ppe->data_length = ((payload_len + 63u) & ~63u) & 0xffff;
	ppe->data_offset = data_offset & 0xffff;

	/* the SEC descriptor carries the same addresses plus its own type tags */
	{
		struct sec_ppe_header *sh = &bd->poe_bd.ppe_header;

		sh->ref_itself_addr_l = ppe->ref_itself_addr_l;
		sh->ref_itself_addr_h = ppe->ref_itself_addr_h;
		sh->next_addr_l = 0;
		sh->next_addr_h = 0;
		sh->data_length = ppe->data_length;
		sh->data_offset = ppe->data_offset;
		sh->t_len = HNS5_SEC_BD_T_LEN;
		sh->t_tag_value = HNS5_SEC_BD_T_TAG;
		sh->dsc_len = HNS5_SEC_BD_DSC_LEN;
	}

	/*
	 * Where the engine sends the completion. This is a descriptor field,
	 * and zero does not mean "default": it names queue zero, which the
	 * driver never polls, so the request would never be reaped.
	 */
	/*
	 * The BSP fills this from the same field it puts in the submit message,
	 * and the driver registers that field as submit_vqi. Naming a different
	 * queue here sends the completion somewhere nobody polls.
	 */
	bd->poe_bd.vqi = completion_vqi & 0x3ff;
	bd->poe_bd.err_vqi = error_vqi & 0x3ff;

	/* ---- Poe block: algorithm selector ---- */
	pqc->bd_type = HNS5_SEC_BD_TYPE;
	pqc->bd_ivld = 0;
	pqc->scene = alg->scene;
	pqc->src_addr_type = (uint32_t)alg->addr_type;
	pqc->dst_addr_type = 0;

	if (alg->cipher_type != 0) {
		pqc->cipher = alg->cipher_type & 0x3;	/* ENCRYPT=1 / DECRYPT=2 */
		pqc->ci_gen = alg->cipher_iv_gen & 0x3;
		pqc->c_icv_len = alg->cipher_t_len & 0x3f;
		pqc->c_width = alg->cipher_alg.bits.cipher_width & 0x7;
		pqc->ckey_len = alg->cipher_alg.bits.cipher_keylen & 0x7;
		pqc->c_mode = alg->cipher_alg.bits.cipher_mode & 0xf;
		pqc->c_alg = alg->cipher_alg.bits.cipher_alg & 0xf;
		pqc->nonce_len = HNS5_SEC_BD_NONCE_LEN;
	}

	/* ---- Common block: addresses and lengths ---- */
	c->cipher_key_addr_l = (uint32_t)alg->cipher_key_addr;
	c->cipher_key_addr_h = (uint32_t)(alg->cipher_key_addr >> 32);
	c->cipher_src_offset = (uint16_t)hns5_sec_adjust_offset(
			ppe_pa, data_offset, alg->cipher_data_in_addr,
			alg->cipher_data_in_offset);
	c->cipher_len = alg->cipher_gran_sz & 0xffffff;
	c->data_dst_addr_l = (uint32_t)alg->cipher_data_out_addr;
	c->data_dst_addr_h = (uint32_t)(alg->cipher_data_out_addr >> 32);
	c->salt = alg->salt;

	if (alg->auth_alg.bits.auth_alg != 0) {
		/* auth_mode: 1 = generate (write MAC out), 2 = verify (compare). */
		c->auth = auth_mode & 0x3;
		c->a_alg = hns5_sec_hw_auth_alg(alg->auth_alg.bits.auth_alg) & 0x3f;
		c->akey_len = alg->auth_alg.bits.auth_keylen & 0x3f;
		c->mac_len = alg->auth_alg.bits.mac_len & 0x1f;
		c->auth_len = alg->auth_gran_sz & 0xffffff;
		c->auth_src_offset = (uint16_t)hns5_sec_adjust_offset(
				ppe_pa, data_offset, alg->auth_data_in_addr,
				alg->auth_data_in_offset);
		c->mac_addr_l = (uint32_t)alg->auth_data_out_addr;
		c->mac_addr_h = (uint32_t)(alg->auth_data_out_addr >> 32);
		if (alg->auth_key_addr > alg->cipher_key_addr)
			c->auth_key_offset =
				(uint8_t)((alg->auth_key_addr -
					   alg->cipher_key_addr) /
					  HNS5_SEC_BD_KEY_GRAN);
		if (alg->auth_iv_in_addr > alg->cipher_iv_in_addr)
			c->auth_ivin_offset =
				(uint8_t)((alg->auth_iv_in_addr -
					   alg->cipher_iv_in_addr) /
					  HNS5_SEC_BD_KEY_GRAN);
	}
}

int
hns5_sec_submit_inbuf(struct hns5_sec_runtime *r, struct rte_mbuf *mbuf,
		      sec_alg_s *alg, const struct hns5_session *sess,
		      const struct rte_crypto_op *op, uint32_t data_len,
		      uint32_t zc_entry)
{
	union ndrv_poe_cpu_add_msg msg;
	struct sec_bd *bd = (struct sec_bd *)((uint8_t *)mbuf -
			    HNS5_BMU_MBUFF_FROM_SEC);
	char *mtod = rte_pktmbuf_mtod(mbuf, char *);
	uint64_t payload_pa = rte_mbuf_data_iova(mbuf);
	uint64_t obj_pa = payload_pa - (uint64_t)(mtod - (char *)mbuf) -
			  (uint64_t)HNS5_BMU_MBUFF_FROM_PPE;
	uint64_t sec_bd_pa = obj_pa +
			     HNS5_BMU_MBUFF_FROM_PPE - HNS5_BMU_MBUFF_FROM_SEC;
	bool is_auth = (sess->op_type == HNS5_SEC_OP_AUTH);
	/* The engine GENERATES the MAC into the SEC segment; the driver copies it
	 * out (generate) or compares it (verify) at dequeue, as the copy path does. */
	uint32_t auth_mode = 1u;
	int ret;

	/*
	 * Only the DATA is zero-copy: it stays in the application mbuf and the
	 * engine reads/writes it there. The cipher key, IV, auth key and MAC keep
	 * the SEC-segment addresses build_descriptor() already filled (full DMA
	 * addresses via SMMU passthrough, exactly as the copy path places them).
	 * Parking them in the SEC segment instead of the mbuf tailroom means no
	 * tailroom is required — cperf sets buf_len to the segment size, which is
	 * often too small to hold key material after the payload.
	 */
	alg->cipher_data_in_addr = payload_pa;
	alg->cipher_data_out_addr = payload_pa;
	alg->auth_data_in_addr = payload_pa;
	/* cipher_key_addr, cipher_iv_in_addr, auth_key_addr and auth_data_out_addr
	 * retain the SEC-segment addresses set by build_descriptor(). Auth uses the
	 * inner IV (ai_gen=0); keep auth_ivin equal to cipher so auth_ivin_offset
	 * stays 0. */
	alg->auth_iv_in_addr = alg->cipher_iv_in_addr;

	/*
	 * The payload base here is the mbuf data start (mtod); the operation may
	 * begin data.offset bytes into it. Keep that offset so the engine reads
	 * and writes [mtod+off, mtod+off+len) instead of the whole mbuf.
	 * data_dst_addr stays at the payload base: the engine adds cipher_src_offset
	 * to it as well, so input and output land on the same bytes (in place).
	 */
	alg->cipher_data_in_offset = op->sym->cipher.data.offset;
	alg->auth_data_in_offset = is_auth ? op->sym->auth.data.offset :
		op->sym->cipher.data.offset;
	/*
	 * Leave addr_type as the descriptor builder set it. A word-by-word
	 * comparison against a descriptor the BSP builds for the same operation
	 * shows it carries CHAIN_BUFF here, and forcing SINGLE_BUFF made the
	 * engine produce a mismatched result.
	 */

	hns5_sec_fill_bd(bd, alg, obj_pa, payload_pa, data_len,
			  r->completion_vqi, r->error_vqi, auth_mode);

	memset(&msg, 0, sizeof(msg));
	msg.msg_len = NDRV_POE_MSG_SIZE_256BIT;
	msg.t_len = ((uint32_t)NDRV_POE_ADD_PACKET >> 4) & 0xf;
	msg.t_tagvalue = ((uint32_t)NDRV_POE_ADD_PACKET) & 0xf;
	msg.sourceport = CPU_SOURCE_PORT(r->vcpu);
	msg.add_packet.vqi = r->submit_vqi & 0x3ff;
	msg.add_packet.addr_31_0 = (uint32_t)sec_bd_pa -
				   hns5_ppe_sec_bd_offset();
	msg.add_packet.addr_47_32 = (uint32_t)(sec_bd_pa >> 32) & 0xffff;
	msg.add_packet.order_type = HNS5_SEC_ORDER_TYPE_DEFAULT;
	msg.add_packet.order_tagvalue = 0;
	msg.add_packet.word_tlv.pref_tlv.t_tagvaluetime = 0x3;
	msg.add_packet.word_tlv.pref_tlv.t_lentime = 0x1;
	msg.add_packet.word_tlv.pref_tlv.reserved1 = 0x1;
	poe_bd_set_t_tagvaluehac(msg.add_packet, 0x4);
	poe_bd_set_t_lenhac(msg.add_packet, 0x1);

	/* Store the owner entry in the mbuf's registered dynfield for lock-free
	 * completion attribution; the reaper reads it back via phys2virt of the
	 * completion address. No shared table, no lock, and no write into the
	 * engine's BMU-head descriptor area. */
	{
		int off = hns5_zc_field_offset();

		if (off < 0) {
			static bool warned = false;

			if (!warned) {
				warned = true;
				HNS5_LOG(ERR, "no mbuf dynfield left for the owner "
					 "entry; zero copy unavailable\n");
			}
			return -EIO;
		}
		*RTE_MBUF_DYNFIELD(mbuf, off, uint32_t *) = zc_entry;
	}
	rte_wmb();   /* entry visible before the engine can complete */

	ret = ndrv_poe_vf_add_msg(r->poe_vf_handle, r->vcpu, &msg);
	if (ret != 0)
		return -EIO;

	return 0;
}
