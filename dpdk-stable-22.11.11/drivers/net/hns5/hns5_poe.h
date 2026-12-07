/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026-2027 Huawei Technologies Co., Ltd
 */

#ifndef _HNS5_POE_H_
#define _HNS5_POE_H_

#include <stdint.h>
#include <stdbool.h>

#include <rte_ethdev.h>

#include "ndrv_poe_pf_api.h"
#include "ndrv_poe_vf_api.h"

#include "hns5_eth.h"

#define HNS5_ETH_GROUP_MAX         23
#define HNS5_POE_ORDER_TMOUT_TIME  3000
#define HNS5_POE_CPU_GROUP_MAX_NUM 24  // usable CPU groups 0..23 (24..31 forbidden)
#define HNS5_POE_ACC_GROUP_MAX_NUM 18  // usable ACC groups 32..49 (50..63 forbidden)
#define HNS5_POE_BP_GROUP_MAX_NUM  16

#define HNS5_POE_CPU_GRP_QUE_NUM   8
#define HNS5_POE_TH_TPMLTE_ID      0

#define HNS5_POE_BP_TH_MAX         0xFFFFFFU   // bp watermark upper bound (24bit field)
#define HNS5_POE_BP_SLOT_INVALID   0xFFU       // priv->bp_grp holds no slot

/*
 * POE group plan (platform spec) -- single source of truth, 32 physical
 * groups per side:
 *   - CPU side: groups 0..31, 8 queues each. A virtual group bound to a
 *     logical CPU must be numbered from 0. The packet path (share_group)
 *     lives here, but group 1 belongs to the kernel's SSH path and groups
 *     24..31 must not be used, so share_group is valid in 0..23 minus
 *     {1, 12}. Group 12 is the SEC completion group reserved by
 *     crypto/hns5.
 *   - ACC side: groups 32..63, 4 queues each. A virtual group bound to an
 *     accelerator must be numbered from 32, and groups 50..63 must not be
 *     used, so the SEC engine may only use 32..49 -- enforced against the
 *     BSP-reported window in crypto/hns5 (hns5_sec_platform.c).
 * Both packet-path entry points (devargs parser and POE init) go through
 * hns5_poe_check_cpu_group(), so the two checks cannot drift apart.
 */
#define HNS5_POE_GRP_KERNEL_SSH          1U
#define HNS5_POE_SEC_RESERVED_GRP        12U

/**
 * @brief Reject a POE group the packet path must not bind, logging the reason
 *        so every entry point applies the same policy
 * @return 0 if usable, -EINVAL otherwise
 */
int hns5_poe_check_cpu_group(struct rte_eth_dev *dev, uint32_t group);

int hns5_eth_poe_init(struct rte_eth_dev *dev);
/**
 * @brief Init poe HW groups and their queues during the first RX queue setup
 * @attention The group bp threshold is the aggregate of every queue's rxd;
 *            each later queue setup only refreshes that aggregate.
 *            Not concurrent-safe but reentrant; no duplicate init internally
 */
int hns5_eth_rx_queue_setup_poe(struct rte_eth_dev *dev,
    struct hns5_eth_rx_queue *rxq);

/**
 * @brief Recompute the group bp threshold as the sum of all configured RX
 *        queues' rxd, and apply it to the POE group
 * @return 0 on success, negative on failure
 */
int hns5_poe_group_bp_th_update(struct rte_eth_dev *dev);

/** @brief Enable/disable the POE queue input of one RX queue
 *  @param rxq RX queue; enable true-enable, false-disable
 *  @return 0 on success, negative on failure */
int hns5_poe_rxq_enable(struct hns5_eth_rx_queue *rxq, bool enable);

/** @brief Apply this queue's own rxd as its POE queue watermark
 *  @param dev ethdev; rxq RX queue */
void hns5_poe_rxq_bp_quota_apply(struct rte_eth_dev *dev, struct hns5_eth_rx_queue *rxq);

/** @brief Toggle forwarding on the fw_tnl of one RX queue
 *  @param dev ethdev; rxq RX queue; drop true-discard all, false-restore rxd cap
 *  @note Used while a queue is stopped so flow-table hits are not left queued. */
void hns5_poe_rxq_fw_tnl_drop_set(struct rte_eth_dev *dev,
    struct hns5_eth_rx_queue *rxq, bool drop);

/* per-queue RX watermark: claim/release the poe->ppe bp slot around dev life cycle */
int hns5_poe_bp_grp_claim(struct rte_eth_dev *dev);
int hns5_poe_bp_grp_release(struct rte_eth_dev *dev);

#endif /* _HNS5_POE_H_ */
