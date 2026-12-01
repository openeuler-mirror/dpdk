/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2025-2026 Huawei Technologies Co., Ltd
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <rte_byteorder.h>
#include <rte_common.h>
#include <rte_ether.h>
#include <rte_ethdev.h>
#include <rte_flow.h>
#include <rte_ip.h>
#include <rte_malloc.h>

#include "base/hinic3_compat.h"
#include "base/hinic3_pmd_cmd.h"
#include "base/hinic3_pmd_hwdev.h"
#include "base/hinic3_pmd_hw_cfg.h"
#include "base/hinic3_pmd_nic_cfg.h"
#include "base/hinic3_pmd_hwif.h"
#include "hinic3_pmd_ethdev.h"
#include "hinic3_pmd_fdir.h"
#include "hinic3_pmd_flow_sec.h"
#include "hinic3_pmd_flow_sem.h"
#include "hinic3_pmd_flow.h"

#define HINIC3_UINT4_MAX 0xf

static u8
hinic3_fdir_ext_semantics_pkt_type(const struct hinic3_sec_fdir_filter *sec_fdir,
				   const struct hinic3_fdir_filter *fdir_ctrl)
{
	bool outer_ipv6 = fdir_ctrl->outer_ip_type == HINIC3_FDIR_IP_TYPE_IPV6;
	bool inner_ipv6 = sec_fdir->ip_type == HINIC3_FDIR_IP_TYPE_IPV6;

	if (fdir_ctrl->tunnel_type == HINIC3_FDIR_TUNNEL_MODE_NORMAL)
		return inner_ipv6 ? FDIR_EXT_PKT_IPV6 : FDIR_EXT_PKT_IPV4;

	if (outer_ipv6) {
		return inner_ipv6 ? FDIR_EXT_PKT_TUN_IPV6_IPV6 :
				    FDIR_EXT_PKT_TUN_IPV6_IPV4;
	}

	return inner_ipv6 ? FDIR_EXT_PKT_TUN_IPV4_IPV6 :
			    FDIR_EXT_PKT_TUN_IPV4_IPV4;
}

/*
 * L2 fields: the L2 is always the outer ETH of the packet. The inner L2 is
 * not supported and stays 0, as agreed with firmware; VLAN is supported on
 * the outer layer only.
 */
static void
hinic3_fdir_ext_semantics_fill_l2(struct fdir_ext_l2_flow *spec,
				  struct fdir_ext_l2_flow *mask,
				  const struct hinic3_sec_fdir_filter *sec_fdir)
{
	const struct rte_ether_addr *dmac, *smac, *dmac_mask, *smac_mask;

	dmac = &HINIC3_ETHER_HDR_DST_ADDR(&sec_fdir->ether_spec);
	smac = &HINIC3_ETHER_HDR_SRC_ADDR(&sec_fdir->ether_spec);
	dmac_mask = &HINIC3_ETHER_HDR_DST_ADDR(&sec_fdir->ether_mask);
	smac_mask = &HINIC3_ETHER_HDR_SRC_ADDR(&sec_fdir->ether_mask);

	rte_memcpy(spec->dst_mac, dmac->addr_bytes, RTE_ETHER_ADDR_LEN);
	rte_memcpy(spec->src_mac, smac->addr_bytes, RTE_ETHER_ADDR_LEN);
	rte_memcpy(mask->dst_mac, dmac_mask->addr_bytes, RTE_ETHER_ADDR_LEN);
	rte_memcpy(mask->src_mac, smac_mask->addr_bytes, RTE_ETHER_ADDR_LEN);

	spec->ether_type = sec_fdir->key_spec.ether_type;
	mask->ether_type = sec_fdir->key_mask.ether_type;
	spec->outer_vlan_tci = sec_fdir->vlan_tci_spec;
	mask->outer_vlan_tci = sec_fdir->vlan_tci_mask;

	/* inner ether_type/VLAN are not supported and stay 0 */
	spec->inner_vlan_tci = 0;
	mask->inner_vlan_tci = 0;
}

/*
 * L3 fields: a non-tunnel rule fills the main layer (key_spec.ipv4/ipv6); for
 * a tunnel rule outer takes the outer layer (key_spec.ipv4/ipv6) and inner
 * takes the inner layer (key_spec.inner_ipv4/inner_ipv6).
 * The sec parse requires the mask of tos/ttl/tc/hop_limits to be 0, so the
 * spec is filled with 0 as well.
 */
static void
hinic3_fdir_ext_semantics_fill_ip(struct fdir_ext_flow *spec,
				  struct fdir_ext_flow *mask,
				  const struct hinic3_fdir_rule_key *key_spec,
				  const struct hinic3_fdir_rule_key *key_mask,
				  bool inner,
				  bool ipv6,
				  u8 proto_spec,
				  u8 proto_mask)
{
	const struct rte_eth_ipv4_flow *v4_spec, *v4_mask;
	const struct rte_eth_ipv6_flow *v6_spec, *v6_mask;
	u32 i;

	if (ipv6) {
		v6_spec = inner ? &key_spec->inner_ipv6 : &key_spec->ipv6;
		v6_mask = inner ? &key_mask->inner_ipv6 : &key_mask->ipv6;

		for (i = 0; i < 4; i++) {
			spec->ipv6.src_ip[i] = v6_spec->src_ip[i];
			spec->ipv6.dst_ip[i] = v6_spec->dst_ip[i];
			mask->ipv6.src_ip[i] = v6_mask->src_ip[i];
			mask->ipv6.dst_ip[i] = v6_mask->dst_ip[i];
		}

		spec->ipv6.tc = 0;
		spec->ipv6.hop_limits = 0;
		mask->ipv6.tc = 0;
		mask->ipv6.hop_limits = 0;
		spec->ipv6.proto = proto_spec;
		mask->ipv6.proto = proto_mask;
		return;
	}

	v4_spec = inner ? &key_spec->inner_ipv4 : &key_spec->ipv4;
	v4_mask = inner ? &key_mask->inner_ipv4 : &key_mask->ipv4;

	spec->ipv4.src_ip = v4_spec->src_ip;
	spec->ipv4.dst_ip = v4_spec->dst_ip;
	mask->ipv4.src_ip = v4_mask->src_ip;
	mask->ipv4.dst_ip = v4_mask->dst_ip;

	spec->ipv4.tos = 0;
	spec->ipv4.ttl = 0;
	mask->ipv4.tos = 0;
	mask->ipv4.ttl = 0;
	spec->ipv4.proto = proto_spec;
	mask->ipv4.proto = proto_mask;
}

static void
hinic3_fdir_ext_semantics_fill_l4(struct fdir_ext_l4_flow *spec,
				  struct fdir_ext_l4_flow *mask,
				  u16 sport,
				  u16 dport,
				  u8 tcp_flag,
				  u16 sport_mask,
				  u16 dport_mask,
				  u8 tcp_flag_mask)
{
	spec->src_port = sport;
	spec->dst_port = dport;
	spec->tcp_flag = tcp_flag;
	spec->verify_tag = 0;

	mask->src_port = sport_mask;
	mask->dst_port = dport_mask;
	mask->tcp_flag = tcp_flag_mask;
	mask->verify_tag = 0;
}

void
hinic3_fdir_ext_semantics_build_rule(const struct hinic3_sec_fdir_filter *sec_fdir,
				     const struct hinic3_fdir_filter *fdir_ctrl,
				     struct fdir_ext_rule *rule)
{
	bool is_tunnel = fdir_ctrl->tunnel_type != HINIC3_FDIR_TUNNEL_MODE_NORMAL;
	bool inner_ipv6 = sec_fdir->ip_type == HINIC3_FDIR_IP_TYPE_IPV6;
	bool outer_ipv6 = fdir_ctrl->outer_ip_type == HINIC3_FDIR_IP_TYPE_IPV6;

	memset(rule, 0, sizeof(*rule));

	/* port/port_mask (the former ER) is a device attribute, filled by the install path */
	rule->pkt_type = hinic3_fdir_ext_semantics_pkt_type(sec_fdir, fdir_ctrl);

	hinic3_fdir_ext_semantics_fill_l2(&rule->spec.outer.l2,
					  &rule->mask.outer.l2, sec_fdir);

	/* tunnel_type is always sent with a full 4-bit mask */
	rule->spec.tunnel.tunnel_type = fdir_ctrl->tunnel_type;
	rule->mask.tunnel.tunnel_type = HINIC3_UINT4_MAX;

	if (fdir_ctrl->tunnel_type == HINIC3_FDIR_TUNNEL_MODE_VXLAN ||
	    fdir_ctrl->tunnel_type == HINIC3_FDIR_TUNNEL_MODE_GPE ||
	    fdir_ctrl->tunnel_type == HINIC3_FDIR_TUNNEL_MODE_GENEVE) {
		rule->spec.tunnel.tunnel_id = sec_fdir->key_spec.tunnel.tunnel_id;
		rule->mask.tunnel.tunnel_id = sec_fdir->key_mask.tunnel.tunnel_id;
	}

	if (!is_tunnel) {
		/* Non-tunnel rule: the main layer is the packet itself, inner stays 0 */
		hinic3_fdir_ext_semantics_fill_ip(&rule->spec.outer,
						  &rule->mask.outer,
						  &sec_fdir->key_spec,
						  &sec_fdir->key_mask,
						  false, inner_ipv6,
						  sec_fdir->key_spec.proto,
						  sec_fdir->key_mask.proto);

		hinic3_fdir_ext_semantics_fill_l4(&rule->spec.outer.l4,
						  &rule->mask.outer.l4,
						  sec_fdir->key_spec.src_port,
						  sec_fdir->key_spec.dst_port,
						  sec_fdir->tcp_flags_spec,
						  sec_fdir->key_mask.src_port,
						  sec_fdir->key_mask.dst_port,
						  sec_fdir->tcp_flags_mask);
		return;
	}

	/* Tunnel rule: outer describes the outer layer, inner the inner layer */
	hinic3_fdir_ext_semantics_fill_ip(&rule->spec.outer,
					  &rule->mask.outer,
					  &sec_fdir->key_spec,
					  &sec_fdir->key_mask,
					  false, outer_ipv6,
					  sec_fdir->outer_proto_spec,
					  sec_fdir->outer_proto_mask);

	hinic3_fdir_ext_semantics_fill_l4(&rule->spec.outer.l4,
					  &rule->mask.outer.l4,
					  sec_fdir->outer_sport_spec,
					  sec_fdir->outer_dport_spec, 0,
					  sec_fdir->outer_sport_mask,
					  sec_fdir->outer_dport_mask, 0);

	hinic3_fdir_ext_semantics_fill_ip(&rule->spec.inner,
					  &rule->mask.inner,
					  &sec_fdir->key_spec,
					  &sec_fdir->key_mask,
					  true, inner_ipv6,
					  sec_fdir->key_spec.proto,
					  sec_fdir->key_mask.proto);

	hinic3_fdir_ext_semantics_fill_l4(&rule->spec.inner.l4,
					  &rule->mask.inner.l4,
					  sec_fdir->key_spec.src_port,
					  sec_fdir->key_spec.dst_port,
					  sec_fdir->tcp_flags_spec,
					  sec_fdir->key_mask.src_port,
					  sec_fdir->key_mask.dst_port,
					  sec_fdir->tcp_flags_mask);
}

static int
hinic3_fdir_sem_send_cmd(void *hwdev,
			 struct nic_cmd_fdir_ext_sem *cmd_buf,
			 u16 *out_size)
{
	return l2nic_msg_to_mgmt_sync(hwdev, HINIC3_NIC_CMD_FDIR_EXT_SP560,
				      cmd_buf, sizeof(*cmd_buf),
				      cmd_buf, out_size);
}

static int
hinic3_fdir_add_sem_rule(void *hwdev,
			 struct fdir_ext_rule *rule,
			 struct hinic3_tcam_action *data,
			 u32 *index)
{
	struct nic_cmd_fdir_ext_sem cmd_buf = { 0 };
	u16 out_size = sizeof(cmd_buf);
	int err;

	if (hwdev == NULL || rule == NULL || data == NULL || index == NULL)
		return -EINVAL;

	cmd_buf.op_code = TCAM_EXTEND_OPCODE_ADD_RULE;
	cmd_buf.data.tcam_add.rule.rule = *rule;
	cmd_buf.data.tcam_add.action = *data;

	err = hinic3_fdir_sem_send_cmd(hwdev, &cmd_buf, &out_size);
	if (err || cmd_buf.msg_head.status || !out_size) {
		PMD_DRV_LOG(ERR,
			    "Add sem tcam rule failed, err: %d, status: 0x%x, out size: 0x%x",
			    err, cmd_buf.msg_head.status, out_size);
		return -EIO;
	}

	*index = cmd_buf.data.tcam_add.index;
	if (*index >= HINIC3_LCAM_MGR_SLOT_NUM) {
		PMD_DRV_LOG(ERR, "Add sem tcam rule returned invalid index: %u",
			    *index);
		return -EIO;
	}

	PMD_DRV_LOG(INFO, "Add sem tcam rule succeed, index: %u", *index);

	return 0;
}

static int
hinic3_fdir_del_sem_tcam_rule(void *hwdev, u32 index)
{
	struct nic_cmd_fdir_ext_sem cmd_buf = { 0 };
	struct nic_cmd_fdir_del_rule tcam_cmd = { 0 };
	u16 out_size = sizeof(cmd_buf);
	int err;

	if (!hwdev)
		return -EINVAL;

	if (index >= HINIC3_LCAM_MGR_SLOT_NUM) {
		PMD_DRV_LOG(ERR, "Sem tcam rule index to del is invalid: %u", index);
		return -EINVAL;
	}

	tcam_cmd.index = index;

	cmd_buf.op_code = TCAM_EXTEND_OPCODE_DEL_RULES;
	cmd_buf.data.tcam_del = tcam_cmd;

	err = hinic3_fdir_sem_send_cmd(hwdev, &cmd_buf, &out_size);
	if (err || cmd_buf.msg_head.status || !out_size) {
		PMD_DRV_LOG(ERR,
			    "Del sem tcam rule failed, err: %d, status: 0x%x, out size: 0x%x",
			    err, cmd_buf.msg_head.status, out_size);
		return -EIO;
	}

	PMD_DRV_LOG(INFO, "Del sem tcam rule succeed, index: %u", index);

	return 0;
}

int
hinic3_fdir_flush_sem_tcam_rule(void *hwdev)
{
	struct nic_cmd_fdir_ext_sem cmd_buf = { 0 };
	struct hinic3_flush_tcam_rules tcam_flush = { 0 };
	u16 out_size = sizeof(cmd_buf);
	int err;

	if (!hwdev)
		return -EINVAL;

	tcam_flush.func_id = hinic3_global_func_id(hwdev);

	rte_memcpy(&cmd_buf.data.tcam_flush, &tcam_flush, sizeof(tcam_flush));
	cmd_buf.op_code = HINIC3_FDIR_SEM_OPCODE_FLUSH;

	err = hinic3_fdir_sem_send_cmd(hwdev, &cmd_buf, &out_size);
	if (err || !out_size || cmd_buf.msg_head.status) {
		PMD_DRV_LOG(ERR,
			    "Flush sem tcam fdir rules failed, err: %d, status: 0x%x, out size: 0x%x",
			    err, cmd_buf.msg_head.status, out_size);
		err = -EIO;
	}

	return err;
}

/*
 * A semantic rule only needs the action semantics itself: queueing is handled
 * by the MPU according to rq, drop goes through the DROP action, and RSS is
 * described by the template id, the RSS type and the level.
 */
static void
hinic3_fdir_tcam_action_init_sem(struct hinic3_fdir_filter *rule,
				 struct hinic3_tcam_action *action)
{
	memset(action, 0, sizeof(*action));
	action->action = NIC_FDIR_ACTION_RQ;
	action->action_q.rq = rule->rq_index;

	switch (rule->action) {
	case RTE_FLOW_ACTION_TYPE_QUEUE:
		break;
	case RTE_FLOW_ACTION_TYPE_DROP:
		action->action = NIC_FDIR_ACTION_DROP;
		break;
	case RTE_FLOW_ACTION_TYPE_RSS:
		action->action = NIC_FDIR_ACTION_RSS;
		action->action_rss.temp_id = rule->q_grp_id;
		action->action_rss.rss_type = rule->rss_type;
		action->action_rss.rss_level = rule->level;
		break;
	default:
		break;
	}
}

int
hinic3_flow_add_del_sem_fdir_filter(struct rte_eth_dev *dev,
				    struct hinic3_sec_fdir_filter *sec_fdir_filter,
				    struct hinic3_fdir_filter *fdir_ctrl,
				    bool add)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_tcam_info *tcam_info = &nic_dev->tcam;
	struct hinic3_sem_tcam_filter *sem_filter = NULL;
	struct hinic3_sem_tcam_filter *it;
	struct fdir_ext_rule rule;
	struct hinic3_tcam_action tcam_action = { 0 };
	u32 index;
	int ret;

	if (add) {
		hinic3_fdir_ext_semantics_build_rule(sec_fdir_filter,
						     fdir_ctrl, &rule);

		/* port is the former ER (er_id), 4 bits are valid; port_mask matches all */
		rule.port = nic_dev->hwdev->cfg_mgmt->svc_cap.er_id &
			    HINIC3_UINT4_MAX;
		rule.port_mask = HINIC3_UINT4_MAX;

		TAILQ_FOREACH(it, &tcam_info->sem_tcam_list, entries) {
			if (!memcmp(&it->rule, &rule, sizeof(rule))) {
				PMD_DRV_LOG(ERR, "Sem fdir filter exists.");
				return -EEXIST;
			}
		}

		if (nic_dev->tcam_rule_nums >=
		    HINIC3_LCAM_MGR_SLOT_NUM_PER_FUNC) {
			PMD_DRV_LOG(ERR,
				    "Sem fdir tcam rules exceed limit, rules_nums: %u",
				    nic_dev->tcam_rule_nums);
			return -ENOSPC;
		}
		hinic3_fdir_tcam_action_init_sem(fdir_ctrl, &tcam_action);

		/* Allocate the bookkeeping node first to avoid a rollback after a successful add */
		sem_filter = rte_zmalloc(NULL, sizeof(*sem_filter), 0);
		if (sem_filter == NULL)
			return -ENOMEM;

		ret = hinic3_fdir_add_sem_rule(nic_dev->hwdev, &rule,
					       &tcam_action, &index);
		if (ret) {
			PMD_DRV_LOG(ERR, "Add sem fdir filter failed!");
			rte_free(sem_filter);
			return ret;
		}

		if (!(nic_dev->ethertype_rule_nums + nic_dev->tcam_rule_nums)) {
			/* Semantic rules still reuse the SP620 legacy TCAM enable command */
			ret = hinic3_set_fdir_tcam_rule_filter(nic_dev->hwdev,
							       true);
			if (ret) {
				(void)hinic3_fdir_del_sem_tcam_rule(
					nic_dev->hwdev, index);
				rte_free(sem_filter);
				return ret;
			}
		}

		sem_filter->rule = rule;
		sem_filter->action = tcam_action;
		sem_filter->index = index;
		TAILQ_INSERT_TAIL(&tcam_info->sem_tcam_list, sem_filter, entries);

		fdir_ctrl->tcam_index = (int)index;
		nic_dev->tcam_rule_nums++;

		PMD_DRV_LOG(INFO, "Add sem fdir filter succeed, function_id: 0x%x, "
			    "index: %u, tcam_rule_nums: %d",
			    hinic3_global_func_id(nic_dev->hwdev), index,
			    nic_dev->tcam_rule_nums);
	} else {
		index = (u32)fdir_ctrl->tcam_index;
		TAILQ_FOREACH(it, &tcam_info->sem_tcam_list, entries) {
			if (it->index == index)
				break;
		}

		if (it == NULL) {
			PMD_DRV_LOG(ERR, "Sem fdir filter index %u is not tracked.",
				    index);
			return -ENOENT;
		}

		ret = hinic3_fdir_del_sem_tcam_rule(nic_dev->hwdev, index);
		if (ret) {
			PMD_DRV_LOG(ERR, "Del sem fdir filter failed!");
			return ret;
		}

		TAILQ_REMOVE(&tcam_info->sem_tcam_list, it, entries);
		rte_free(it);

		nic_dev->tcam_rule_nums--;
		fdir_ctrl->tcam_index = -1;

		if (!(nic_dev->ethertype_rule_nums + nic_dev->tcam_rule_nums))
			(void)hinic3_set_fdir_tcam_rule_filter(nic_dev->hwdev, false);

		PMD_DRV_LOG(INFO, "Del sem fdir filter succeed, function_id: 0x%x, "
			    "index: %u, tcam_rule_nums: %d",
			    hinic3_global_func_id(nic_dev->hwdev), index,
			    nic_dev->tcam_rule_nums);
	}

	return 0;
}

