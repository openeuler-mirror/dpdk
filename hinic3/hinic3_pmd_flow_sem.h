/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2025-2026 Huawei Technologies Co., Ltd
 */

#ifndef _HINIC3_PMD_FLOW_SEM_H
#define _HINIC3_PMD_FLOW_SEM_H

#include <rte_ether.h>

#include "hinic3_pmd_nic_cfg.h"
#include "hinic3_pmd_flow_sec.h"
#include "hinic3_pmd_flow.h"

/*
 * SEM = semantic path: the driver sends the whole rule semantics (spec + mask)
 * to the MPU, which translates it into a TCAM key and allocates the rule
 * index; the command is HINIC3_NIC_CMD_FDIR_EXT_SP560.
 * See hinic3_pmd_flow_sec.h for the difference from the SEC (secondary TCAM)
 * path.
 */
#define HINIC3_FDIR_SEM_MSG_VERSION 1

/*
 * The semantic rule commands are encoded with different opcodes than the TCAM
 * extension (sec) commands: flush is fixed to 0x2 on the semantic rule path
 * (TCAM_EXTEND_OPCODE_FLUSH_TCAM is 0x3 on the sec path).
 */
#define HINIC3_FDIR_SEM_OPCODE_FLUSH 0x2

/* Number of LCAM slots of the whole chip, the global upper bound of a rule index */
#define HINIC3_LCAM_MGR_SLOT_NUM 5120
/* Number of LCAM slots available to one function, exceeding it fails in firmware */
#define HINIC3_LCAM_MGR_SLOT_NUM_PER_FUNC 2048

/* Rule enumeration type, passed down along with fdir_ext_rule.pkt_type */
enum hinic3_fdir_ext_pkt_type {
	FDIR_EXT_PKT_IPV4 = 0,
	FDIR_EXT_PKT_IPV6,
	FDIR_EXT_PKT_TUN_IPV4_IPV4,
	FDIR_EXT_PKT_TUN_IPV4_IPV6,
	FDIR_EXT_PKT_TUN_IPV6_IPV4,
	FDIR_EXT_PKT_TUN_IPV6_IPV6,
};

#define HINIC3_FDIR_EXT_DATA_SIZE_SEM 1024

struct fdir_ext_l2_flow {
	u8 dst_mac[RTE_ETHER_ADDR_LEN];
	u8 src_mac[RTE_ETHER_ADDR_LEN];
	u16 ether_type;
	u16 outer_vlan_tci;
	u16 inner_vlan_tci;
	u16 rsvd;
};

struct fdir_ext_ipv4_flow {
	u32 src_ip;
	u32 dst_ip;
	u8 tos;
	u8 ttl;
	u8 proto;
	u8 rsvd[13];
};

struct fdir_ext_ipv6_flow {
	u32 src_ip[4];
	u32 dst_ip[4];
	u8 tc;
	u8 proto;
	u8 hop_limits;
	u8 rsvd[13];
};

struct fdir_ext_l4_flow {
	u16 src_port;
	u16 dst_port;
	u32 verify_tag;
	u8 tcp_flag;
	u8 rsvd[15];
};

struct fdir_ext_tunnel_flow {
	u32 tunnel_id;
	u8 tunnel_type;
	u8 rsvd[15];
};

struct fdir_ext_flow {
	struct fdir_ext_l2_flow l2;
	struct fdir_ext_ipv4_flow ipv4;
	struct fdir_ext_ipv6_flow ipv6;
	struct fdir_ext_l4_flow l4;
};

struct fdir_ext_pkt {
	struct fdir_ext_flow outer;
	struct fdir_ext_tunnel_flow tunnel;
	/* inner L2: the inner MAC is not supported yet, always filled with 0 */
	struct fdir_ext_flow inner;
};

/*
 * The driver sends the whole rule semantics directly and leaves the MPU to
 * translate it into a TCAM key and allocate the rule index. A TCAM entry
 * always needs a mask, so a rule is made of two fdir_ext_pkt, spec and mask:
 * a non-tunnel rule uses outer.l2/outer.ipv4|ipv6/outer.l4 to describe the
 * fields of the packet itself; a tunnel rule uses outer.* for the outer
 * information, inner.* for the inner one, and
 * tunnel.tunnel_type/tunnel.tunnel_id for the tunnel type and the VNI.
 */
struct fdir_ext_rule {
	u8 pkt_type;
	u8 port;
	u8 port_mask;
	u8 rsvd;
	struct fdir_ext_pkt spec;
	struct fdir_ext_pkt mask;
};

struct fdir_ext_rule_match {
	union {
		struct fdir_ext_rule rule;
		u8 key[HINIC3_FDIR_EXT_DATA_SIZE_SEM];
	};
};

struct nic_cmd_fdir_add_rule {
	struct fdir_ext_rule_match rule;
	struct hinic3_tcam_action action;
	u32 index;
	u32 rsvd;
};

/*
 * Semantic rule registered by this function.
 * rule is used for duplicate checking on add, index is used to locate the
 * entry on deletion.
 */
struct hinic3_sem_tcam_filter {
	TAILQ_ENTRY(hinic3_sem_tcam_filter) entries;

	struct fdir_ext_rule rule;
	struct hinic3_tcam_action action;	/* action sent to hardware */
	u32 index;		/* global index filled in by the MPU */
};

struct nic_cmd_fdir_del_rule {
	u32 index;
	u32 resv;
};

struct nic_cmd_fdir_ext_sem {
	struct mgmt_msg_head msg_head;
	u8 op_code;
	u8 rsvd0[3];
	union {
		struct nic_cmd_fdir_add_rule tcam_add;
		struct nic_cmd_fdir_del_rule tcam_del;
		struct hinic3_flush_tcam_rules tcam_flush;
	} data;
};

/*
 * Build a complete semantic rule from the sec parse result and the fdir
 * control information. It is a pure function that does not access the device,
 * so both the installation path and the unit tests can call it.
 */
void hinic3_fdir_ext_semantics_build_rule(const struct hinic3_sec_fdir_filter *sec_fdir,
					  const struct hinic3_fdir_filter *fdir_ctrl,
					  struct fdir_ext_rule *rule);

int hinic3_fdir_flush_sem_tcam_rule(void *hwdev);

int hinic3_flow_add_del_sem_fdir_filter(struct rte_eth_dev *dev,
					struct hinic3_sec_fdir_filter *sec_fdir_filter,
					struct hinic3_fdir_filter *fdir_ctrl,
					bool add);

#endif /* _HINIC3_PMD_FLOW_SEM_H */
