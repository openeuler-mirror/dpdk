/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2025-2026 Huawei Technologies Co., Ltd
 *
 * IPsec control plane for hinic3 PMD.
 *
 * rte_security_session_create() installs an SA or an SP entry by
 * sending HISEC_DRIVER_CMD_SET_IPSEC_SA / HISEC_DRIVER_CMD_SET_IPSEC_SP
 * to the hisec kernel ULD through /dev/hinic5_nictool_dev.  The path is
 * the same one used by the hinicadm5 tool, the only difference is that
 * the requests originate from a user space DPDK process.
 *
 * Only the control plane is offloaded here: packets still have to go
 * through the regular rte_security data path.
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <rte_bus_pci.h>
#include <rte_byteorder.h>
#include <rte_common.h>
#include <rte_crypto_sym.h>
#include <rte_eal.h>
#include <rte_malloc.h>
#include <rte_pci.h>

#include "base/hinic3_compat.h"
#include "hinic3_pmd_ethdev.h"
#include "hinic3_pmd_ipsec.h"

/* Supported ICV (-z) digest lengths in bytes (64/96/128 bits). */
#define HINIC3_IPSEC_ICV_BYTES_64	8
#define HINIC3_IPSEC_ICV_BYTES_96	12
#define HINIC3_IPSEC_ICV_BYTES_128	16

static inline uint16_t
hinic3_ipsec_bit_len(uint16_t byte_len)
{
	return (uint16_t)(byte_len * 8U);
}

static void
hinic3_ipsec_copy_key(uint32_t *dst, size_t dst_bytes,
		      const uint8_t *src, uint16_t src_len)
{
	/*
	 * The caller validates the key length (16/24/32 bytes) against the
	 * 32 byte cipher_key field before calling, so src_len fits dst_bytes
	 * and no truncation is needed.
	 */
	memset(dst, 0, dst_bytes);
	if (src != NULL && src_len != 0)
		memcpy(dst, src, src_len);
}

static int
hinic3_ipsec_fill_aead(struct hinic3_ipsec_enc_info *enc,
		       const struct rte_crypto_aead_xform *aead)
{
	uint16_t icv_bits;

	switch (aead->algo) {
	case RTE_CRYPTO_AEAD_AES_GCM:
		enc->alg_standard = HINIC3_IPSEC_ALG_STANDARD_AES;
		enc->enc_type = HINIC3_IPSEC_ALG_RFC4106_GCM_AES;
		break;
	default:
		PMD_DRV_LOG(ERR, "Unsupported AEAD algorithm: %d", aead->algo);
		return -ENOTSUP;
	}

	switch (aead->key.length) {
	case 16:
	case 24:
	case 32:
		break;
	default:
		PMD_DRV_LOG(ERR, "Invalid key length: %u bytes, only 16/24/32 bytes are supported",
			    aead->key.length);
		return -EINVAL;
	}

	enc->alg_type = HINIC3_IPSEC_ALG_AEAD;
	enc->cipher_key_len = hinic3_ipsec_bit_len(aead->key.length);
	hinic3_ipsec_copy_key(enc->cipher_key, sizeof(enc->cipher_key),
			      aead->key.data, aead->key.length);
	/*
	 * ICV length comes from the AEAD digest length, i.e. the -z parameter
	 * of hinicadmdfx5.  Only 64/96/128 bit ICVs are supported.
	 * Validate the byte length before converting to bits so oversized
	 * values cannot be truncated by hinic3_ipsec_bit_len().
	 */
	if (aead->digest_length != HINIC3_IPSEC_ICV_BYTES_64 &&
	    aead->digest_length != HINIC3_IPSEC_ICV_BYTES_96 &&
	    aead->digest_length != HINIC3_IPSEC_ICV_BYTES_128) {
		PMD_DRV_LOG(ERR,
			    "Unsupported ICV length: %u bytes, only 8/12/16 bytes are supported",
			    aead->digest_length);
		return -ENOTSUP;
	}

	icv_bits = hinic3_ipsec_bit_len(aead->digest_length);

	enc->auth_trunc_len = icv_bits;
	enc->icv_mac_len = icv_bits;

	return 0;
}

static int
hinic3_ipsec_fill_crypto(struct hinic3_ipsec_enc_info *enc,
			 struct rte_crypto_sym_xform *xform)
{
	int ret;

	if (xform == NULL || xform->type != RTE_CRYPTO_SYM_XFORM_AEAD ||
	    xform->next != NULL) {
		PMD_DRV_LOG(ERR,
			    "hisec only supports a single AEAD xform (AES-GCM)");
		return -ENOTSUP;
	}

	ret = hinic3_ipsec_fill_aead(enc, &xform->aead);
	if (ret != 0) {
		PMD_DRV_LOG(ERR, "Failed to fill AEAD parameters: %d", ret);
		return ret;
	}

	enc->alg_type = HINIC3_IPSEC_ALG_AEAD;

	return 0;
}

/*
 * hisec runs in transport mode only.  The inner selector addresses are not
 * part of a transport mode rte_security_ipsec_xform, so applications may
 * still fill ipsec.tunnel to provide the local/peer address pair used by
 * hinicadmdfx5 (-b/-d).
 */
static void
hinic3_ipsec_fill_addr(struct hinic3_ipsec_sa_cmd *sa,
		       const struct rte_security_ipsec_xform *ipsec,
		       uint8_t *iptype)
{
	const struct rte_security_ipsec_tunnel_param *tunnel = &ipsec->tunnel;

	*iptype = HINIC3_IPSEC_IPV4;
	if (tunnel->type == RTE_SECURITY_IPSEC_TUNNEL_IPV6) {
		*iptype = HINIC3_IPSEC_IPV6;
		memcpy(sa->saddr, &tunnel->ipv6.src_addr, sizeof(tunnel->ipv6.src_addr));
		memcpy(sa->daddr, &tunnel->ipv6.dst_addr, sizeof(tunnel->ipv6.dst_addr));
	} else if (tunnel->type == RTE_SECURITY_IPSEC_TUNNEL_IPV4) {
		sa->saddr[0] = tunnel->ipv4.src_ip.s_addr;
		sa->daddr[0] = tunnel->ipv4.dst_ip.s_addr;
	}
}

static int
hinic3_ipsec_build_sa_cmd(struct hinic3_ipsec_sa_cmd *sa,
			  const struct rte_security_session_conf *conf,
			  uint8_t opid)
{
	const struct rte_security_ipsec_xform *ipsec = &conf->ipsec;
	struct hinic3_ipsec_enc_info *enc = &sa->enc_info;
	int ret;

	if (ipsec->mode != RTE_SECURITY_IPSEC_SA_MODE_TRANSPORT) {
		PMD_DRV_LOG(ERR, "hisec only supports transport mode");
		return -ENOTSUP;
	}

	memset(sa, 0, sizeof(*sa));

	sa->cmdhdr.dw0.bs.cmd_type = HINIC3_IPSEC_CMD_SET_SA;
	sa->opid = opid;
	sa->spi = ipsec->spi;
	sa->ipsec_proto = ipsec->proto == RTE_SECURITY_IPSEC_SA_PROTO_AH ? 1 : 0;

	hinic3_ipsec_fill_addr(sa, ipsec, &sa->iptype);

	/* hinicadmdfx5 defaults to TCP and a zero port mask. */
	enc->proto = IPPROTO_TCP;
	if (ipsec->options.udp_encap) {
#if HINIC3_SECURITY_API_V2
		sa->sport = ipsec->udp.sport;
		sa->dport = ipsec->udp.dport;
#endif
		enc->proto = IPPROTO_UDP;
	}
	if (conf->userdata != NULL) {
		const struct hinic3_ipsec_selector *sel = conf->userdata;

		if (sel->magic == HINIC3_IPSEC_SELECTOR_MAGIC) {
			enc->proto = sel->ulp_proto;
			sa->sport = sel->sport;
			sa->dport = sel->dport;
		}
	}

	if (ipsec->replay_win_sz > UINT16_MAX) {
		PMD_DRV_LOG(ERR, "replay_win_sz %u exceeds hardware maximum %u",
			    ipsec->replay_win_sz, UINT16_MAX);
		return -EINVAL;
	}

	enc->direction = ipsec->direction == RTE_SECURITY_IPSEC_SA_DIR_EGRESS ? 0 : 1;
	enc->mode = 0; /* transport */
	enc->flag = ipsec->options.esn ? 1 : 0;
	enc->replaywindow = (uint16_t)ipsec->replay_win_sz;
	enc->out_ip_type = sa->iptype;
	/*
	 * The hinicadmdfx5 tool parses -s as a big-endian hex byte string, so
	 * the value stored in the command struct is the byte-swapped form of
	 * the salt the application sees (e.g. real 0x117e050a -> 0x0a057e11).
	 * The kernel then converts the field with cpu_to_be32() before the
	 * hardware command is emitted.  Reproduce that here, otherwise the
	 * salt that reaches the NIC is the byte reverse of the tool's and an
	 * SA installed from DPDK cannot interoperate with the kernel tool.
	 */
	enc->salt = rte_cpu_to_be_32(ipsec->salt);
	enc->hard_antireplay_en = 0;

	ret = hinic3_ipsec_fill_crypto(enc, conf->crypto_xform);
	if (ret != 0)
		return ret;

	/*
	 * DPDK 23.11 has no SM4-GCM AEAD algorithm.  The application passes
	 * an AES-GCM xform as the key carrier and selects SM4-GCM through the
	 * driver private selector.
	 */
	if (conf->userdata != NULL) {
		const struct hinic3_ipsec_selector *sel = conf->userdata;

		if (sel->magic == HINIC3_IPSEC_SELECTOR_MAGIC &&
		    sel->alg_standard == HINIC3_IPSEC_ALG_STANDARD_SM4) {
			enc->alg_standard = HINIC3_IPSEC_ALG_STANDARD_SM4;
			enc->enc_type = HINIC3_IPSEC_ALG_SM4_GCM;
		}
	}

	return 0;
}

static int
hinic3_ipsec_build_sp_cmd(struct hinic3_ipsec_sp_cmd *sp,
			  const struct rte_security_session_conf *conf,
			  uint8_t opid)
{
	const struct rte_security_ipsec_xform *ipsec = &conf->ipsec;
	struct hinic3_ipsec_sa_cmd sa_hdr;
	uint8_t iptype = HINIC3_IPSEC_IPV4;

	memset(sp, 0, sizeof(*sp));
	memset(&sa_hdr, 0, sizeof(sa_hdr));

	sp->cmdhdr.dw0.bs.cmd_type = HINIC3_IPSEC_CMD_SET_SP;
	sp->opid = opid;
	sp->spi = ipsec->spi;
	sp->ipsec_proto = ipsec->proto == RTE_SECURITY_IPSEC_SA_PROTO_AH ? 1 : 0;

	hinic3_ipsec_fill_addr(&sa_hdr, ipsec, &iptype);
	memcpy(sp->saddr, sa_hdr.saddr, sizeof(sp->saddr));
	memcpy(sp->daddr, sa_hdr.daddr, sizeof(sp->daddr));
	sp->iptype = iptype;
	sp->action = HINIC3_IPSEC_SP_ACTION_PROTECT;

	/* hinicadmdfx5 defaults to TCP and a zero port mask. */
	sp->ulp_proto = IPPROTO_TCP;
	if (ipsec->options.udp_encap) {
		sp->ulp_proto = IPPROTO_UDP;
#if HINIC3_SECURITY_API_V2
		sp->sport = ipsec->udp.sport;
		sp->dport = ipsec->udp.dport;
#endif
	}
	if (conf->userdata != NULL) {
		const struct hinic3_ipsec_selector *sel = conf->userdata;

		if (sel->magic == HINIC3_IPSEC_SELECTOR_MAGIC) {
			sp->ulp_proto = sel->ulp_proto;
			sp->sport = sel->sport;
			sp->dport = sel->dport;
		}
	}

	return 0;
}

static int
hinic3_ipsec_do_ioctl(struct hinic3_pmd_ipsec_dev *ipsec_dev, uint32_t cmd,
		      const void *buf_in, uint32_t in_size,
		      void *buf_out, uint32_t out_size)
{
	struct hinic3_nictool_msg msg;
	int ret;

	if (ipsec_dev == NULL || ipsec_dev->nictool_fd < 0)
		return -ENODEV;

	memset(&msg, 0, sizeof(msg));
	snprintf(msg.device_name, sizeof(msg.device_name), "%s",
		 ipsec_dev->netdev_name);
	msg.module = HINIC3_IPSEC_MSG_MODULE;
	msg.msg_formate = cmd;
	msg.buf_in_size = in_size;
	msg.buf_out_size = out_size;
	msg.in_buf = (void *)(uintptr_t)buf_in;
	msg.out_buf = buf_out;

	ret = ioctl(ipsec_dev->nictool_fd,
		    _IO(HINIC3_IPSEC_NICTOOL_MAGIC, HINIC3_IPSEC_NICTOOL_CMD_TYPE),
		    &msg);
	if (ret < 0) {
		ret = -errno;
		PMD_DRV_LOG(ERR,
			    "IPsec ioctl cmd %u failed on netdev %s: %d",
			    cmd, ipsec_dev->netdev_name, ret);
	}

	return ret;
}

static int
hinic3_ipsec_send_sa(struct hinic3_pmd_ipsec_dev *ipsec_dev,
		     struct hinic3_ipsec_sa_cmd *sa)
{
	return hinic3_ipsec_do_ioctl(ipsec_dev, HINIC3_IPSEC_CMD_SET_SA,
				     sa, sizeof(*sa), NULL, 0);
}

static int
hinic3_ipsec_send_sp(struct hinic3_pmd_ipsec_dev *ipsec_dev,
		     struct hinic3_ipsec_sp_cmd *sp)
{
	return hinic3_ipsec_do_ioctl(ipsec_dev, HINIC3_IPSEC_CMD_SET_SP,
				     sp, sizeof(*sp), NULL, 0);
}

struct hinic3_pmd_ipsec_dev *
hinic3_pmd_ipsec_get_dev(struct hinic3_nic_dev *nic_dev)
{
	if (nic_dev == NULL)
		return NULL;

	return nic_dev->ipsec_dev;
}

static int
hinic3_ipsec_get_netdev_name(const struct rte_pci_device *pci_dev,
			     char *name, size_t name_len)
{
	char path[PATH_MAX];
	struct dirent *entry;
	DIR *dir;
	int ret = -ENOENT;

	snprintf(path, sizeof(path),
		 "/sys/bus/pci/devices/%04x:%02x:%02x.%x/net",
		 pci_dev->addr.domain, pci_dev->addr.bus,
		 pci_dev->addr.devid, pci_dev->addr.function);

	dir = opendir(path);
	if (dir == NULL) {
		return -errno;
	}

	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;

		snprintf(name, name_len, "%s", entry->d_name);
		ret = 0;
		break;
	}

	closedir(dir);

	return ret;
}

int
hinic3_pmd_ipsec_init(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	struct rte_pci_device *pci_dev = RTE_ETH_DEV_TO_PCI(eth_dev);
	struct hinic3_pmd_ipsec_dev *ipsec_dev;
	struct rte_security_ctx *ctx;
	char netdev_name[HINIC3_IPSEC_IFNAMSIZ];
	int fd;
	int ret;

	if (rte_eal_process_type() != RTE_PROC_PRIMARY)
		return 0;

	if (nic_dev->ipsec_dev != NULL)
		return 0;

	fd = open(HINIC3_IPSEC_NICTOOL_DEV, O_RDWR);
	if (fd < 0)
		return -errno;

	ret = hinic3_ipsec_get_netdev_name(pci_dev, netdev_name,
					   sizeof(netdev_name));
	if (ret != 0) {
		close(fd);
		return ret;
	}

	ipsec_dev = rte_zmalloc("hinic3_ipsec_dev", sizeof(*ipsec_dev), 0);
	if (ipsec_dev == NULL) {
		close(fd);
		return -ENOMEM;
	}

	ipsec_dev->nictool_fd = fd;
	snprintf(ipsec_dev->netdev_name, sizeof(ipsec_dev->netdev_name),
		 "%s", netdev_name);

	ctx = rte_zmalloc("hinic3_security_ctx", sizeof(*ctx), 0);
	if (ctx == NULL) {
		close(fd);
		rte_free(ipsec_dev);
		return -ENOMEM;
	}

	ctx->device = eth_dev;
	ctx->ops = hinic3_pmd_security_ops_get();
	ctx->sess_cnt = 0;
	eth_dev->security_ctx = ctx;
	nic_dev->ipsec_dev = ipsec_dev;

	PMD_DRV_LOG(INFO, "IPsec offload enabled on netdev %s", netdev_name);

	return 0;
}

void
hinic3_pmd_ipsec_uninit(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	struct hinic3_pmd_ipsec_dev *ipsec_dev = nic_dev->ipsec_dev;

	if (eth_dev->security_ctx != NULL) {
		rte_free(eth_dev->security_ctx);
		eth_dev->security_ctx = NULL;
	}

	if (ipsec_dev == NULL)
		return;

	if (ipsec_dev->nictool_fd >= 0)
		close(ipsec_dev->nictool_fd);

	rte_free(ipsec_dev);
	nic_dev->ipsec_dev = NULL;
}

static unsigned int
hinic3_security_session_get_size(void *device __rte_unused)
{
	return sizeof(struct hinic3_ipsec_session_priv);
}

static uint8_t
hinic3_ipsec_conf_create_mode(const struct rte_security_session_conf *conf)
{
	const struct hinic3_ipsec_selector *sel = conf->userdata;

	if (sel != NULL && sel->magic == HINIC3_IPSEC_SELECTOR_MAGIC)
		return sel->create_mode;

	return HINIC3_IPSEC_CREATE_BOTH;
}

#if HINIC3_SECURITY_API_V2
static int
hinic3_security_session_create(void *device,
			       struct rte_security_session_conf *conf,
			       struct rte_security_session *sess)
#else
static int
hinic3_security_session_create(void *device,
			       struct rte_security_session_conf *conf,
			       struct rte_security_session *sess,
			       struct rte_mempool *mp)
#endif
{
	struct rte_eth_dev *eth_dev = device;
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	struct hinic3_pmd_ipsec_dev *ipsec_dev = nic_dev->ipsec_dev;
#if HINIC3_SECURITY_API_V2
	struct hinic3_ipsec_session_priv *priv = SECURITY_GET_SESS_PRIV(sess);
#else
	struct hinic3_ipsec_session_priv *priv;
#endif
	uint8_t mode;
	int ret;

	if (ipsec_dev == NULL)
		return -ENOTSUP;

	if (conf == NULL || conf->protocol != RTE_SECURITY_PROTOCOL_IPSEC)
		return -EINVAL;

	mode = hinic3_ipsec_conf_create_mode(conf);
	if (mode > HINIC3_IPSEC_CREATE_SP_ONLY)
		return -EINVAL;

#if HINIC3_SECURITY_API_V2
	memset(priv, 0, sizeof(*priv));
#else
	if (rte_mempool_get(mp, (void **)&priv) != 0)
		return -ENOMEM;
	memset(priv, 0, sizeof(*priv));
#endif
	priv->create_mode = mode;

	if (mode != HINIC3_IPSEC_CREATE_SP_ONLY) {
		ret = hinic3_ipsec_build_sa_cmd(&priv->sa, conf,
						HINIC3_IPSEC_OP_ADD);
		if (ret != 0)
			goto del_sa;

		ret = hinic3_ipsec_send_sa(ipsec_dev, &priv->sa);
		if (ret != 0)
			goto del_sa;
		priv->sa_valid = 1;
	}

	if (mode != HINIC3_IPSEC_CREATE_SA_ONLY) {
		ret = hinic3_ipsec_build_sp_cmd(&priv->sp, conf,
						HINIC3_IPSEC_OP_ADD);
		if (ret != 0)
			goto del_sa;

		ret = hinic3_ipsec_send_sp(ipsec_dev, &priv->sp);
		if (ret != 0)
			goto del_sa;
		priv->sp_valid = 1;
	}

#if !HINIC3_SECURITY_API_V2
	set_sec_session_private_data(sess, priv);
#endif
	return 0;

del_sa:
	if (priv->sa_valid) {
		priv->sa.opid = HINIC3_IPSEC_OP_DELETE;
		(void)hinic3_ipsec_send_sa(ipsec_dev, &priv->sa);
		priv->sa_valid = 0;
	}

	/*
	 * Wipe the cached key material before the session memory is
	 * released, so plaintext keys do not linger in the heap or the
	 * mempool.
	 */
	memset(priv, 0, sizeof(*priv));

#if !HINIC3_SECURITY_API_V2
	rte_mempool_put(mp, priv);
#endif
	return ret;
}

static bool
hinic3_ipsec_same_identity(const struct hinic3_ipsec_sa_cmd *a,
			   const struct hinic3_ipsec_sa_cmd *b)
{
	return a->spi == b->spi &&
	       a->ipsec_proto == b->ipsec_proto &&
	       a->iptype == b->iptype &&
	       a->enc_info.direction == b->enc_info.direction &&
	       memcmp(a->saddr, b->saddr, sizeof(a->saddr)) == 0 &&
	       memcmp(a->daddr, b->daddr, sizeof(a->daddr)) == 0;
}

static bool
hinic3_ipsec_sp_same_identity(const struct hinic3_ipsec_sp_cmd *a,
			      const struct hinic3_ipsec_sp_cmd *b)
{
	return a->spi == b->spi &&
	       a->ipsec_proto == b->ipsec_proto &&
	       a->iptype == b->iptype &&
	       a->ulp_proto == b->ulp_proto &&
	       memcmp(a->saddr, b->saddr, sizeof(a->saddr)) == 0 &&
	       memcmp(a->daddr, b->daddr, sizeof(a->daddr)) == 0;
}

static int
hinic3_ipsec_update_sa(struct hinic3_pmd_ipsec_dev *ipsec_dev,
		       struct hinic3_ipsec_session_priv *priv,
		       struct rte_security_session_conf *conf)
{
	struct hinic3_ipsec_sa_cmd new_sa;
	int ret;

	ret = hinic3_ipsec_build_sa_cmd(&new_sa, conf, HINIC3_IPSEC_OP_ADD);
	if (ret != 0)
		return ret;

	if (priv->sa_valid && hinic3_ipsec_same_identity(&priv->sa, &new_sa)) {
		new_sa.opid = HINIC3_IPSEC_OP_UPDATE;
		ret = hinic3_ipsec_send_sa(ipsec_dev, &new_sa);
		if (ret != 0)
			return ret;
		priv->sa = new_sa;
		return 0;
	}

	if (priv->sa_valid) {
		priv->sa.opid = HINIC3_IPSEC_OP_DELETE;
		ret = hinic3_ipsec_send_sa(ipsec_dev, &priv->sa);
		if (ret != 0)
			return ret;
		priv->sa_valid = 0;
	}

	new_sa.opid = HINIC3_IPSEC_OP_ADD;
	ret = hinic3_ipsec_send_sa(ipsec_dev, &new_sa);
	if (ret != 0)
		return ret;

	priv->sa = new_sa;
	priv->sa_valid = 1;

	return 0;
}

static int
hinic3_ipsec_update_sp(struct hinic3_pmd_ipsec_dev *ipsec_dev,
		       struct hinic3_ipsec_session_priv *priv,
		       struct rte_security_session_conf *conf)
{
	struct hinic3_ipsec_sp_cmd new_sp;
	int ret;

	ret = hinic3_ipsec_build_sp_cmd(&new_sp, conf, HINIC3_IPSEC_OP_ADD);
	if (ret != 0)
		return ret;

	if (priv->sp_valid &&
	    hinic3_ipsec_sp_same_identity(&priv->sp, &new_sp)) {
		new_sp.opid = HINIC3_IPSEC_OP_UPDATE;
		ret = hinic3_ipsec_send_sp(ipsec_dev, &new_sp);
		if (ret != 0)
			return ret;
		priv->sp = new_sp;
		return 0;
	}

	if (priv->sp_valid) {
		priv->sp.opid = HINIC3_IPSEC_OP_DELETE;
		ret = hinic3_ipsec_send_sp(ipsec_dev, &priv->sp);
		if (ret != 0)
			return ret;
		priv->sp_valid = 0;
	}

	new_sp.opid = HINIC3_IPSEC_OP_ADD;
	ret = hinic3_ipsec_send_sp(ipsec_dev, &new_sp);
	if (ret != 0)
		return ret;

	priv->sp = new_sp;
	priv->sp_valid = 1;

	return 0;
}

static int
hinic3_security_session_update(void *device,
			       struct rte_security_session *sess,
			       struct rte_security_session_conf *conf)
{
	struct rte_eth_dev *eth_dev = device;
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	struct hinic3_pmd_ipsec_dev *ipsec_dev = nic_dev->ipsec_dev;
#if HINIC3_SECURITY_API_V2
	struct hinic3_ipsec_session_priv *priv = SECURITY_GET_SESS_PRIV(sess);
#else
	struct hinic3_ipsec_session_priv *priv = sess->sess_private_data;
#endif
	int ret;

	if (ipsec_dev == NULL)
		return -ENOTSUP;

	if (conf == NULL || conf->protocol != RTE_SECURITY_PROTOCOL_IPSEC)
		return -EINVAL;

	if (priv->create_mode != HINIC3_IPSEC_CREATE_SP_ONLY) {
		ret = hinic3_ipsec_update_sa(ipsec_dev, priv, conf);
		if (ret != 0)
			return ret;
	}

	if (priv->create_mode != HINIC3_IPSEC_CREATE_SA_ONLY) {
		ret = hinic3_ipsec_update_sp(ipsec_dev, priv, conf);
		if (ret != 0)
			return ret;
	}

	return 0;
}

static int
hinic3_security_session_destroy(void *device,
				struct rte_security_session *sess)
{
	struct rte_eth_dev *eth_dev = device;
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	struct hinic3_pmd_ipsec_dev *ipsec_dev = nic_dev->ipsec_dev;
#if HINIC3_SECURITY_API_V2
	struct hinic3_ipsec_session_priv *priv = SECURITY_GET_SESS_PRIV(sess);
#else
	struct hinic3_ipsec_session_priv *priv = sess->sess_private_data;
#endif
	bool already_deleted = priv->deleted != 0;
	int ret = 0;
	int err;

	if (ipsec_dev == NULL)
		return -ENOTSUP;

	if (priv->sp_valid) {
		priv->sp.opid = HINIC3_IPSEC_OP_DELETE;
		err = hinic3_ipsec_send_sp(ipsec_dev, &priv->sp);
		if (err != 0)
			ret = err;
		else
			priv->sp_valid = 0;
	}

	if (priv->sa_valid) {
		priv->sa.opid = HINIC3_IPSEC_OP_DELETE;
		err = hinic3_ipsec_send_sa(ipsec_dev, &priv->sa);
		if (err != 0)
			ret = err;
		else
			priv->sa_valid = 0;
	}

	if (ret == 0 && already_deleted) {
		/*
		 * The kernel delete was issued again, but rte_security must
		 * not put the session into the mempool a second time.
		 */
		return -ENOENT;
	}

	if (ret == 0) {
		/*
		 * Wipe the cached key material before the session memory is
		 * released, so plaintext keys do not linger in the heap or
		 * the mempool.
		 */
		memset(priv, 0, sizeof(*priv));

#if HINIC3_SECURITY_API_V2
		priv->deleted = 1;
#else
		/* The private session came from the pool passed to create(). */
		rte_mempool_put(rte_mempool_from_obj(priv), priv);
		sess->sess_private_data = NULL;
#endif
	}

	return ret;
}

static const struct rte_security_ops hinic3_security_ops = {
	.session_create = hinic3_security_session_create,
	.session_update = hinic3_security_session_update,
	.session_get_size = hinic3_security_session_get_size,
	.session_stats_get = NULL,
	.session_destroy = hinic3_security_session_destroy,
	.set_pkt_metadata = NULL,
	.capabilities_get = NULL,
};

const struct rte_security_ops *
hinic3_pmd_security_ops_get(void)
{
	return &hinic3_security_ops;
}
