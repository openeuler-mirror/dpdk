/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2025-2026 Huawei Technologies Co., Ltd
 */

#ifndef _HINIC3_PMD_FDIR_H_
#define _HINIC3_PMD_FDIR_H_

#define HINIC3_FLOW_MAX_PATTERN_NUM   16

#define HINIC3_TCAM_DYNAMIC_BLOCK_SIZE  16
#define HINIC3_640_TCAM_DYNAMIC_BLOCK_SIZE  8
#define HINIC3_TCAM_KEY_WIDTH_INVALID 0xFF
#define HINIC3_TCAM_DYNAMIC_MAX_FILTERS(nic_dev) \
	(IS_SP230_NIC(nic_dev) ? HINIC3_TCAM_DYNAMIC_MAX_FILTERS_HTN : HINIC3_TCAM_DYNAMIC_MAX_FILTERS_STN)
#define HINIC3_TCAM_DYNAMIC_MAX_FILTERS_STN 2048
#define HINIC3_TCAM_DYNAMIC_MAX_FILTERS_HTN 1024
#define HINIC3_SEC_TCAM_DYNAMIC_MAX_FILTERS 4096

#define HINIC3_PKT_TCAM_DYNAMIC_INDEX_START(block_index)  \
	(HINIC3_TCAM_DYNAMIC_BLOCK_SIZE * (block_index))

#define HINIC3_TCAM_GET_DYNAMIC_BLOCK_INDEX(index) \
		((index) / HINIC3_TCAM_DYNAMIC_BLOCK_SIZE)

#define HINIC3_TCAM_GET_INDEX_IN_BLOCK(index) \
		((index) % HINIC3_TCAM_DYNAMIC_BLOCK_SIZE)

#define HINIC3_TCAM_INVALID_INDEX 0xFFFF

#define HINIC3_RSS_QUEUE_BUF 128

enum hinic3_ether_type {
	HINIC3_PKT_TYPE_ARP = 1,
	HINIC3_PKT_TYPE_ARP_REQ,
	HINIC3_PKT_TYPE_ARP_REP,
	HINIC3_PKT_TYPE_RARP,
	HINIC3_PKT_TYPE_LACP,
	HINIC3_PKT_TYPE_LLDP,
	HINIC3_PKT_TYPE_OAM,
	HINIC3_PKT_TYPE_CDCP,
	HINIC3_PKT_TYPE_CNM,
	HINIC3_PKT_TYPE_ECP = 10,
	HINIC3_PKT_TYPE_BUTT,

	HINIC3_PKT_UNKNOWN = 31,
};

struct rte_flow {
	TAILQ_ENTRY(rte_flow) node;
	enum rte_filter_type filter_type;
	void *rule;
};

struct hinic3_fdir_rule_key {
	struct rte_eth_ipv4_flow ipv4;
	struct rte_eth_ipv6_flow ipv6;
	struct rte_eth_ipv4_flow inner_ipv4;
	struct rte_eth_ipv6_flow inner_ipv6;
	struct rte_eth_tunnel_flow tunnel;
	uint16_t src_port;
	uint16_t dst_port;
	uint8_t proto;
	uint8_t vlan_flag;
	uint16_t ether_type;
};

struct hinic3_fdir_filter {
	int tcam_index;
	uint8_t ip_type; /* inner ip type */
	uint8_t outer_ip_type; /* outer ip type */
	uint8_t tunnel_type;
 	uint8_t action;
	uint32_t level;
	uint16_t q_grp_id;
	uint16_t rss_group_id;
	uint8_t rss_type;
	struct hinic3_fdir_rule_key key_mask;
	struct hinic3_fdir_rule_key key_spec;
	uint32_t rq_index; /* queue assigned when matched */

	uint32_t queue_num;
};

struct hinic3_sec_fdir_filter {
    struct rte_ether_hdr ether_spec;
    struct rte_ether_hdr ether_mask;
    struct hinic3_fdir_rule_key key_mask;
    struct hinic3_fdir_rule_key key_spec;
	uint8_t outer_proto_mask;
	uint8_t outer_proto_spec;
    uint16_t outer_sport_mask;
    uint16_t outer_sport_spec;
    uint16_t outer_dport_mask;
    uint16_t outer_dport_spec;
    uint16_t vlan_tci_spec;
    uint16_t vlan_tci_mask;
    bool has_vlan;
    uint8_t ip_type;
    uint8_t tcp_flags_spec;
    uint8_t tcp_flags_mask;
    bool has_ip_flag;
};

struct hinic3_ethertype_filter {
	int tcam_index[HINIC3_PKT_TYPE_BUTT];
	uint16_t ether_type;	/**< Ether type to match */
	uint16_t flags;
	uint16_t queue;		/**< Queue assigned to when match*/
};

struct hinic3_filter_t {
	u16  filter_rule_nums;
	enum rte_filter_type filter_type;
	struct hinic3_ethertype_filter ethertype_filter;
	struct hinic3_fdir_filter fdir_filter;
	struct hinic3_sec_fdir_filter sec_fdir_filter;
	struct hinic3_rss_template_entry *template_entry;
	bool is_sec_fdir;	/* SEC (secondary): driver builds the TCAM key */
	bool is_sem_fdir;	/* SEM (semantic): whole rule sent, MPU translates */
};

enum hinic3_action_type {
	HINIC3_ACTION_ADD,
	HINIC3_ACTION_NOT_ADD,
};

enum hinic3_fdir_tunnel_mode {
	HINIC3_FDIR_TUNNEL_MODE_NORMAL = 0,
	HINIC3_FDIR_TUNNEL_MODE_VXLAN  = 1,
	HINIC3_FDIR_TUNNEL_MODE_NVGRE  = 2,
	HINIC3_FDIR_TUNNEL_MODE_FC     = 3,
	HINIC3_FDIR_TUNNEL_MODE_GPE    = 4,
	HINIC3_FDIR_TUNNEL_MODE_GENEVE = 5,
	HINIC3_FDIR_TUNNEL_MODE_NSH    = 6,
	HINIC3_FDIR_TUNNEL_MODE_IPIP   = 7,
	HINIC3_FDIR_TUNNEL_MODE_MAX    = 8,
};

enum hinic3_fdir_ip_type {
	HINIC3_FDIR_IP_TYPE_IPV4 = 0,
	HINIC3_FDIR_IP_TYPE_IPV6 = 1,
	HINIC3_FDIR_IP_TYPE_ANY	 = 2,
};

struct hinic3_tcam_key_mem {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd0 : 16;
	u32 ip_proto : 8;
	u32 tunnel_type : 4;

	u32 model : 1;
	u32 bifur_flag : 2;
	u32 rsvd1 : 1;

	u32 function_id : 15;
	u32 ip_type : 1;
	u32 sipv4_h : 16;

	u32 sipv4_l : 16;
	u32 dipv4_h : 16;

	u32 dipv4_l : 16;
	u32 vlan_flag : 1;
	u32 rsvd2 : 15;

	u32 rsvd3;

	u32 ether_type : 16;
	u32 dport : 16;

	u32 sport : 16;
	u32 rsvd5 : 16;

	u32 rsvd6 : 12;
	u32 er_id : 4;

	u32 outer_sipv4_h : 16;

	u32 outer_sipv4_l : 16;
	u32 outer_dipv4_h : 16;

	u32 outer_dipv4_l : 16;
	u32 vni_h : 16;

	u32 vni_l : 16;
	u32 rsvd7 : 16;
#else
	u32 rsvd1 : 1;
	u32 bifur_flag : 2;
	u32 model : 1;

	u32 tunnel_type : 4;
	u32 ip_proto : 8;
	u32 rsvd0 : 16;

	u32 sipv4_h : 16;
	u32 ip_type : 1;
	u32 function_id : 15;

	u32 dipv4_h : 16;
	u32 sipv4_l : 16;

	u32 rsvd2 : 15;
	u32 vlan_flag : 1;
	u32 dipv4_l : 16;

	u32 rsvd3;

	u32 dport : 16;
	u32 ether_type : 16;

	u32 rsvd5 : 16;
	u32 sport : 16;

	u32 outer_sipv4_h : 16;

	u32 er_id : 4;
	u32 rsvd6 : 12;

	u32 outer_dipv4_h : 16;
	u32 outer_sipv4_l : 16;

	u32 vni_h : 16;
	u32 outer_dipv4_l : 16;

	u32 rsvd7 : 16;
	u32 vni_l : 16;
#endif
};

struct hinic3_tcam_key_mem_htn {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd0 : 16;
	u32 ip_proto : 8;
	u32 tunnel_type : 3;
	u32 function_id_h : 5;

	u32 function_id_l : 5;
	u32 ip_type : 2;
	u32 outer_ip_type : 1;
	u32 rsvd1 : 8;
	u32 outer_sipv4_h : 16;

	u32 outer_sipv4_l : 16;
	u32 outer_dipv4_h : 16;

	u32 outer_dipv4_l : 16;
	u32 rsvd2 : 8;
	u32 vni_h : 8;

	u32 vni_l : 16;
	u32 sipv4_h : 16;

	u32 sipv4_l : 16;
	u32 rsvd5 : 16;

	u32 rsvd6;
	u32 rsvd7;

	u32 rsvd8 : 16;
	u32 dipv4_h : 16;

	u32 dipv4_l : 16;
	u32 sport : 16;

	u32 dport : 16;
	u32 rsvd5 : 16;
#else
	u32 function_id_h : 5;
	u32 tunnel_type : 3;
	u32 ip_proto : 8;
	u32 rsvd0 : 16;

	u32 outer_sipv4_h : 16;
	u32 rsvd1 : 8;
	u32 outer_ip_type : 1;
	u32 ip_type : 2;
	u32 function_id_l : 5;

	u32 outer_dipv4_h : 16;
	u32 outer_sipv4_l : 16;

	u32 vni_h : 8;
	u32 rsvd2 : 8;
	u32 outer_dipv4_l : 16;

	u32 sipv4_h : 16;
	u32 vni_l : 16;

	u32 rsvd5 : 16;
	u32 sipv4_l : 16;

	u32 rsvd6;
	u32 rsvd7;

	u32 dipv4_h : 16;
	u32 rsvd8 : 16;

	u32 sport : 16;
	u32 dipv4_l : 16;

	u32 rsvd9 : 16;
	u32 dport : 16;
#endif
};

/*
 * This structure is used in normal IPv6 or IPv6 tunnel scenarios.
 *
 * @ip_proto
 *   indicates the normal IPv6 nextHdr or inner IPv4/IPv6 next proto.
 *
 * @outer_ip_type
 *   only used in IPv6 tunnel scenarios and indicates the outer ip version.
 *
 * @ip_type
 *   indicates the normal IPv6 version or the inner IP of the IPv6 tunnel.
 *
 * @sipv6_key
 * @sipv6_key
 *   normal IPv6 address or outer IPv6 address of the IPv6 tunnel.
 *
 * @dport
 * @sport
 *   NOTE: different from ipv6 addr key above, it indicates TCP/UDP dst and src
 *   ports in a normal IPv6 rule, or in the inner layer of an IPv6 tunnel rule
 *   when the tunnel_type is VxLAN.
 */
struct hinic3_tcam_key_ipv6_mem {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd0 : 16;
	u32 ip_proto : 8;
	u32 tunnel_type : 4;
	u32 outer_ip_type : 1;

	u32 vlan_flag : 1;
	u32 bifur_flag : 2;

	u32 function_id : 15;
	u32 ip_type : 1;
	u32 sipv6_key0 : 16;

	u32 sipv6_key1 : 16;
	u32 sipv6_key2 : 16;

	u32 sipv6_key3 : 16;
	u32 sipv6_key4 : 16;

	u32 sipv6_key5 : 16;
	u32 sipv6_key6 : 16;

	u32 sipv6_key7 : 16;
	u32 dport : 16;

	u32 sport : 16;
	u32 dipv6_key0 : 16;

	u32 dipv6_key1 : 16;
	u32 dipv6_key2 : 16;

	u32 dipv6_key3 : 16;
	u32 dipv6_key4 : 16;

	u32 dipv6_key5 : 16;
	u32 dipv6_key6 : 16;

	u32 dipv6_key7 : 16;
	u32 rsvd2 : 16;
#else
	u32 bifur_flag : 2;
	u32 vlan_flag : 1;

	u32 outer_ip_type : 1;
	u32 tunnel_type : 4;
	u32 ip_proto : 8;
	u32 rsvd0 : 16;

	u32 sipv6_key0 : 16;
	u32 ip_type : 1;
	u32 function_id : 15;

	u32 sipv6_key2 : 16;
	u32 sipv6_key1 : 16;

	u32 sipv6_key4 : 16;
	u32 sipv6_key3 : 16;

	u32 sipv6_key6 : 16;
	u32 sipv6_key5 : 16;

	u32 dport : 16;
	u32 sipv6_key7 : 16;

	u32 dipv6_key0 : 16;
	u32 sport : 16;

	u32 dipv6_key2 : 16;
	u32 dipv6_key1 : 16;

	u32 dipv6_key4 : 16;
	u32 dipv6_key3 : 16;

	u32 dipv6_key6 : 16;
	u32 dipv6_key5 : 16;

	u32 rsvd2 : 16;
	u32 dipv6_key7 : 16;
#endif
};

struct hinic3_tcam_key_vxlan_ipv6_mem {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd0 : 16;
	u32 ip_proto : 8;
	u32 tunnel_type : 4;
	u32 rsvd1 : 4;

	u32 function_id : 15;
	u32 ip_type : 1;
	u32 dipv6_key0 : 16;

	u32 dipv6_key1 : 16;
	u32 dipv6_key2 : 16;

	u32 dipv6_key3 : 16;
	u32 dipv6_key4 : 16;

	u32 dipv6_key5 : 16;
	u32 dipv6_key6 : 16;

	u32 dipv6_key7 : 16;
	u32 dport : 16;

	u32 sport : 16;
	u32 vlan_flag : 1;
	u32 rsvd2 : 15;

	u32 rsvd3 : 16;
	u32 outer_sipv4_h : 16;

	u32 outer_sipv4_l : 16;
	u32 outer_dipv4_h : 16;

	u32 outer_dipv4_l : 16;
	u32 vni_h : 16;

	u32 vni_l : 16;
	u32 rsvd4 : 16;
#else
	u32 rsvd1 : 4;
	u32 tunnel_type : 4;
	u32 ip_proto : 8;
	u32 rsvd0 : 16;

	u32 dipv6_key0 : 16;
	u32 ip_type : 1;
	u32 function_id : 15;

	u32 dipv6_key2 : 16;
	u32 dipv6_key1 : 16;

	u32 dipv6_key4 : 16;
	u32 dipv6_key3 : 16;

	u32 dipv6_key6 : 16;
	u32 dipv6_key5 : 16;

	u32 dport : 16;
	u32 dipv6_key7 : 16;

	u32 rsvd2 : 15;
	u32 vlan_flag : 1;
	u32 sport : 16;

	u32 outer_sipv4_h : 16;
	u32 rsvd3 : 16;

	u32 outer_dipv4_h : 16;
	u32 outer_sipv4_l : 16;

	u32 vni_h : 16;
	u32 outer_dipv4_l : 16;

	u32 rsvd4 : 16;
	u32 vni_l : 16;
#endif
};

struct hinic3_tcam_sec_key_ipv4_mem {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
    u32 rsvd2 : 16;
    u32 tunnel_type : 4;
    u32 rsvd1 : 2;
    u32 has_ip_flag : 1;
    u32 vlan_flag : 1;
    u32 rsvd0 : 8;

    u32 func_id : 15;
    u32 ip_type : 1;
	u32 vlan_pri : 3;
    u32 vlan_cfi : 1;
    u32 vlan_vid : 12;

    u32 dmac_h : 16;
    u32 dmac_m : 16;

    u32 dmac_l : 16;
    u32 smac_h : 16;

	u32 smac_m : 16;
    u32 smac_l : 16;

    u32 eth_type : 16;
    u32 tcp_flag : 8;
    u32 ip_proto : 8;

    u32 sipv4_h : 16;
    u32 sipv4_l : 16;

    u32 dipv4_h : 16;
    u32 dipv4_l : 16;

    u32 dport : 16;
    u32 sport : 16;

    u32 rsvd3;

    u32 rsvd5 : 14;
    u32 key_width : 2;
    u32 rsvd4 : 16;
#else
    u32 rsvd0 : 8;
    u32 vlan_flag : 1;
    u32 has_ip_flag : 1;
    u32 rsvd1 : 2;
    u32 tunnel_type : 4;
    u32 rsvd2 : 16;

    u32 vlan_vid : 12;
    u32 vlan_cfi : 1;
    u32 vlan_pri : 3;
    u32 ip_type : 1;
    u32 func_id : 15;

    u32 dmac_m : 16;
    u32 dmac_h : 16;

    u32 smac_h : 16;
    u32 dmac_l : 16;

    u32 smac_l : 16;
    u32 smac_m : 16;

    u32 ip_proto : 8;
    u32 tcp_flag : 8;
    u32 eth_type : 16;

    u32 sipv4_l : 16;
    u32 sipv4_h : 16;

    u32 dipv4_l : 16;
    u32 dipv4_h : 16;

    u32 sport : 16;
    u32 dport : 16;

    u32 rsvd3;

    u32 rsvd4 : 16;
    u32 key_width : 2;
    u32 rsdv5 : 14;
#endif
};

struct hinic3_tcam_sec_key_ipv6_mem {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd2 : 16;
	u32 tunnel_type : 4;
	u32 rsvd1 : 3;
	u32 vlan_flag : 1;
	u32 rsvd0 : 8;

	u32 func_id : 15;
	u32 ip_type : 1;
	u32 vlan_pri : 3;
	u32 vlan_cfi : 1;
	u32 vlan_vid : 12;

	u32 dmac_h : 16;
	u32 dmac_m : 16;

	u32 dmac_l : 16;
	u32 smac_h : 16;

	u32 smac_m : 16;
	u32 smac_l : 16;

	u32 eth_type : 16;
	u32 tcp_flag : 8;
	u32 ip_proto : 8;

	u32 sip0_h : 16;
	u32 sip0_l : 16;

	u32 sip1_h : 16;
	u32 sip1_l : 16;

	u32 sip2_h : 16;
	u32 sip2_l : 16;

	u32 sip3_h : 16;
	u32 sip3_l : 16;

	u32 dip0_h : 16;
	u32 dip0_l : 16;

	u32 dip1_h : 16;
	u32 dip1_l : 16;

	u32 dip2_h : 16;
	u32 dip2_l : 16;

	u32 dip3_h : 16;
	u32 dip3_l : 16;

	u32 dport : 16;
	u32 sport : 16;

	u32 rsvd[5];

	u32 rsvd3 : 14;
	u32 key_width : 2;
	u32 rsvd4 : 16;
#else
	u32 rsvd0 : 8;
	u32 vlan_flag : 1;
	u32 rsvd1 : 3;
	u32 tunnel_type: 4;
	u32 rsvd2 : 16;

	u32 vlan_vid : 12;
	u32 vlan_cfi : 1;
	u32 vlan_pri : 3;
	u32 ip_type : 1;
	u32 func_id : 15;

	u32 dmac_m : 16;
	u32 dmac_h : 16;

	u32 smac_h : 16;
	u32 dmac_l : 16;

	u32 smac_l : 16;
	u32 smac_m : 16;

	u32 ip_proto : 8;
	u32 tcp_flag : 8;
	u32 eth_type : 16;

	u32 sip0_l : 16;
	u32 sip0_h : 16;

	u32 sip1_l : 16;
	u32 sip1_h : 16;

	u32 sip2_l : 16;
	u32 sip2_h : 16;

	u32 sip3_l : 16;
	u32 sip3_h : 16;

	u32 dip0_l : 16;
	u32 dip0_h : 16;

	u32 dip1_l : 16;
	u32 dip1_h : 16;

	u32 dip2_l : 16;
	u32 dip2_h : 16;

	u32 dip3_l : 16;
	u32 dip3_h : 16;

	u32 sport : 16;
	u32 dport : 16;

	u32 rsvd[5];

	u32 rsvd3 : 16;
	u32 key_width : 2;
	u32 rsvd4 : 14;
#endif
};

struct hinic3_tcam_sec_key_ipv6_ipv4_mem {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd2 : 16;
	u32 tunnel_type : 4;
	u32 rsvd1 : 2;
	u32 inner_ip_type : 1;
	u32 vlan_flag : 1;
	u32 rsvd0 : 8;

	u32 func_id : 15;
	u32 outer_ip_type : 1;
	u32 vlan_pri : 3;
	u32 vlan_cfi : 1;
	u32 vlan_vid : 12;

	u32 dmac_h : 16;
	u32 dmac_m : 16;

	u32 dmac_l : 16;
	u32 smac_h : 16;

	u32 smac_m : 16;
	u32 smac_l : 16;

	u32 eth_type : 16;
	u32 outer_tcp_flag : 8;
	u32 outer_ip_proto : 8;

	u32 inner_sipv4_h : 16;
	u32 inner_sipv4_l : 16;

	u32 inner_dipv4_h : 16;
	u32 inner_dipv4_l : 16;

	u32 inner_dport : 16;
	u32 inner_sport : 16;

	u32 vni_h : 16;
	u32 vni_l : 16;

	u32 inner_tcp_flag : 8;
	u32 inner_ip_proto : 8;
	u32 rsvd3 : 16;

	u32 outer_sip0_h : 16;
	u32 outer_sip0_l : 16;

	u32 outer_sip1_h : 16;
	u32 outer_sip1_l : 16;

	u32 outer_sip2_h : 16;
	u32 outer_sip2_l : 16;

	u32 outer_sip3_h : 16;
	u32 outer_sip3_l : 16;

	u32 outer_dip0_h : 16;
	u32 outer_dip0_l : 16;

	u32 outer_dip1_h : 16;
	u32 outer_dip1_l : 16;

	u32 outer_dip2_h : 16;
	u32 outer_dip2_l : 16;

	u32 outer_dip3_h : 16;
	u32 outer_dip3_l : 16;

	u32 outer_dport : 16;
	u32 outer_sport : 16;

	u32 rsvd4 : 14;
	u32 key_width : 2;
	u32 rsvd5 : 16;
#else
	u32 rsvd0 : 8;
	u32 vlan_flag : 1;
	u32 inner_ip_type : 1;
	u32 rsvd1 : 2;
	u32 tunnel_type : 4;
	u32 rsvd2 : 16;

	u32 vlan_vid : 12;
	u32 vlan_cfi : 1;
	u32 vlan_pri : 3;
	u32 outer_ip_type : 1;
	u32 func_id : 15;

	u32 dmac_m : 16;
	u32 dmac_h : 16;

	u32 smac_h : 16;
	u32 dmac_l : 16;

	u32 smac_l : 16;
	u32 smac_m : 16;

	u32 outer_ip_proto : 8;
	u32 outer_tcp_flag : 8;
	u32 eth_type : 16;

	u32 inner_sipv4_l : 16;
	u32 inner_sipv4_h : 16;

	u32 inner_dipv4_l : 16;
	u32 inner_dipv4_h : 16;

	u32 inner_sport : 16;
	u32 inner_dport : 16;

	u32 vni_l : 16;
	u32 vni_h : 16;

	u32 rsvd3 : 16;
	u32 inner_ip_proto : 8;
	u32 inner_tcp_flag : 8;

	u32 outer_sip0_l : 16;
	u32 outer_sip0_h : 16;

	u32 outer_sip1_l : 16;
	u32 outer_sip1_h : 16;

	u32 outer_sip2_l : 16;
	u32 outer_sip2_h : 16;

	u32 outer_sip3_l : 16;
	u32 outer_sip3_h : 16;

	u32 outer_dip0_l : 16;
	u32 outer_dip0_h : 16;

	u32 outer_dip1_l : 16;
	u32 outer_dip1_h : 16;

	u32 outer_dip2_l : 16;
	u32 outer_dip2_h : 16;

	u32 outer_dip3_l : 16;
	u32 outer_dip3_h : 16;

	u32 outer_sport : 16;
	u32 outer_dport : 16;

	u32 rsvd5 : 16;
	u32 key_width : 2;
	u32 rsvd4 : 14;
#endif
};

struct hinic3_tcam_sec_key_ipv4_ipv6_mem {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd2 : 16;
	u32 tunnel_type : 4;
	u32 rsvd1 : 2;
	u32 inner_ip_type : 1;
	u32 vlan_flag : 1;
	u32 rsvd0 : 8;

	u32 func_id : 15;
	u32 outer_ip_type : 1;
	u32 vlan_pri : 3;
	u32 vlan_cfi : 1;
	u32 vlan_vid : 12;

	u32 dmac_h : 16;
	u32 dmac_m : 16;

	u32 dmac_l : 16;
	u32 smac_h : 16;

	u32 smac_m : 16;
	u32 smac_l : 16;

	u32 eth_type : 16;
	u32 outer_tcp_flag : 8;
	u32 outer_ip_proto : 8;

	u32 sipv4_h : 16;
	u32 sipv4_l : 16;

	u32 dipv4_h : 16;
	u32 dipv4_l : 16;

	u32 outer_dport : 16;
	u32 outer_sport : 16;

	u32 vni_h : 16;
	u32 vni_l : 16;

	u32 inner_tcp_flag : 8;
	u32 inner_ip_proto : 8;
	u32 rsvd3 : 16;

	u32 inner_sip0_h : 16;
	u32 inner_sip0_l : 16;

	u32 inner_sip1_h : 16;
	u32 inner_sip1_l : 16;

	u32 inner_sip2_h : 16;
	u32 inner_sip2_l : 16;

	u32 inner_sip3_h : 16;
	u32 inner_sip3_l : 16;

	u32 inner_dip0_h : 16;
	u32 inner_dip0_l : 16;

	u32 inner_dip1_h : 16;
	u32 inner_dip1_l : 16;

	u32 inner_dip2_h : 16;
	u32 inner_dip2_l : 16;

	u32 inner_dip3_h : 16;
	u32 inner_dip3_l : 16;

	u32 inner_dport : 16;
	u32 inner_sport : 16;

	u32 rsvd4 : 14;
	u32 key_width : 2;
	u32 rsvd5 : 16;
#else
	u32 rsvd0 : 8;
	u32 vlan_flag : 1;
	u32 inner_ip_type : 1;
	u32 rsvd1 : 2;
	u32 tunnel_type : 4;
	u32 rsvd2 : 16;

	u32 vlan_vid : 12;
	u32 vlan_cfi : 1;
	u32 vlan_pri : 3;

	u32 outer_ip_type : 1;
	u32 func_id : 15;

	u32 dmac_m : 16;
	u32 dmac_h : 16;

	u32 smac_h : 16;
	u32 dmac_l : 16;

	u32 smac_l : 16;
	u32 smac_m : 16;

	u32 outer_ip_proto : 8;
	u32 outer_tcp_flag : 8;
	u32 eth_type : 16;

	u32 sipv4_l : 16;
	u32 sipv4_h : 16;

	u32 dipv4_l : 16;
	u32 dipv4_h : 16;

	u32 outer_sport : 16;
	u32 outer_dport : 16;

	u32 vni_l : 16;
	u32 vni_h : 16;

	u32 rsvd3 : 16;
	u32 inner_ip_proto : 8;
	u32 inner_tcp_flag : 8;

	u32 inner_sip0_l : 16;
	u32 inner_sip0_h : 16;

	u32 inner_sip1_l : 16;
	u32 inner_sip1_h : 16;

	u32 inner_sip2_l : 16;
	u32 inner_sip2_h : 16;

	u32 inner_sip3_l : 16;
	u32 inner_sip3_h : 16;

	u32 inner_dip0_l : 16;
	u32 inner_dip0_h : 16;

	u32 inner_dip1_l : 16;
	u32 inner_dip1_h : 16;

	u32 inner_dip2_l : 16;
	u32 inner_dip2_h : 16;

	u32 inner_dip3_l : 16;
	u32 inner_dip3_h : 16;

	u32 inner_sport : 16;
	u32 inner_dport : 16;

	u32 rsvd5 : 16;
	u32 key_width : 2;
	u32 rsvd4 : 14;
#endif
};

struct hinic3_tcam_sec_key_ipv4_ipv4_mem {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd2 : 16;
	u32 tunnel_type : 4;
	u32 rsvd1 : 2;
	u32 inner_ip_type : 1;
	u32 vlan_flag : 1;
	u32 rsvd0 : 8;

	u32 func_id : 15;
	u32 outer_ip_type : 1;
	u32 vlan_pri : 3;
	u32 vlan_cfi : 1;
	u32 vlan_vid : 12;

	u32 dmac_h : 16;
	u32 dmac_m : 16;

	u32 dmac_l : 16;
	u32 smac_h : 16;

	u32 smac_m : 16;
	u32 smac_l : 16;

	u32 eth_type : 16;
	u32 outer_tcp_flag : 8;
	u32 outer_ip_proto : 8;

	u32 sipv4_h : 16;
	u32 sipv4_l : 16;

	u32 dipv4_h : 16;
	u32 dipv4_l : 16;

	u32 outer_dport : 16;
	u32 outer_sport : 16;

	u32 vni_h : 16;
	u32 vni_l : 16;

	u32 inner_tcp_flag : 8;
	u32 inner_ip_proto : 8;
	u32 rsvd6 : 16;

	u32 inner_sipv4_h : 16;
	u32 inner_sipv4_l : 16;

	u32 inner_dipv4_h : 16;
	u32 inner_dipv4_l : 16;

	u32 inner_dport : 16;
	u32 inner_sport : 16;

	u32 rsvd5[6];

	u32 rsdv8 : 14;
	u32 key_width : 2;
	u32 rsvd7 : 16;
#else
	u32 rsvd0 : 8;
	u32 vlan_flag : 1;
	u32 inner_ip_type : 1;
	u32 rsvd1 : 2;
	u32 tunnel_type : 4;
	u32 rsvd2 : 16;

	u32 vlan_vid : 12;
	u32 vlan_cfi : 1;
	u32 vlan_pri : 3;
	u32 outer_ip_type : 1;
	u32 func_id : 15;

	u32 dmac_m : 16;
	u32 dmac_h : 16;

	u32 smac_h : 16;
	u32 dmac_l : 16;

	u32 smac_l : 16;
	u32 smac_m : 16;

	u32 outer_ip_proto : 8;
	u32 outer_tcp_flag : 8;
	u32 eth_type : 16;

	u32 sipv4_l : 16;
	u32 sipv4_h : 16;

	u32 dipv4_l : 16;
	u32 dipv4_h : 16;

	u32 outer_sport : 16;
	u32 outer_dport : 16;

	u32 vni_l : 16;
	u32 vni_h : 16;

	u32 rsvd6 : 16;
	u32 inner_ip_proto : 8;
	u32 inner_tcp_flag : 8;

	u32 inner_sipv4_l : 16;
	u32 inner_sipv4_h : 16;

	u32 inner_dipv4_l : 16;
	u32 inner_dipv4_h : 16;

	u32 inner_sport : 16;
	u32 inner_dport : 16;

	u32 rsvd5[6];

	u32 rsvd7 : 16;
	u32 key_width : 2;
	u32 rsdv8 : 14;
#endif
};

struct hinic3_tcam_sec_key_ipv6_ipv6_mem
{
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd2 : 16;
	u32 tunnel_type : 4;
	u32 rsvd1 : 2;
	u32 inner_ip_type : 1;
	u32 vlan_flag : 1;
	u32 rsvd0 : 8;

	u32 func_id : 15;
	u32 outer_ip_type : 1;
	u32 vlan_pri : 3;
	u32 vlan_cfi: 1;
	u32 vlan_vid : 12;

	u32 outer_sip2_h : 16;
	u32 outer_sip2_l : 16;

	u32 outer_sip3_h : 16;
	u32 outer_sip3_l : 16;

	u32 outer_sport : 16;
	u32 outer_sip1_l : 16;

	u32 eth_type : 16;
	u32 outer_tcp_flag : 8;
	u32 outer_ip_proto : 8;

	u32 outer_dip2_h : 16;
	u32 outer_dip2_l : 16;

	u32 outer_dip3_h : 16;
	u32 outer_dip3_l : 16;

	u32 outer_dport : 16;
	u32 outer_dip1_l : 16;

	u32 vni_h : 16;
	u32 vni_l : 16;

	u32 inner_tcp_flag : 8;
	u32 inner_ip_proto : 8;
	u32 outer_dip1_h : 8;
	u32 outer_sip1_h : 8;

	u32 inner_sip0_h : 16;
	u32 inner_sip0_l : 16;

	u32 inner_sip1_h : 16;
	u32 inner_sip1_l : 16;

	u32 inner_sip2_h : 16;
	u32 inner_sip2_l : 16;

	u32 inner_sip3_h : 16;
	u32 inner_sip3_l : 16;

	u32 inner_dip0_h : 16;
	u32 inner_dip0_l : 16;

	u32 inner_dip1_h : 16;
	u32 inner_dip1_l : 16;

	u32 inner_dip2_h : 16;
	u32 inner_dip2_l : 16;

	u32 inner_dip3_h : 16;
	u32 inner_dip3_l : 16;

	u32 inner_dport : 16;
	u32 inner_sport : 16;

	u32 rsvd4 : 14;
	u32 key_width : 2;
	u32 rsvd3 : 16;
#else
	u32 rsvd0 : 8;
	u32 vlan_flag : 1;
	u32 inner_ip_type : 1;
	u32 rsvd1 : 2;
	u32 tunnel_type : 4;
	u32 rsvd2 : 16;

	u32 vlan_vid : 12;
	u32 vlan_cfi : 1;
	u32 vlan_pri : 3;
	u32 outer_ip_type : 1;
	u32 func_id : 15;

	u32 outer_sip2_l : 16;
	u32 outer_sip2_h : 16;

	u32 outer_sip3_l : 16;
	u32 outer_sip3_h : 16;

	u32 outer_sip1_l : 16;
	u32 outer_sport : 16;

	u32 outer_ip_proto : 8;
	u32 outer_tcp_flag : 8;
	u32 eth_type : 16;

	u32 outer_dip2_l : 16;
	u32 outer_dip2_h : 16;

	u32 outer_dip3_l : 16;
	u32 outer_dip3_h : 16;

	u32 outer_dip1_l : 16;
	u32 outer_dport : 16;

	u32 vni_l : 16;
	u32 vni_h : 16;

	u32 outer_sip1_h : 8;
	u32 outer_dip1_h : 8;
	u32 inner_ip_proto : 8;
	u32 inner_tcp_flag : 8;

	u32 inner_sip0_l : 16;
	u32 inner_sip0_h : 16;

	u32 inner_sip1_l : 16;
	u32 inner_sip1_h : 16;

	u32 inner_sip2_l : 16;
	u32 inner_sip2_h : 16;

	u32 inner_sip3_l : 16;
	u32 inner_sip3_h : 16;

	u32 inner_dip0_l : 16;
	u32 inner_dip0_h : 16;

	u32 inner_dip1_l : 16;
	u32 inner_dip1_h : 16;

	u32 inner_dip2_l : 16;
	u32 inner_dip2_h : 16;

	u32 inner_dip3_l : 16;
	u32 inner_dip3_h : 16;

	u32 inner_sport : 16;
	u32 inner_dport : 16;

	u32 rsvd3 : 16;
	u32 key_width : 2;
	u32 rsvd4 : 14;
#endif
};

struct hinic3_tcam_key_ipv6_mem_htn {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd0 : 16;
	u32 ip_proto : 8;
	u32 tunnel_type : 3;
	u32 function_id_h : 5;

	u32 function_id_l : 5;
	u32 ip_type : 2;
	u32 outer_ip_type : 1;
	u32 rsvd1 : 8;
	u32 sipv6_key0 : 16;

	u32 sipv6_key1 : 16;
	u32 sipv6_key2 : 16;

	u32 sipv6_key3 : 16;
	u32 sipv6_key4 : 16;

	u32 sipv6_key5 : 16;
	u32 sipv6_key6 : 16;

	u32 sipv6_key7 : 16;
	u32 dipv6_key0 : 16;

	u32 dipv6_key1 : 16;
	u32 dipv6_key2 : 16;

	u32 dipv6_key3 : 16;
	u32 dipv6_key4 : 16;

	u32 dipv6_key5 : 16;
	u32 dipv6_key6 : 16;

	u32 dipv6_key7 : 16;
	u32 sport : 16;

	u32 dport : 16;
	u32 rsvd2 : 16;
#else
	u32 function_id_h : 5;
	u32 tunnel_type : 3;
	u32 ip_proto : 8;
	u32 rsvd0 : 16;

	u32 sipv6_key0 : 16;
	u32 rsvd1 : 8;
	u32 outer_ip_type : 1;
	u32 ip_type : 2;
	u32 function_id_l : 5;

	u32 sipv6_key2 : 16;
	u32 sipv6_key1 : 16;

	u32 sipv6_key4 : 16;
	u32 sipv6_key3 : 16;

	u32 sipv6_key6 : 16;
	u32 sipv6_key5 : 16;

	u32 dipv6_key0 : 16;
	u32 sipv6_key7 : 16;

	u32 dipv6_key2 : 16;
	u32 dipv6_key1 : 16;

	u32 dipv6_key4 : 16;
	u32 dipv6_key3 : 16;

	u32 dipv6_key6 : 16;
	u32 dipv6_key5 : 16;

	u32 sport : 16;
	u32 dipv6_key7 : 16;

	u32 rsvd2 : 16;
	u32 dport : 16;
#endif
};

struct hinic3_tcam_key_vxlan_ipv6_mem_htn {
#if (RTE_BYTE_ORDER == RTE_BIG_ENDIAN)
	u32 rsvd0 : 16;
	u32 ip_proto : 8;
	u32 tunnel_type : 3;
	u32 function_id_h : 5;

	u32 function_id_l : 5;
	u32 ip_type : 2;
	u32 outer_ip_type : 1;
	u32 rsvd1 : 8;
	u32 outer_sipv4_h : 16;

	u32 outer_sipv4_l : 16;
	u32 outer_dipv4_h : 16;

	u32 outer_dipv4_l : 16;
	u32 rsvd2 : 8;
	u32 vni_h : 8;

	u32 vni_l : 16;
	u32 rsvd3 : 16;

	u32 rsvd4 : 16;
	u32 dipv6_key0 : 16;

	u32 dipv6_key1 : 16;
	u32 dipv6_key2 : 16;

	u32 dipv6_key3 : 16;
	u32 dipv6_key4 : 16;

	u32 dipv6_key5 : 16;
	u32 dipv6_key6 : 16;

	u32 dipv6_key7 : 16;
	u32 sport : 16;

	u32 dport : 16;
	u32 rsvd2 : 16;
#else
	u32 function_id_h : 5;
	u32 tunnel_type : 3;
	u32 ip_proto : 8;
	u32 rsvd0 : 16;

	u32 outer_sipv4_h : 16;
	u32 rsvd1 : 8;
	u32 outer_ip_type : 1;
	u32 ip_type : 2;
	u32 function_id_l : 5;

	u32 outer_dipv4_h : 16;
	u32 outer_sipv4_l : 16;

	u32 vni_h : 8;
	u32 rsvd2 : 8;
	u32 outer_dipv4_l : 16;

	u32 rsvd3 : 16;
	u32 vni_l : 16;

	u32 dipv6_key0 : 16;
	u32 rsvd4 : 16;

	u32 dipv6_key2 : 16;
	u32 dipv6_key1 : 16;

	u32 dipv6_key4 : 16;
	u32 dipv6_key3 : 16;

	u32 dipv6_key6 : 16;
	u32 dipv6_key5 : 16;

	u32 sport : 16;
	u32 dipv6_key7 : 16;

	u32 rsvd5 : 16;
	u32 dport : 16;
#endif
};

/*
 * TCAM key structure. The two unions indicate the key and mask respectively.
 * The TCAM key is consistent with the TCAM entry.
 */
struct hinic3_tcam_key {
	union {
		struct hinic3_tcam_key_mem key_info;
		struct hinic3_tcam_key_ipv6_mem key_info_ipv6;
		struct hinic3_tcam_key_vxlan_ipv6_mem key_info_vxlan_ipv6;
		struct hinic3_tcam_sec_key_ipv4_mem key_info_sec;
		struct hinic3_tcam_sec_key_ipv6_mem key_info_sec_ipv6;
		struct hinic3_tcam_sec_key_ipv6_ipv4_mem key_info_sec_ipv6_ipv4;
		struct hinic3_tcam_sec_key_ipv4_ipv6_mem key_info_sec_ipv4_ipv6;
		struct hinic3_tcam_sec_key_ipv4_ipv4_mem key_info_sec_ipv4_ipv4;
		struct hinic3_tcam_sec_key_ipv6_ipv6_mem key_info_sec_ipv6_ipv6;
		struct hinic3_tcam_key_mem_htn key_info_htn;
		struct hinic3_tcam_key_ipv6_mem_htn key_info_ipv6_htn;
		struct hinic3_tcam_key_vxlan_ipv6_mem_htn key_info_vxlan_ipv6_htn;
	};

	union {
		struct hinic3_tcam_key_mem key_mask;
		struct hinic3_tcam_key_ipv6_mem key_mask_ipv6;
		struct hinic3_tcam_key_vxlan_ipv6_mem key_mask_vxlan_ipv6;
		struct hinic3_tcam_sec_key_ipv4_mem key_mask_sec;
		struct hinic3_tcam_sec_key_ipv6_mem key_mask_sec_ipv6;
		struct hinic3_tcam_sec_key_ipv6_ipv4_mem key_mask_sec_ipv6_ipv4;
		struct hinic3_tcam_sec_key_ipv4_ipv6_mem key_mask_sec_ipv4_ipv6;
		struct hinic3_tcam_sec_key_ipv4_ipv4_mem key_mask_sec_ipv4_ipv4;
		struct hinic3_tcam_sec_key_ipv6_ipv6_mem key_mask_sec_ipv6_ipv6;
		struct hinic3_tcam_key_mem_htn key_mask_htn;
		struct hinic3_tcam_key_ipv6_mem_htn key_mask_ipv6_htn;
		struct hinic3_tcam_key_vxlan_ipv6_mem_htn key_mask_vxlan_ipv6_htn;
	};
};

struct hinic3_tcam_filter {
	TAILQ_ENTRY(hinic3_tcam_filter) entries;
	uint16_t dynamic_block_id;
	uint16_t index; /* tcam index */
	struct hinic3_tcam_key tcam_key;
	uint16_t queue; /* rx queue assigned to */
};

TAILQ_HEAD(hinic3_tcam_filter_list, hinic3_tcam_filter);

struct hinic3_tcam_dynamic_block {
	TAILQ_ENTRY(hinic3_tcam_dynamic_block) entries;
	u16 dynamic_block_id;
	u16 dynamic_index_cnt;
	u8 key_width;
	u8 dynamic_index[HINIC3_TCAM_DYNAMIC_BLOCK_SIZE];
};

TAILQ_HEAD(hinic3_tcam_dynamic_filter_list, hinic3_tcam_dynamic_block);

struct hinic3_tcam_dynamic_block_info {
	struct hinic3_tcam_dynamic_filter_list tcam_dynamic_list;
	u16 dynamic_block_cnt;
};

struct hinic3_sem_tcam_filter;
TAILQ_HEAD(hinic3_sem_tcam_filter_list, hinic3_sem_tcam_filter);

struct hinic3_tcam_info {
	struct hinic3_tcam_filter_list tcam_list;
	struct hinic3_tcam_dynamic_block_info tcam_dynamic_info;
	struct hinic3_sem_tcam_filter_list sem_tcam_list;
};

#define HINIC3_32_UPPER_16_BITS(n)   ((((n) >> 16)) & 0xffff)
#define HINIC3_32_LOWER_16_BITS(n)   ((n) & 0xffff)

#define HINIC3_ARP_RULE_NUM  3
#define HINIC3_RARP_RULE_NUM 1
#define HINIC3_SLOW_RULE_NUM 2
#define HINIC3_LLDP_RULE_NUM 2
#define HINIC3_CNM_RULE_NUM  1
#define HINIC3_ECP_RULE_NUM  2

#define RTE_ETHER_TYPE_CNM 0x22e7
#define RTE_ETHER_TYPE_ECP 0x8940

#ifndef HINIC3_QUEUE_MAX
#define HINIC3_QUEUE_MAX          64
#endif

/* 256-entry RSS indir table split into 8 groups; group0 for func RSS */
#define HINIC3_RSS_INDIR_GROUP_NUM	8
#define HINIC3_RSS_INDIR_GROUP_SIZE_PF	(HINIC3_RSS_INDIR_SIZE / HINIC3_RSS_INDIR_GROUP_NUM)
/* The actual size of VF RSS indir is 128 which should be considered under grouping conditions */
#define HINIC3_RSS_INDIR_SIZE_VF 128
#define HINIC3_RSS_INDIR_GROUP_SIZE_VF	(HINIC3_RSS_INDIR_SIZE_VF / HINIC3_RSS_INDIR_GROUP_NUM)

#define HINIC3_RSS_FUNC_GROUP_ID	0
#define HINIC3_FLOW_RSS_GROUP_MAX	(HINIC3_RSS_INDIR_GROUP_NUM - 1)

/* RSS template entry structure for managing RSS templates */
struct hinic3_rss_template_entry {
	TAILQ_ENTRY(hinic3_rss_template_entry) node;
	u64 types;
	u16 rss_group_id;		/* Indir group id: 1-7 for flow rss */
	u16 q_grp_id;					/* Queue group ID */
	u16 queue_num;					/* Number of queues */
	u16 queues[HINIC3_QUEUE_MAX];	/* Queue list */
	u16 ref_count;
};

/* RSS template list head */
TAILQ_HEAD(hinic3_rss_template_list, hinic3_rss_template_entry);

/* Maximum number of RSS templates per function */
#ifndef FUNC_MAX_DPDK_NUM
#define FUNC_MAX_DPDK_NUM 32
#endif

int hinic3_flow_add_del_fdir_filter(struct rte_eth_dev *dev,
				    struct hinic3_fdir_filter *fdir_filter,
				    bool add);
int hinic3_flow_add_del_ethertype_filter(struct rte_eth_dev *dev,
					 struct hinic3_ethertype_filter *ethertype_filter,
					 bool add);
void
hinic3_fdir_tcam_action_init(struct rte_eth_dev *dev,
			    const struct hinic3_fdir_filter *rule,
			    struct hinic3_tcam_cfg_rule *fdir_tcam_rule);
void
hinic3_fdir_tcam_info_htn_init(struct rte_eth_dev *dev, struct hinic3_fdir_filter *rule,
				    struct hinic3_tcam_key *tcam_key,
				    struct hinic3_tcam_cfg_rule *fdir_tcam_rule);
u16 hinic3_tcam_alloc_index(void *dev, u16 *block_id);
void hinic3_tcam_index_free(void *dev, u16 index, u16 block_id);
void tcam_key_calculate(struct hinic3_tcam_key *tcam_key, void *fdir_tcam_rule, u8 key_len);

void hinic3_free_fdir_filter(struct rte_eth_dev *dev);
int hinic3_enable_rxq_fdir_filter(struct rte_eth_dev *dev, u32 queue_id, u32 able);
int hinic3_flow_parse_attr(const struct rte_flow_attr *attr, struct rte_flow_error *error);

int hinic3_set_fdir_ethertype_filter(void *hwdev, u8 pkt_type, void *filter, u8 en);

int hinic3_flow_query_fdir_filter(struct rte_eth_dev *dev, struct hinic3_fdir_filter *fdir_filter,
				  __rte_unused u64 *hits, __rte_unused u64 *bytes_count);

struct hinic3_tcam_dynamic_block *
hinic3_alloc_dynamic_block_resource(struct hinic3_tcam_info *tcam_info,
				    u16 dynamic_block_id, u8 key_width, bool is_sec_fdir);

void hinic3_free_dynamic_block_resource(struct hinic3_tcam_info *tcam_info,
					struct hinic3_tcam_dynamic_block *dynamic_block_ptr);

#endif /**< _HINIC3_FDIR_H_ */
