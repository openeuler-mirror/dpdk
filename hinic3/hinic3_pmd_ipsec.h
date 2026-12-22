/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2025-2026 Huawei Technologies Co., Ltd
 *
 * IPsec control plane for hinic3 PMD.
 *
 * The SA/SP entries are installed through the hinic5 nictool character
 * device (/dev/hinic5_nictool_dev), which forwards the request to the
 * hisec kernel ULD (hisec5.ko).  The data structures below are the
 * user space mirror of the command ABI.
 *
 * Keep the layout in sync with the kernel side: the hisec ioctl handler
 * rejects any input whose size does not match exactly.
 */

#ifndef _HINIC3_PMD_IPSEC_H_
#define _HINIC3_PMD_IPSEC_H_

#include <stdint.h>
#include <stdbool.h>

#include <rte_ethdev.h>
#include <rte_security.h>
#include <rte_security_driver.h>

/*
 * DPDK 22.11 changed the rte_security session API: the driver private data
 * is embedded in the rte_security_session allocation and returned by
 * SECURITY_GET_SESS_PRIV(), and session_create() no longer receives a
 * mempool.  That release also added rte_security_ipsec_xform::udp.  Some
 * vendor trees backport this API to older releases, so detect it through the
 * macro instead of the version number.
 */
#ifdef SECURITY_GET_SESS_PRIV
#define HINIC3_SECURITY_API_V2 1
#else
#define HINIC3_SECURITY_API_V2 0
#endif

#define HINIC3_IPSEC_NICTOOL_DEV	"/dev/hinic5_nictool_dev"
#define HINIC3_IPSEC_NICTOOL_MAGIC	'x'
#define HINIC3_IPSEC_NICTOOL_CMD_TYPE	0x18
#define HINIC3_IPSEC_IFNAMSIZ		16

/* enum module_name: SEND_TO_SRV_DRV_BASE + 7 */
#define HINIC3_IPSEC_MSG_MODULE		12

/* enum hisec_driver_cmd_type */
enum hinic3_ipsec_cmd_type {
	HINIC3_IPSEC_CMD_SET_SA = 0,
	HINIC3_IPSEC_CMD_SET_SP = 1,
	HINIC3_IPSEC_CMD_GET_VERSION = 16,
};

/* enum operation_type */
enum hinic3_ipsec_op_type {
	HINIC3_IPSEC_OP_ADD = 0,
	HINIC3_IPSEC_OP_DELETE,
	HINIC3_IPSEC_OP_UPDATE,
	HINIC3_IPSEC_OP_FLUSH,
};

/* enum algorithm_type */
enum hinic3_ipsec_alg_type {
	HINIC3_IPSEC_ALG_AEAD = 0,
	HINIC3_IPSEC_ALG_ENC,
	HINIC3_IPSEC_ALG_AUTH,
	HINIC3_IPSEC_ALG_ENC_AND_AUTH,
};

/* enum algo_name_type */
enum hinic3_ipsec_algo_name {
	HINIC3_IPSEC_ALG_RFC4106_GCM_AES = 0,
	HINIC3_IPSEC_ALG_SM4_GCM = 8,
	ALG_TYPE_MAX,
};

/* enum alg_standard_type */
enum hinic3_ipsec_alg_standard {
	HINIC3_IPSEC_ALG_STANDARD_AES = 0,
	HINIC3_IPSEC_ALG_STANDARD_SM4,
};

/* enum ip_type in hisec_nictool.h */
enum hinic3_ipsec_ip_type {
	HINIC3_IPSEC_IPV4 = 0,
	HINIC3_IPSEC_IPV6,
};

/* SPD action, enum hisec_cmd_spd_action_type_e */
enum hinic3_ipsec_sp_action {
	HINIC3_IPSEC_SP_ACTION_BYPASS = 0,
	HINIC3_IPSEC_SP_ACTION_PROTECT,
	HINIC3_IPSEC_SP_ACTION_DROP,
};

struct hinic3_ipsec_cmd_hdr {
	union {
		struct {
			uint32_t rsvd0 : 16;
			uint32_t channel_id : 8;
			uint32_t cmd_type : 8;
		} bs;
		uint32_t value;
	} dw0;
	uint32_t cmd_sn;
	uint32_t rsvd1[2];
};

struct hinic3_ipsec_enc_info {
	uint8_t proto;		/* inner L4 protocol, tcp/udp */
	uint8_t direction;	/* 0: outbound, 1: inbound */
	uint8_t mode;		/* 0: transport, 1: tunnel */
	uint8_t flag;		/* 1: ESN enabled */

	uint16_t replaywindow;
	uint8_t alg_type;
	uint8_t alg_standard;

	uint8_t enc_type;
	uint8_t auth_type;

	uint16_t cipher_key_len;	/* in bit */
	uint32_t cipher_key[8];		/* up to 256 bit */
	uint32_t salt;

	uint16_t auth_key_len;		/* in bit */
	uint16_t auth_trunc_len;	/* in bit */
	uint16_t icv_mac_len;		/* in bit */
	uint8_t out_ip_type;
	uint8_t hard_antireplay_en;
	uint32_t auth_key[32];		/* up to 1024 bit */

	uint32_t tunnel_sip[4];
	uint32_t tunnel_dip[4];

	uint8_t tfc_padding_en;
	uint8_t tfc_pad_len;
	uint8_t tfc_pad_val;
	uint8_t encrypt_path_sel;
	uint64_t top_seq;
};

struct hinic3_ipsec_sa_cmd {
	struct hinic3_ipsec_cmd_hdr cmdhdr;

	uint32_t saddr[4];
	uint32_t daddr[4];
	uint32_t spi;

	uint8_t ipsec_proto;	/* 0: ESP, 1: AH */
	uint8_t opid;		/* enum hinic3_ipsec_op_type */
	uint8_t iptype;
	uint8_t ipsec_tls_flag;

	uint16_t sport;
	uint16_t dport;

	uint16_t vlan_id;
	uint16_t dmac_h16;
	uint32_t dmac_l32;

	uint32_t rsvd1;
	uint32_t isn;

	struct hinic3_ipsec_enc_info enc_info;
};

struct hinic3_ipsec_sp_cmd {
	struct hinic3_ipsec_cmd_hdr cmdhdr;

	uint32_t saddr[4];
	uint32_t daddr[4];
	uint32_t spi;

	uint16_t vid;
	uint16_t dport;

	uint8_t ulp_proto;
	uint8_t ipsec_proto;	/* 0: ESP, 1: AH */
	uint8_t opid;		/* enum hinic3_ipsec_op_type */
	uint8_t iptype;

	uint8_t action;
	uint8_t rsvd0;
	uint16_t rsvd1;

	uint16_t sport;
	uint16_t rsvd2;
	uint32_t rsvd3[3];
};

/* Mirror of struct msg_module used by the nictool char device. */
struct hinic3_nictool_msg {
	char device_name[HINIC3_IPSEC_IFNAMSIZ];
	uint32_t module;
	uint32_t msg_formate;
	uint32_t timeout;
	uint32_t func_idx;
	uint32_t buf_in_size;
	uint32_t buf_out_size;
	void *in_buf;
	void *out_buf;
	int bus_num;
	uint8_t port_id;
	uint8_t use_func_idx;
	uint8_t rsvd1[2];
	uint32_t rsvd2[4];
};

/**
 * Per port IPsec control plane context.
 */
struct hinic3_pmd_ipsec_dev {
	int nictool_fd;
	char netdev_name[HINIC3_IPSEC_IFNAMSIZ];
};

/**
 * Driver private data of a rte_security_session.
 *
 * The fully built SA/SP commands are cached so that session_update and
 * session_destroy do not depend on the application keeping conf alive.
 */
struct hinic3_ipsec_session_priv {
	struct hinic3_ipsec_sa_cmd sa;
	struct hinic3_ipsec_sp_cmd sp;
	uint8_t sp_valid;
	uint8_t sa_valid;
	uint8_t create_mode;
	uint8_t deleted;
};

enum hinic3_ipsec_create_mode {
	HINIC3_IPSEC_CREATE_BOTH = 0,
	HINIC3_IPSEC_CREATE_SA_ONLY = 1,
	HINIC3_IPSEC_CREATE_SP_ONLY = 2,
};

/*
 * IPsec transport mode selector, passed through
 * rte_security_session_conf::userdata.  rte_security has no field for the
 * protected L4 protocol/ports, but hisec needs them (hinicadmdfx5 -c/-ps/-pd).
 * Applications that do not use this keep the TCP/zero-port defaults.
 */
#define HINIC3_IPSEC_SELECTOR_MAGIC	0x48495345 /* "HISE" */

struct hinic3_ipsec_selector {
	uint32_t magic;
	uint8_t ulp_proto;	/* IPPROTO_TCP / IPPROTO_UDP */
	uint8_t alg_standard;	/* 0: AES-GCM, 1: SM4-GCM */
	uint8_t create_mode;	/* enum hinic3_ipsec_create_mode */
	uint8_t rsvd0;
	uint16_t sport;
	uint16_t dport;
	uint32_t rsvd1[2];
};

struct hinic3_nic_dev;

struct hinic3_pmd_ipsec_dev *
hinic3_pmd_ipsec_get_dev(struct hinic3_nic_dev *nic_dev);

int hinic3_pmd_ipsec_init(struct rte_eth_dev *eth_dev);
void hinic3_pmd_ipsec_uninit(struct rte_eth_dev *eth_dev);

const struct rte_security_ops *hinic3_pmd_security_ops_get(void);

#endif /* _HINIC3_PMD_IPSEC_H_ */
