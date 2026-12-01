/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2025-2026 Huawei Technologies Co., Ltd
 */

#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <rte_eal.h>
#include <rte_pci.h>
#include <rte_bus_pci.h>
#include <rte_kvargs.h>
#include <rte_dev.h>
#include <rte_mbuf.h>
#include <rte_malloc.h>
#include <rte_mempool.h>
#include <rte_errno.h>
#include <rte_cpuflags.h>
#include <rte_ether.h>
#include <rte_interrupts.h>
#include <rte_ring.h>
#include <rte_cycles.h>
#include <rte_thash.h>
#include <rte_ip.h>
#include <rte_hash_crc.h>
#include <rte_version.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <rte_eal.h>

#include "base/hinic3_compat.h"
#include "base/hinic3_pmd_csr.h"
#include "base/hinic3_pmd_wq.h"
#include "base/hinic3_pmd_eqs.h"
#include "base/hinic3_pmd_cmd.h"
#include "base/hinic3_pmd_cmdq.h"
#include "base/hinic3_pmd_hwdev.h"
#include "base/hinic3_pmd_hwif.h"
#include "base/hinic3_pmd_hw_cfg.h"
#include "base/hinic3_pmd_hw_comm.h"
#include "base/hinic3_pmd_mbox.h"
#include "base/hinic3_pmd_nic_event.h"
#include "base/hinic3_pmd_nic_cfg.h"
#include "mml/hinic3_pmd_mml_lib.h"
#include "stn/hinic3_stn_cmdq.h"
#include "htn/hinic3_htn_cmdq.h"
#include "hinic3_pmd_nic_io.h"
#include "hinic3_pmd_flow.h"
#include "hinic3_pmd_flow_sem.h"
#include "hinic3_pmd_tx.h"
#include "hinic3_pmd_rx.h"
#include "hinic3_pmd_ethdev.h"
#include "hinic3_pmd_dcb.h"
#include "hinic3_pmd_tm.h"
#include "hinic3_pmd_hairpin.h"
#include "hinic3_pmd_bifur.h"
#include "hinic3_pmd_ipsec.h"

#define HINIC3_MIN_RX_BUF_SIZE		1024

#define HINIC3_DEFAULT_BURST_SIZE	32
#define HINIC3_DEFAULT_NB_QUEUES	1
#define HINIC3_DEFAULT_RING_SIZE	1024
#define HINIC3_MAX_LRO_SIZE		65536

#define HINIC3_RX_EMPTY_THRESHOLD 3
#define HINIC3_DEFAULT_TX_FREE_LOOP   1000

#define HINIC3_DEFAULT_RX_FREE_THRESH	32
#define HINIC3_COMPACT_RX_FREE_THRESH	64
#define HINIC3_DEFAULT_TX_FREE_THRESH	32

#define HINIC3_RX_WAIT_CYCLE_THRESH	150
#define HINIC3_DEFAULT_COS_MASK		0x7
#define HINIC3_DEFAULT_COS_MASK_BITMAP	0xff
#define HINIC3_FEC_CAPA_NUM_PER_SPEED	1

/*
 * Vlan_id is a 12 bit number. The VFTA array is actually a 4096 bit array,
 * 128 of 32bit elements. 2^5 = 32. The val of lower 5 bits specifies the bit
 * in the 32bit element. The higher 7 bit val specifies VFTA array index.
 */
#define HINIC3_VFTA_BIT(vlan_id)    (1 << ((vlan_id) & 0x1F))
#define HINIC3_VFTA_IDX(vlan_id)    ((vlan_id) >> 5)

#define HINIC3_LRO_DEFAULT_TIME_LIMIT			16
#define HINIC3_LRO_UNIT_WQE_SIZE			1024 /* Bytes */

#ifdef DPDK_21_11
#define HINIC3_MAX_RX_PKT_LEN(rxmod) ((rxmod).mtu)
#else
#define HINIC3_MAX_RX_PKT_LEN(rxmod) ((rxmod).max_rx_pkt_len)
#endif
/* Driver-specific log messages type */
int hinic3_logtype;

/**
 * Rate-limited driver log.
 *
 * Emits at most one message per @p interval_tsc cycles for all callers that
 * share @p last_tsc. The emitted line carries the driver name prefix and a
 * trailing newline, consistent with PMD_DRV_LOG(). The level check happens
 * before the rate-limit accounting, so disabled levels cost almost nothing.
 */
void hinic3_log_limited(uint32_t level, uint64_t *last_tsc,
			uint64_t interval_tsc, const char *fmt, ...)
{
	va_list ap;
	uint64_t now;

	if ((int)level > rte_log_get_level((uint32_t)hinic3_logtype))
		return;

	now = rte_get_tsc_cycles();
	if (now - *last_tsc < interval_tsc)
		return;
	*last_tsc = now;

	va_start(ap, fmt);
	rte_vlog(level, (uint32_t)hinic3_logtype, fmt, ap);
	va_end(ap);
}

enum hinic3_rx_mod {
	HINIC3_RX_MODE_UC = 1 << 0,
	HINIC3_RX_MODE_MC = 1 << 1,
	HINIC3_RX_MODE_BC = 1 << 2,
	HINIC3_RX_MODE_MC_ALL = 1 << 3,
	HINIC3_RX_MODE_PROMISC = 1 << 4,
};

#define HINIC3_DEFAULT_RX_MODE	(HINIC3_RX_MODE_UC | HINIC3_RX_MODE_MC | \
				HINIC3_RX_MODE_BC)

static const struct rte_pci_id pci_id_hinic3_map[] = {
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI, HINIC3_DEV_ID_SP620)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI, HINIC3_DEV_ID_VF_SP620)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI, HINIC3_DEV_ID_SP920)},

	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI, HINIC3_DEV_ID_SP560)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI, HINIC3_DEV_ID_VF_SP560)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI, HINIC3_DEV_ID_HYPER_VF_SP560)},

	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP1, HINIC3_DEV_ID_SP620)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP1, HINIC3_DEV_ID_VF_SP620)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP1, HINIC3_DEV_ID_SP920)},

	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP2, HINIC3_DEV_ID_BP2_620)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP2, HINIC3_DEV_ID_VF_BP2_620)},

	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP3, HINIC3_DEV_ID_BP3_620)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP3, HINIC3_DEV_ID_VF_BP3_620)},

	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP4, HINIC3_DEV_ID_BP4_230)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_BP4, HINIC3_DEV_ID_VF_BP4_230)},

	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI,  HINIC3_DEV_ID_SP230)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI,  HINIC3_DEV_ID_VF_SP230)},
	{RTE_PCI_DEVICE(PCI_VENDOR_ID_HUAWEI,  HINIC3_DEV_ID_VF_SP230_OLD)},

	{.vendor_id = 0},
};

struct hinic3_xstats_name_off {
	char name[RTE_ETH_XSTATS_NAME_SIZE];
	u32  offset;
};

#define HINIC3_CIR_DROP_STAT(_stat_item) { \
	.name = #_stat_item, \
	.offset = offsetof(struct hinic3_cir_drop, _stat_item) \
}

#define HINIC3_FUNC_STAT(_stat_item) {	\
	.name = #_stat_item, \
	.offset = offsetof(struct hinic3_vport_stats, _stat_item) \
}

#define HINIC3_PORT_STAT(_stat_item) { \
	.name = #_stat_item, \
	.offset = offsetof(struct mag_phy_port_stats, _stat_item) \
}

static struct hinic3_xstats_name_off hinic3_cir_drop_stats_strings[] = {
	HINIC3_CIR_DROP_STAT(rx_discard_phy),
};

#define HINIC3_CIR_DROP_XSTATS_NUM (sizeof(hinic3_cir_drop_stats_strings) / \
		sizeof(hinic3_cir_drop_stats_strings[0]))

static const struct hinic3_xstats_name_off hinic3_vport_stats_strings[] = {
	HINIC3_FUNC_STAT(tx_unicast_pkts_vport),
	HINIC3_FUNC_STAT(tx_unicast_bytes_vport),
	HINIC3_FUNC_STAT(tx_multicast_pkts_vport),
	HINIC3_FUNC_STAT(tx_multicast_bytes_vport),
	HINIC3_FUNC_STAT(tx_broadcast_pkts_vport),
	HINIC3_FUNC_STAT(tx_broadcast_bytes_vport),

	HINIC3_FUNC_STAT(rx_unicast_pkts_vport),
	HINIC3_FUNC_STAT(rx_unicast_bytes_vport),
	HINIC3_FUNC_STAT(rx_multicast_pkts_vport),
	HINIC3_FUNC_STAT(rx_multicast_bytes_vport),
	HINIC3_FUNC_STAT(rx_broadcast_pkts_vport),
	HINIC3_FUNC_STAT(rx_broadcast_bytes_vport),

	HINIC3_FUNC_STAT(tx_discard_vport),
	HINIC3_FUNC_STAT(rx_discard_vport),
	HINIC3_FUNC_STAT(tx_err_vport),
	HINIC3_FUNC_STAT(rx_err_vport),
	HINIC3_FUNC_STAT(rx_mtu_err_vport),
	HINIC3_FUNC_STAT(rx_out_of_buffer),
};

#define HINIC3_VPORT_XSTATS_NUM (sizeof(hinic3_vport_stats_strings) / \
		sizeof(hinic3_vport_stats_strings[0]))

static const struct hinic3_xstats_name_off hinic3_phyport_stats_strings[] = {
	HINIC3_PORT_STAT(mac_tx_fragment_pkt_num),
	HINIC3_PORT_STAT(mac_tx_undersize_pkt_num),
	HINIC3_PORT_STAT(mac_tx_undermin_pkt_num),
	HINIC3_PORT_STAT(mac_tx_64_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_65_127_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_128_255_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_256_511_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_512_1023_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_1024_1518_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_1519_2047_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_2048_4095_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_4096_8191_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_8192_9216_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_9217_12287_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_12288_16383_oct_pkt_num),
	HINIC3_PORT_STAT(mac_tx_1519_max_bad_pkt_num),
	HINIC3_PORT_STAT(mac_tx_1519_max_good_pkt_num),
	HINIC3_PORT_STAT(mac_tx_oversize_pkt_num),
	HINIC3_PORT_STAT(mac_tx_jabber_pkt_num),
	HINIC3_PORT_STAT(mac_tx_bad_pkt_num),
	HINIC3_PORT_STAT(mac_tx_bad_oct_num),
	HINIC3_PORT_STAT(mac_tx_good_pkt_num),
	HINIC3_PORT_STAT(mac_tx_good_oct_num),
	HINIC3_PORT_STAT(mac_tx_total_pkt_num),
	HINIC3_PORT_STAT(mac_tx_total_oct_num),
	HINIC3_PORT_STAT(mac_tx_uni_pkt_num),
	HINIC3_PORT_STAT(mac_tx_multi_pkt_num),
	HINIC3_PORT_STAT(mac_tx_broad_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pause_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pri0_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pri1_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pri2_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pri3_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pri4_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pri5_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pri6_pkt_num),
	HINIC3_PORT_STAT(mac_tx_pfc_pri7_pkt_num),
	HINIC3_PORT_STAT(mac_tx_control_pkt_num),
	HINIC3_PORT_STAT(mac_tx_err_all_pkt_num),
	HINIC3_PORT_STAT(mac_tx_from_app_good_pkt_num),
	HINIC3_PORT_STAT(mac_tx_from_app_bad_pkt_num),

	HINIC3_PORT_STAT(mac_rx_fragment_pkt_num),
	HINIC3_PORT_STAT(mac_rx_undersize_pkt_num),
	HINIC3_PORT_STAT(mac_rx_undermin_pkt_num),
	HINIC3_PORT_STAT(mac_rx_64_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_65_127_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_128_255_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_256_511_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_512_1023_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_1024_1518_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_1519_2047_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_2048_4095_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_4096_8191_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_8192_9216_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_9217_12287_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_12288_16383_oct_pkt_num),
	HINIC3_PORT_STAT(mac_rx_1519_max_bad_pkt_num),
	HINIC3_PORT_STAT(mac_rx_1519_max_good_pkt_num),
	HINIC3_PORT_STAT(mac_rx_oversize_pkt_num),
	HINIC3_PORT_STAT(mac_rx_jabber_pkt_num),
	HINIC3_PORT_STAT(mac_rx_bad_pkt_num),
	HINIC3_PORT_STAT(mac_rx_bad_oct_num),
	HINIC3_PORT_STAT(mac_rx_good_pkt_num),
	HINIC3_PORT_STAT(mac_rx_good_oct_num),
	HINIC3_PORT_STAT(mac_rx_total_pkt_num),
	HINIC3_PORT_STAT(mac_rx_total_oct_num),
	HINIC3_PORT_STAT(mac_rx_uni_pkt_num),
	HINIC3_PORT_STAT(mac_rx_multi_pkt_num),
	HINIC3_PORT_STAT(mac_rx_broad_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pause_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pri0_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pri1_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pri2_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pri3_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pri4_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pri5_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pri6_pkt_num),
	HINIC3_PORT_STAT(mac_rx_pfc_pri7_pkt_num),
	HINIC3_PORT_STAT(mac_rx_control_pkt_num),
	HINIC3_PORT_STAT(mac_rx_sym_err_pkt_num),
	HINIC3_PORT_STAT(rx_crc_errors),
	HINIC3_PORT_STAT(mac_rx_send_app_good_pkt_num),
	HINIC3_PORT_STAT(mac_rx_send_app_bad_pkt_num),
	HINIC3_PORT_STAT(mac_rx_unfilter_pkt_num)
};

#define HINIC3_PHYPORT_XSTATS_NUM (sizeof(hinic3_phyport_stats_strings) / \
		sizeof(hinic3_phyport_stats_strings[0]))

static const struct hinic3_xstats_name_off hinic3_rxq_stats_strings[] = {
	{"rx_nombuf", offsetof(struct hinic3_rxq_stats, rx_nombuf)},
	{"burst_pkt", offsetof(struct hinic3_rxq_stats, burst_pkts)},
	{"sw_rss_pkts", offsetof(struct hinic3_rxq_stats, sw_rss_pkts)},
	{"sw_rss_drop_pkts", offsetof(struct hinic3_rxq_stats, sw_rss_drop_pkts)},
	{"errors", offsetof(struct hinic3_rxq_stats, errors)},
	{"csum_errors", offsetof(struct hinic3_rxq_stats, csum_errors)},
	{"other_errors", offsetof(struct hinic3_rxq_stats, other_errors)},
	{"empty", offsetof(struct hinic3_rxq_stats, empty)},

#ifdef HINIC3_XSTAT_RXBUF_INFO
	{"rxmbuf", offsetof(struct hinic3_rxq_stats, rx_mbuf)},
	{"avail", offsetof(struct hinic3_rxq_stats, rx_avail)},
	{"hole", offsetof(struct hinic3_rxq_stats, rx_hole)},
#endif

#ifdef HINIC3_XSTAT_PROF_RX
	{"app_tsc", offsetof(struct hinic3_rxq_stats, app_tsc)},
	{"pmd_tsc", offsetof(struct hinic3_rxq_stats, pmd_tsc)},
#endif

#ifdef HINIC3_XSTAT_MBUF_USE
	{"rx_alloc_mbuf", offsetof(struct hinic3_rxq_stats, alloc_mbuf)},
	{"rx_free_mbuf", offsetof(struct hinic3_rxq_stats, free_mbuf)},
	{"rx_left_mbuf", offsetof(struct hinic3_rxq_stats, left_mbuf)},
#endif
};

#define HINIC3_RXQ_XSTATS_NUM (sizeof(hinic3_rxq_stats_strings) / \
		sizeof(hinic3_rxq_stats_strings[0]))

static const struct hinic3_xstats_name_off hinic3_txq_stats_strings[] = {
	{"tx_busy", offsetof(struct hinic3_txq_stats, tx_busy)},
	{"offload_errors", offsetof(struct hinic3_txq_stats, off_errs)},
	{"burst_pkts", offsetof(struct hinic3_txq_stats, burst_pkts)},
	{"sge_len0", offsetof(struct hinic3_txq_stats, sge_len0)},
	{"mbuf_null", offsetof(struct hinic3_txq_stats, mbuf_null)},
	{"cpy_pkts", offsetof(struct hinic3_txq_stats, cpy_pkts)},
	{"sge_len_too_large", offsetof(struct hinic3_txq_stats, sge_len_too_large)},

#ifdef HINIC3_XSTAT_PROF_TX
	{"app_tsc", offsetof(struct hinic3_txq_stats, app_tsc)},
	{"pmd_tsc", offsetof(struct hinic3_txq_stats, pmd_tsc)},
#endif

#ifdef HINIC3_XSTAT_MBUF_USE
	{"tx_left_mbuf_bytes", offsetof(struct hinic3_txq_stats, left_mbuf)},
#endif

};

#define HINIC3_TXQ_XSTATS_NUM (sizeof(hinic3_txq_stats_strings) / \
		sizeof(hinic3_txq_stats_strings[0]))

static int hinic3_xstats_calc_num(struct hinic3_nic_dev *nic_dev)
{
	if (HINIC3_IS_VF(nic_dev->hwdev)) {
		return (HINIC3_VPORT_XSTATS_NUM +
			HINIC3_CIR_DROP_XSTATS_NUM +
			HINIC3_RXQ_XSTATS_NUM * nic_dev->num_rqs +
			HINIC3_TXQ_XSTATS_NUM * nic_dev->num_sqs);
	} else {
		return (HINIC3_VPORT_XSTATS_NUM +
			HINIC3_CIR_DROP_XSTATS_NUM +
			HINIC3_PHYPORT_XSTATS_NUM +
			HINIC3_RXQ_XSTATS_NUM * nic_dev->num_rqs +
			HINIC3_TXQ_XSTATS_NUM * nic_dev->num_sqs);
	}
}

#define HINIC3_TXD_ALIGN		1
#define HINIC3_RXD_ALIGN		1

static const struct rte_eth_desc_lim hinic3_rx_desc_lim = {
	.nb_max = HINIC3_MAX_QUEUE_DEPTH,
	.nb_min = HINIC3_MIN_QUEUE_DEPTH,
	.nb_align = HINIC3_RXD_ALIGN,
};

static const struct rte_eth_desc_lim hinic3_tx_desc_lim = {
	.nb_max = HINIC3_MAX_QUEUE_DEPTH,
	.nb_min = HINIC3_MIN_QUEUE_DEPTH,
	.nb_align = HINIC3_TXD_ALIGN,
};

static void hinic3_deinit_mac_addr(struct rte_eth_dev *eth_dev);

static int hinic3_copy_mempool_init(struct hinic3_nic_dev *nic_dev);

static void hinic3_copy_mempool_uninit(struct hinic3_nic_dev *nic_dev);

/*
 * Try to read sysfs parameter from kernel module.
 * SP620 NIC uses "hinic3" kernel driver, other NICs (e.g. BP/SP560/SP230)
 * use "hinic5" kernel driver.
 * The module name could be either "driver_name" or "driver_name_nic".
 * Returns 0 on success, -1 on failure.
 */
static int
hinic3_read_module_param(struct hinic3_nic_dev *nic_dev, const char *param_name,
			 unsigned long *val)
{
	const char *driver_name = IS_SP620_NIC(nic_dev) ?
				  HINIC3_DRIVER_NAME : "hinic5";
	char path[PATH_MAX];
	int ret;

	snprintf(path, sizeof(path), "/sys/module/%s/parameters/%s",
		 driver_name, param_name);
	ret = hinic3_parse_sysfs_value(path, val);
	if (ret == 0)
		return 0;

	snprintf(path, sizeof(path), "/sys/module/%s_nic/parameters/%s",
		 driver_name, param_name);
	ret = hinic3_parse_sysfs_value(path, val);
	if (ret == 0)
		return 0;

	PMD_DRV_LOG(ERR, "Failed to read parameter %s from module %s or %s_nic",
		    param_name, driver_name, driver_name);
	return -1;
}

bool
is_sp230_pci_dev(struct rte_pci_device *pci_dev)
{
	switch (pci_dev->id.device_id) {
	case HINIC3_DEV_ID_SP230:
	case HINIC3_DEV_ID_VF_SP230:
	case HINIC3_DEV_ID_VF_SP230_OLD:
	case HINIC3_DEV_ID_BP4_230:
	case HINIC3_DEV_ID_VF_BP4_230:
		return true;
	default:
		return false;
	}
}

static enum hinic3_nic_type
hinic3_get_nic_type(struct rte_pci_device *pci_dev)
{
	switch (pci_dev->id.device_id) {
	case HINIC3_DEV_ID_SP230:
	case HINIC3_DEV_ID_VF_SP230:
	case HINIC3_DEV_ID_VF_SP230_OLD:
	case HINIC3_DEV_ID_BP4_230:
	case HINIC3_DEV_ID_VF_BP4_230:
		return HINIC3_NIC_TYPE_SP230;
	case HINIC3_DEV_ID_SP560:
	case HINIC3_DEV_ID_VF_SP560:
	case HINIC3_DEV_ID_HYPER_VF_SP560:
		return HINIC3_NIC_TYPE_SP560;
	case HINIC3_DEV_ID_SP620:
	case HINIC3_DEV_ID_VF_SP620:
	case HINIC3_DEV_ID_SP920:
	case HINIC3_DEV_ID_BP2_620:
	case HINIC3_DEV_ID_VF_BP2_620:
	case HINIC3_DEV_ID_BP3_620:
	case HINIC3_DEV_ID_VF_BP3_620:
		return HINIC3_NIC_TYPE_SP620;
	default:
		return HINIC3_NIC_TYPE_UNKNOWN;
	}
}

/*
 * Which FDIR rule path the device uses. The nic feature is checked first;
 * SP620 firmware does not report it yet, so it falls back to getting the
 * status from firmware by mbox. The result distinguishes the semantic rule
 * path (SP560), the secondary TCAM path (SP620) and the legacy path.
 */
enum hinic3_fdir_mode
hinic3_get_fdir_mode(struct hinic3_nic_dev *nic_dev)
{
	u8 sec_tcam_en = 0;

	if (HINIC3_SUPPORT_FDIR_EXT(nic_dev))
		return HINIC3_FDIR_MODE_SEM;

	if (IS_SP620_NIC(nic_dev)) {
		if (hinic3_fdir_cfg_sec_tcam(nic_dev->hwdev, &sec_tcam_en) != 0)
			return HINIC3_FDIR_MODE_NORMAL;

		return (sec_tcam_en == 1) ? HINIC3_FDIR_MODE_SEC :
					    HINIC3_FDIR_MODE_NORMAL;
	}

	return HINIC3_FDIR_MODE_NORMAL;
}


/**
 * Interrupt handler triggered by NIC for handling specific event
 *
 * @param[in] param
 *   The address of parameter (struct rte_eth_dev *) regsitered before
 */

static void hinic3_dev_interrupt_handler_qpool(void *param)
{
	struct rte_eth_dev *dev = param;
 	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
 	struct rte_intr_handle *intr_handle = dev->intr_handle;
 	struct netdev_event event;
 	struct rte_eth_link link;
 	ssize_t bytes_read;
 	u8 link_state = 0;
	u8 addr_bytes[RTE_ETHER_ADDR_LEN];

	if (intr_handle->fd < 0) {
	 	PMD_DRV_LOG(ERR, "Invalid interrupt fd: %d", intr_handle->fd);
	 	return;
	}

 	if (!hinic3_get_bit(HINIC3_DEV_INTR_EN, &nic_dev->dev_status)) {
 		PMD_DRV_LOG(WARNING,
 			    "Intr is disabled, ignore intr event, dev_name: %s, port_id: %d",
 			    nic_dev->dev_name, dev->data->port_id);
 		return;
 	}

	while ((bytes_read = read(intr_handle->fd, &event, sizeof(event))) == sizeof(event)) {
		switch (event.type) {
		case NETDEV_UP:
			link_state = 1;
			get_port_info(nic_dev->hwdev, link_state, &link);
			rte_eth_linkstatus_set(dev, &link);
		break;
		case NETDEV_DOWN:
			link_state = 0;
			get_port_info(nic_dev->hwdev, link_state, &link);
			rte_eth_linkstatus_set(dev, &link);
		break;
		case NETDEV_CHANGEADDR:
			memmove(addr_bytes, event.data, RTE_ETHER_ADDR_LEN);
			rte_ether_addr_copy((struct rte_ether_addr *)addr_bytes,
				&dev->data->mac_addrs[0]);
			if (rte_is_zero_ether_addr(&dev->data->mac_addrs[0]) ||
	 		    !rte_is_unicast_ether_addr(&dev->data->mac_addrs[0]))
				PMD_DRV_LOG(WARNING, "mac addr is discouraged");
		break;
		case NETDEV_CHANGEMTU:
			PMD_DRV_LOG(INFO, "Set new mtu address");
			nic_dev->mtu_size = event.data_mtu;
			dev->data->mtu = event.data_mtu;
		break;
		default:
			PMD_DRV_LOG(INFO, "event type not support");
		break;
		}
	}

	if (bytes_read < 0 && errno != EAGAIN) {
		PMD_DRV_LOG(ERR, "interrupt handler fd read error: %d.", errno);
	}
}

static void hinic3_dev_interrupt_handler(void *param)
{
	struct rte_eth_dev *dev = param;
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);

	if (!hinic3_get_bit(HINIC3_DEV_INTR_EN, &nic_dev->dev_status)) {
		PMD_DRV_LOG(WARNING,
			    "Intr is disabled, ignore intr event, dev_name: %s, port_id: %d",
			    nic_dev->dev_name, dev->data->port_id);
		return;
	}

	/* Aeq0 msg handler */
	hinic3_dev_handle_aeq_event(nic_dev->hwdev, param);
}

/**
 * Ethernet device configuration.
 *
 * Prepare the driver for a given number of TX and RX queues, mtu size
 * and configure RSS.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero : Success
 * @retval non-zero : Failure.
 */
static int hinic3_dev_configure(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);

	nic_dev->num_sqs = dev->data->nb_tx_queues;
	nic_dev->num_rqs = dev->data->nb_rx_queues;

	if (nic_dev->num_sqs > nic_dev->max_sqs ||
		nic_dev->num_rqs > nic_dev->max_rqs) {
		PMD_DRV_LOG(ERR, "num_sqs: %d or num_rqs: %d larger than max_sqs: %d or max_rqs: %d",
			    nic_dev->num_sqs, nic_dev->num_rqs,
			    nic_dev->max_sqs, nic_dev->max_rqs);
		return -EINVAL;
	}

	/* The range of mtu is 384~9600 */

	if (HINIC3_MAX_RX_PKT_LEN(dev->data->dev_conf.rxmode) < HINIC3_MIN_FRAME_SIZE ||
	    HINIC3_MAX_RX_PKT_LEN(dev->data->dev_conf.rxmode) >
	    HINIC3_MAX_JUMBO_FRAME_SIZE) {
		PMD_DRV_LOG(ERR, "Max rx pkt len out of range, max_rx_pkt_len: %d, "
			    "expect between %d and %d",
			    HINIC3_MAX_RX_PKT_LEN(dev->data->dev_conf.rxmode),
			    HINIC3_MIN_FRAME_SIZE, HINIC3_MAX_JUMBO_FRAME_SIZE);
		return -EINVAL;
	}

	if (!IS_QPOOL_MODE(nic_dev->hwdev))
		nic_dev->mtu_size = (u16)HINIC3_PKTLEN_TO_MTU(HINIC3_MAX_RX_PKT_LEN(dev->data->dev_conf.rxmode));

	if (dev->data->dev_conf.rxmode.mq_mode & RTE_ETH_MQ_RX_RSS_FLAG)
		dev->data->dev_conf.rxmode.offloads |= RTE_ETH_RX_OFFLOAD_RSS_HASH;

	if (!nic_dev->hinic3_offload_initialized) {
		dev->data->dev_conf.rxmode.offloads |= RTE_ETH_RX_OFFLOAD_SCATTER;
		dev->data->dev_conf.txmode.offloads |= RTE_ETH_TX_OFFLOAD_MULTI_SEGS;
		nic_dev->hinic3_offload_initialized = true;
	}

	/* In vfio mode, clear fdir filter to remove leftover rules
	 * In qpool mode, fdir under function may belong to other processes, therefor do not clear
	 */
	if (!IS_QPOOL_MODE(nic_dev->hwdev))
		hinic3_free_fdir_filter(dev);

	if (dev->data->dev_conf.txmode.mq_mode == RTE_ETH_MQ_TX_DCB) {
		int err;
		u8 cos_num = hinic3_get_dev_user_cos_num(nic_dev);
		err = hinic3_setup_cos(nic_dev, cos_num);
		if (err) {
			PMD_DRV_LOG(ERR, "hinic3 setup failed, errno %d", err);
			return err;
		}

		err = hinic3_tm_conf_update(dev);
		if (err) {
			PMD_DRV_LOG(ERR, "failed to update tm conf, errno %d", err);
			return err;
		}
	}

	return 0;
}

static void hinic3_dev_tnl_tso_support(struct rte_eth_dev_info *info, struct hinic3_nic_dev *nic_dev) {
	if (HINIC3_SUPPORT_GENEVE_OFFLOAD(nic_dev)) {
		info->tx_offload_capa |= RTE_ETH_TX_OFFLOAD_GENEVE_TNL_TSO;
	}
	if (HINIC3_SUPPORT_IPXIP_OFFLOAD(nic_dev)) {
		info->tx_offload_capa |= RTE_ETH_TX_OFFLOAD_IPIP_TNL_TSO;
	}
}

void hinic3_dev_info_get(struct rte_eth_dev_info *info, struct hinic3_nic_dev *nic_dev)
{
	if (nic_dev->dcb->dcb_on) {
		info->max_rx_queues = nic_dev->num_rqs;
		info->max_tx_queues = nic_dev->num_sqs;
	} else {
		info->max_rx_queues = nic_dev->max_rqs;
		info->max_tx_queues = nic_dev->max_sqs;
	}

	info->min_rx_bufsize = HINIC3_MIN_RX_BUF_SIZE;
	info->max_rx_pktlen  = HINIC3_MAX_JUMBO_FRAME_SIZE;
	info->max_mac_addrs  = HINIC3_MAX_UC_MAC_ADDRS;
	info->min_mtu = HINIC3_MIN_MTU_SIZE;
	info->max_mtu = HINIC3_MAX_MTU_SIZE;
	info->max_lro_pkt_size = HINIC3_MAX_LRO_SIZE;

	info->rx_queue_offload_capa = 0;
	info->rx_offload_capa = RTE_ETH_RX_OFFLOAD_VLAN_STRIP |
				RTE_ETH_RX_OFFLOAD_IPV4_CKSUM |
				RTE_ETH_RX_OFFLOAD_UDP_CKSUM |
				RTE_ETH_RX_OFFLOAD_TCP_CKSUM |
				RTE_ETH_RX_OFFLOAD_SCTP_CKSUM |
				RTE_ETH_RX_OFFLOAD_VLAN_FILTER |
				RTE_ETH_RX_OFFLOAD_SCATTER |
#ifndef DPDK_21_11
				RTE_ETH_RX_OFFLOAD_JUMBO_FRAME |
#endif
				RTE_ETH_RX_OFFLOAD_TCP_LRO |
				RTE_ETH_RX_OFFLOAD_RSS_HASH |
				RTE_ETH_RX_OFFLOAD_QINQ_STRIP;

	info->tx_queue_offload_capa = 0;
	info->tx_offload_capa = RTE_ETH_TX_OFFLOAD_VLAN_INSERT |
				RTE_ETH_TX_OFFLOAD_IPV4_CKSUM |
				RTE_ETH_TX_OFFLOAD_UDP_CKSUM |
				RTE_ETH_TX_OFFLOAD_TCP_CKSUM |
				RTE_ETH_TX_OFFLOAD_SCTP_CKSUM |
				RTE_ETH_TX_OFFLOAD_OUTER_IPV4_CKSUM |
				RTE_ETH_TX_OFFLOAD_OUTER_UDP_CKSUM |
				RTE_ETH_TX_OFFLOAD_VXLAN_TNL_TSO |
				RTE_ETH_TX_OFFLOAD_TCP_TSO |
				RTE_ETH_TX_OFFLOAD_MULTI_SEGS |
				RTE_ETH_TX_OFFLOAD_QINQ_INSERT;

	hinic3_dev_tnl_tso_support(info, nic_dev);
	info->hash_key_size = HINIC3_RSS_KEY_SIZE;
	info->reta_size = HINIC3_RSS_INDIR_SIZE;
	info->flow_type_rss_offloads = HINIC3_RSS_OFFLOAD_ALL;

	info->rx_desc_lim = hinic3_rx_desc_lim;
	info->tx_desc_lim = hinic3_tx_desc_lim;

	/* Driver-preferred rx/tx parameters */
	info->default_rxportconf.burst_size = HINIC3_DEFAULT_BURST_SIZE;
	info->default_txportconf.burst_size = HINIC3_DEFAULT_BURST_SIZE;
	info->default_rxportconf.nb_queues = HINIC3_DEFAULT_NB_QUEUES;
	info->default_txportconf.nb_queues = HINIC3_DEFAULT_NB_QUEUES;
	info->default_rxportconf.ring_size = HINIC3_DEFAULT_RING_SIZE;
	info->default_txportconf.ring_size = HINIC3_DEFAULT_RING_SIZE;
}

static int hinic3_get_link_state_qpool(struct hinic3_nic_dev *nic_dev)
{
	struct drv_cmd_kernel_nic_data cfg_kernel_data = { 0 };
	struct msg_module msg_to_kernel = { 0 };
	int err = 0;
	u32 module = IS_SP230_NIC(nic_dev) ? SEND_TO_BIFUR_DRIVER : SEND_TO_NIC_DRIVER;
	fill_ioctl_msg(&msg_to_kernel, module, GET_KERN_DEV_DATA,
		       sizeof(cfg_kernel_data), sizeof(cfg_kernel_data),
		       &cfg_kernel_data, &cfg_kernel_data);

 	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
 	if (err < 0)
 		PMD_DRV_LOG(ERR, "Get kernel netdev state failed, err: %d.", err);

 	if (cfg_kernel_data.netdev_state == 0)
 		err = -EIO;

	return err;
}
int hinic3_get_group_num_qpool(struct hinic3_nic_dev *nic_dev, u8 *num_tc)
{
	struct drv_cmd_kernel_nic_data cfg_kernel_data = { 0 };
	struct msg_module msg_to_kernel = { 0 };
	int err = 0;

	fill_ioctl_msg(&msg_to_kernel, SEND_TO_BIFUR_DRIVER, GET_KERN_DEV_DATA,
			sizeof(cfg_kernel_data), sizeof(cfg_kernel_data),
			&cfg_kernel_data, &cfg_kernel_data);

	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
	if (err < 0)
		err = -EIO;

	*num_tc = cfg_kernel_data.group_num;

	return err;
}

static int hinic3_get_kernel_mtu(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
 	struct drv_cmd_kernel_nic_data cfg_kernel_data  = { 0 };
 	struct msg_module msg_to_kernel = { 0 };
 	int err = 0;
	u32 module = IS_SP230_NIC(nic_dev) ? SEND_TO_BIFUR_DRIVER : SEND_TO_NIC_DRIVER;
 	fill_ioctl_msg(&msg_to_kernel, module, GET_KERN_DEV_DATA,
 		       sizeof(cfg_kernel_data), sizeof(cfg_kernel_data),
 		       &cfg_kernel_data, &cfg_kernel_data);

 	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
 	if (err < 0) {
 		PMD_DRV_LOG(WARNING, "Get kernel mtu failed");
 		return err;
 	}

 	eth_dev->data->mtu = cfg_kernel_data.mtu;

 	return err;
}

static int hinic3_verify_queue_depth(struct hinic3_nic_dev *nic_dev, u16 *q_depth, u16 type)
{
	struct drv_cmd_kernel_nic_data cfg_kernel_data  = { 0 };
 	struct msg_module msg_to_kernel = { 0 };
 	int err = 0;
	u32 module = IS_SP230_NIC(nic_dev) ? SEND_TO_BIFUR_DRIVER : SEND_TO_NIC_DRIVER;
 	fill_ioctl_msg(&msg_to_kernel, module, GET_KERN_DEV_DATA,
 		       sizeof(cfg_kernel_data), sizeof(cfg_kernel_data),
 		       &cfg_kernel_data, &cfg_kernel_data);

 	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
 	if (err < 0)
 		return err;

 	if (type == HINIC3_VERIFY_RX_DEPTH && *q_depth != cfg_kernel_data.rx_q_depth) {
 		*q_depth = cfg_kernel_data.rx_q_depth;
 		PMD_DRV_LOG(WARNING, "[WARNING] Rxq depth adjusted to %d to match kernel", *q_depth);
 	}

 	if (type == HINIC3_VERIFY_TX_DEPTH && *q_depth != cfg_kernel_data.tx_q_depth) {
 		*q_depth = cfg_kernel_data.tx_q_depth;
 		PMD_DRV_LOG(WARNING, "[WARNING] Txq depth adjusted to %d to match kernel", *q_depth);
 	}

 	return err;
}

static int hinic3_get_kernel_addr(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
 	struct drv_cmd_kernel_nic_data cfg_kernel_data  = { 0 };
 	struct msg_module msg_to_kernel = { 0 };
 	int err = 0;
	u32 module = IS_SP230_NIC(nic_dev) ? SEND_TO_BIFUR_DRIVER : SEND_TO_NIC_DRIVER;
 	fill_ioctl_msg(&msg_to_kernel, module, GET_KERN_DEV_DATA,
 		       sizeof(cfg_kernel_data), sizeof(cfg_kernel_data),
 		       &cfg_kernel_data, &cfg_kernel_data);

 	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
 	if (err < 0) {
 		PMD_DRV_LOG(WARNING, "Get kernel mtu failed");
 		return err;
 	}

	rte_ether_addr_copy((struct rte_ether_addr *)cfg_kernel_data.dev_addr,
 			    &eth_dev->data->mac_addrs[0]);

 	return err;
}

/**
 * Get information about the device.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[out] info
 *   Info structure for ethernet device.
 *
 * @retval zero : Success
 * @retval non-zero : Failure.
 */
static int hinic3_dev_infos_get(struct rte_eth_dev *dev,
				struct rte_eth_dev_info *info)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	hinic3_dev_info_get(info, nic_dev);
	if (hinic3_pmd_ipsec_get_dev(nic_dev)) {
		info->rx_offload_capa |= RTE_ETH_RX_OFFLOAD_SECURITY;
		info->tx_offload_capa |= RTE_ETH_TX_OFFLOAD_SECURITY;
	}

	return 0;
}

static int hinic3_fw_version_get(struct rte_eth_dev *dev, char *fw_version,
				 size_t fw_size)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	char mgmt_ver[MGMT_VERSION_MAX_LEN] = { 0 };
	int err;

	err = hinic3_get_mgmt_version(nic_dev->hwdev, mgmt_ver,
			HINIC3_MGMT_VERSION_MAX_LEN);
	if (err) {
		PMD_DRV_LOG(ERR, "Get fw version failed");
		return -EIO;
	}

	if (fw_size < strlen((char *)mgmt_ver) + 1)
		return (strlen((char *)mgmt_ver) + 1);

	(void)snprintf(fw_version, fw_size, "%s", mgmt_ver);

	return 0;
}

/**
 * Set ethernet device link state up.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero : Success
 * @retval non-zero : Failure.
 */
static int hinic3_dev_set_link_up(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct rte_eth_link link = { 0 };
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 		PMD_DRV_LOG(WARNING, "Qpool mode not support set link up.");
 		return -EAGAIN;
 	}

	/* Vport enable will set function valid in mpu.
	   So dev start status need to be checked before vport enable.*/
	if (hinic3_get_bit(HINIC3_DEV_START, &nic_dev->dev_status)) {
		err = hinic3_set_vport_enable(nic_dev->hwdev, true);
		if (err) {
			PMD_DRV_LOG(ERR, "Enable vport failed, dev_name: %s", nic_dev->dev_name);
			return err;
		}
	}

	/* Link status follow phy port status, mpu will open pma */
	err = hinic3_set_port_enable(nic_dev->hwdev, true);
	if (err) {
		PMD_DRV_LOG(ERR, "Set MAC link up failed, dev_name: %s, port_id: %d",
			    nic_dev->dev_name, dev->data->port_id);
		return err;
	}

	if(HINIC3_IS_VF(nic_dev->hwdev)) {
		link = dev->data->dev_link;
		link.link_status = nic_dev->hwdev->link_status & nic_dev->hwdev->vf_valid_status;
		if (link.link_status == RTE_ETH_LINK_DOWN) {
			PMD_DRV_LOG(ERR,
				"Set VF link up failed, dev_name: %s, port_id: %d, link_status: %d, vf_valid_status: %d",
				nic_dev->dev_name, dev->data->port_id,
				nic_dev->hwdev->link_status,
				nic_dev->hwdev->vf_valid_status);
			return -EAGAIN;
		}

		(void)rte_eth_linkstatus_set(dev, &link);
	}

	return 0;
}

/**
 * Set ethernet device link state down.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero : Success
 * @retval non-zero : Failure.
 */
static int hinic3_dev_set_link_down(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct rte_eth_link link = {0};
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 	 	PMD_DRV_LOG(WARNING, "Qpool mode not support set link down.");
 	 	return -EAGAIN;
 	}

	err = hinic3_set_vport_enable(nic_dev->hwdev, false);
	if (err) {
		PMD_DRV_LOG(ERR, "Disable vport failed, dev_name: %s", nic_dev->dev_name);
		return err;
	}

	/* Link status follow phy port status, mpu will close pma */
	err = hinic3_set_port_enable(nic_dev->hwdev, false);
	if (err) {
		PMD_DRV_LOG(ERR, "Set MAC link down failed, dev_name: %s, port_id: %d",
			    nic_dev->dev_name, dev->data->port_id);
		return err;
	}

	if(HINIC3_IS_VF(nic_dev->hwdev)) {
		link = dev->data->dev_link;
		link.link_status = nic_dev->hwdev->link_status & nic_dev->hwdev->vf_valid_status;

		(void)rte_eth_linkstatus_set(dev, &link);
	}

	return 0;
}

/**
 * Get device physical link information.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] wait_to_complete
 *   Wait for request completion.
 *
 * @retval 0 : Link status changed
 * @retval -1 : Link status not changed.
 */
static int hinic3_link_update(struct rte_eth_dev *dev, int wait_to_complete)
{
#define CHECK_INTERVAL 10  /* 10ms */
#define MAX_REPEAT_TIME 100  /* 1s (100 * 10ms) in total */
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct rte_eth_link link;
	u8 link_state;
	unsigned int rep_cnt = MAX_REPEAT_TIME;
	int ret;

	memset(&link, 0, sizeof(link));
	do {
		/* Get link status information from hardware */
		ret = hinic3_get_link_state(nic_dev->hwdev, &link_state);
		if (ret) {
			link.link_status = RTE_ETH_LINK_DOWN;
			link.link_speed = RTE_ETH_SPEED_NUM_NONE;
			link.link_duplex = RTE_ETH_LINK_HALF_DUPLEX;
			link.link_autoneg = RTE_ETH_LINK_FIXED;
			goto out;
		}

		get_port_info(nic_dev->hwdev, link_state, &link);

		if (!wait_to_complete || link.link_status)
			break;

		rte_delay_ms(CHECK_INTERVAL);
	} while (rep_cnt--);

out:
	if(HINIC3_IS_VF(nic_dev->hwdev) && !IS_QPOOL_MODE(nic_dev->hwdev)) {
		nic_dev->hwdev->link_status = link.link_status;
		link.link_status = nic_dev->hwdev->link_status & nic_dev->hwdev->vf_valid_status;
	}

	return rte_eth_linkstatus_set(dev, &link);
}

static void hinic3_reset_rx_queue(struct rte_eth_dev *dev)
{
	struct hinic3_rxq *rxq = NULL;
	struct hinic3_nic_dev *nic_dev;
	int q_id = 0;

	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);

	for (q_id = 0; q_id < nic_dev->num_rqs; q_id++) {
		rxq = nic_dev->rxqs[q_id];
		if (rxq == NULL)
			continue;
		rxq->cons_idx = 0;
		rxq->prod_idx = 0;
		rxq->delta = rxq->q_depth;
		rxq->next_to_update = 0;
		rxq->hw_cons_idx = 0;
		rxq->warmup_done = 0;
		/*
		 * Hardware does not clear the CI write-back memory on reset,
		 * so the stale hw_ci must be cleared as well, otherwise the
		 * driver may treat queued mbufs as completed after restart.
		 */
		if (rxq->rq_ci != NULL) {
			memset(rxq->rq_ci, 0, sizeof(*rxq->rq_ci));
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
		}
	}
}

static void hinic3_reset_tx_queue(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev;
	struct hinic3_txq *txq = NULL;
	int q_id = 0;

	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);

	for (q_id = 0; q_id < nic_dev->num_sqs; q_id++) {
		txq = nic_dev->txqs[q_id];
		if (txq == NULL)
			continue;
		txq->cons_idx = 0;
		txq->prod_idx = 0;
		txq->owner = 1;

		if (!txq->is_hairpin)
			/* Clear hardware ci */
			*(txq->ci_vaddr_base) = 0;
	}
}
static int hinic3_alloc_template(struct hinic3_nic_dev *nic_dev)
{
	struct drv_cmd_cfg_rss_temp cfg_rss_temp;
	struct msg_module msg_to_kernel;
	int in_size, out_size, err;

	(void)memset(&cfg_rss_temp, 0, sizeof(cfg_rss_temp));
	cfg_rss_temp.opcode = NIC_RSS_CMD_TEMP_ALLOC;

	(void)memset(&msg_to_kernel, 0, sizeof(msg_to_kernel));
	in_size = sizeof(cfg_rss_temp);
	out_size = sizeof(cfg_rss_temp);
	fill_ioctl_msg(&msg_to_kernel, SEND_TO_NIC_DRIVER, CFG_RSS_TEMPLATE,
			in_size, out_size,
			&cfg_rss_temp, &cfg_rss_temp);
	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
	if (err < 0)
		PMD_DRV_LOG(ERR, "Alloc template error: %d", err);

	nic_dev->hwdev->qpool_qgrp_id = cfg_rss_temp.q_grp_id;

	return err;
}

static int hinic3_release_template(struct hinic3_nic_dev *nic_dev)
{
	int err;
	struct msg_module msg_to_kernel;
	struct drv_cmd_cfg_rss_temp cfg_rss_temp;

	(void)memset(&cfg_rss_temp, 0, sizeof(cfg_rss_temp));
	cfg_rss_temp.opcode = NIC_RSS_CMD_TEMP_QPOOL_FREE;

	(void)memset(&msg_to_kernel, 0, sizeof(msg_to_kernel));
	fill_ioctl_msg(&msg_to_kernel, SEND_TO_NIC_DRIVER, CFG_RSS_TEMPLATE,
			sizeof(cfg_rss_temp), sizeof(cfg_rss_temp),
			&cfg_rss_temp, &cfg_rss_temp);
	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
	if (err < 0)
		PMD_DRV_LOG(ERR, "Release template error: %d.", errno);

	nic_dev->hwdev->qpool_qgrp_id = 0;

	return err;
}

static int hinic3_get_rx_user_queue(struct hinic3_nic_dev *nic_dev, struct hinic3_rxq *rxq)
{
	struct drv_cmd_user_queue_get queueinfo;
	struct msg_module msg_to_kernel;
	int in_size, out_size, err;
	queueinfo.lcore_id = nic_dev->global_id;
	queueinfo.func_id = hinic3_global_func_id(nic_dev->hwdev);
	queueinfo.qid = rxq->q_id;
	u32 module = IS_SP230_NIC(nic_dev) ? SEND_TO_BIFUR_DRIVER : SEND_TO_NIC_DRIVER;

	(void)memset(&msg_to_kernel, 0, sizeof(msg_to_kernel));
	in_size = sizeof(queueinfo);
	out_size = sizeof(queueinfo);
	
	fill_ioctl_msg(&msg_to_kernel, module, GET_USER_QUEUE_ID, in_size, out_size,
		&queueinfo, &queueinfo);
	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
	if (err < 0)
		PMD_DRV_LOG(ERR, "Get rx user queue err: %d", err);

	rxq->local_qid = queueinfo.local_qid;
	hinic3_indir_set_qid_mmap(rxq->q_id, rxq->local_qid);
	return err;
}

static int hinic3_release_user_queue(struct hinic3_nic_dev *nic_dev, int queue_id)
{
	int err;
	struct msg_module msg_to_kernel;
	struct drv_cmd_user_queue_get queueinfo;
	queueinfo.lcore_id = nic_dev->global_id;
	queueinfo.func_id = hinic3_global_func_id(nic_dev->hwdev);
	queueinfo.qid = queue_id;
	u32 module = IS_SP230_NIC(nic_dev) ? SEND_TO_BIFUR_DRIVER : SEND_TO_NIC_DRIVER;
	(void)memset(&msg_to_kernel, 0, sizeof(msg_to_kernel));
	fill_ioctl_msg(&msg_to_kernel, module, DEL_USER_QUEUE_ID,
			sizeof(queueinfo), sizeof(queueinfo),
			&queueinfo, &queueinfo);
	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
	if (err < 0)
		PMD_DRV_LOG(ERR, "Release user queue error: %d.", err);
	else 
		hinic3_clear_qid_mmap(queue_id);

	return err;
}

static int
hinic3_compare_kernel_mbuf_size(struct hinic3_nic_dev *nic_dev, u16 mbuf_size)
{
	unsigned long rx_buf_sz;

	if (hinic3_read_module_param(nic_dev, "rx_buff", &rx_buf_sz) != 0)
		return -EINVAL;

	if (mbuf_size != rx_buf_sz * 1024) {
		PMD_DRV_LOG(ERR, "mbuf size should be %lu to follow kernel", rx_buf_sz * 1024);
		return -EINVAL;
	}
	return 0;
}

static int
hinic3_rx_queue_dma_create(struct rte_eth_dev *dev, struct hinic3_rxq *rxq,
			   uint16_t qid, unsigned int socket_id)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_hwdev *hwdev = nic_dev->hwdev;
	const struct rte_memzone *rq_mz = NULL;
	const struct rte_memzone *cqe_mz = NULL; /**< normal cqe */
	const struct rte_memzone *ci_mz = NULL; /**< compact cqe */
	const struct rte_memzone *pi_mz = NULL;
	u32 queue_buf_size;
	u16 vector_len;
	void *db_addr = NULL;
	int wqe_count;
	int err;
	int ci_mz_size = sizeof(*rxq->rq_ci), ci_mz_align = RTE_CACHE_LINE_SIZE;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
		if (!IS_SP230_NIC(nic_dev)) {
			/* alloc template if not */
			if (hwdev->qpool_qgrp_id == 0) {
				err = hinic3_alloc_template(nic_dev);
				if (err < 0)
				goto alloc_template_fail;
			}
		}
		err = hinic3_compare_kernel_mbuf_size(nic_dev, rxq->buf_len);
		if (err)
			goto mbuf_size_err;

		/* Get user queue */
		err = hinic3_get_rx_user_queue(nic_dev, rxq);
		if (err < 0)
			goto get_rx_user_queue_fail;
	} else {
		rxq->local_qid = rxq->q_id;
	}

	if (nic_dev->vec_allowed)
		vector_len = rxq->q_depth + HINIC3_DEFAULT_RX_BURST;
	else
		vector_len = rxq->q_depth;

	pi_mz = hinic3_dma_zone_reserve(dev, "hinic3_rq_pi", qid,
					RTE_PGSIZE_4K, RTE_CACHE_LINE_SIZE,
					(int)socket_id);
	if (!pi_mz) {
		PMD_DRV_LOG(ERR, "Allocate rxq[%d] pi_mz failed, dev_name: %s",
			    qid, dev->data->name);
		err = -ENOMEM;
		goto alloc_pi_mz_fail;
	}
	rxq->pi_mz = pi_mz;
	rxq->pi_dma_addr = pi_mz->iova;
	rxq->pi_virt_addr = pi_mz->addr;

	err = hinic3_alloc_db_addr(hwdev, &db_addr, HINIC3_DB_TYPE_RQ);
	if (err) {
		PMD_DRV_LOG(ERR, "Alloc rq doorbell addr failed.");
		goto alloc_db_err_fail;
	}
	rxq->db_addr = db_addr;

	queue_buf_size = BIT(rxq->wqebb_shift) * vector_len;
	rq_mz = hinic3_dma_zone_reserve(dev, "hinic3_rq_mz", qid,
					queue_buf_size, RTE_PGSIZE_256K,
					(int)socket_id);
	if (!rq_mz) {
		PMD_DRV_LOG(ERR, "Allocate rxq[%d] rq_mz failed, dev_name: %s",
			    qid, dev->data->name);
		err = -ENOMEM;
		goto alloc_rq_mz_fail;
	}
	memset(rq_mz->addr, 0, queue_buf_size);
	rxq->rq_mz = rq_mz;
	rxq->queue_buf_paddr = rq_mz->iova;
	rxq->queue_buf_vaddr = rq_mz->addr;

	rxq->rx_info = rte_zmalloc_socket("rx_info",
					  vector_len * sizeof(*rxq->rx_info),
					  RTE_CACHE_LINE_SIZE, (int)socket_id);
	if (!rxq->rx_info) {
		PMD_DRV_LOG(ERR, "Allocate rx_info failed, dev_name: %s",
			dev->data->name);
		err = -ENOMEM;
		goto alloc_rx_info_fail;
	}

	if (nic_dev->config.rx_cqe_compact_en) {
		/*
		 * Cache the per-slot CQE virtual address so the fast path can
		 * prefetch it without walking mbuf->buf_addr/data_off first.
		 */
		rxq->cqe_addrs = rte_zmalloc_socket("cqe_addrs",
						    vector_len * sizeof(void *),
						    RTE_CACHE_LINE_SIZE, (int)socket_id);
		if (!rxq->cqe_addrs) {
			PMD_DRV_LOG(ERR, "Allocate cqe_addrs failed, dev_name: %s",
				    dev->data->name);
			err = -ENOMEM;
			goto alloc_cqe_addrs_fail;
		}

		ci_mz = hinic3_dma_zone_reserve(dev, "hinic3_ci_mz", qid,
						ci_mz_size, ci_mz_align, (int)socket_id);

		if (!ci_mz) {
			PMD_DRV_LOG(ERR, "Allocate ci mem zone failed, dev_name: %s", dev->data->name);
			err = -ENOMEM;
			goto alloc_cqe_ci_mz_fail;
		}

		memset(ci_mz->addr, 0, sizeof(*rxq->rq_ci));
		rxq->ci_mz = ci_mz;
		rxq->rq_ci = (struct hinic3_rq_ci_wb *)ci_mz->addr;
		rxq->rq_ci_paddr = ci_mz->iova;
	} else {
		cqe_mz = hinic3_dma_zone_reserve(dev, "hinic3_cqe_mz", qid,
						vector_len * sizeof(*rxq->rx_cqe),
						RTE_CACHE_LINE_SIZE, (int)socket_id);
		if (!cqe_mz) {
			PMD_DRV_LOG(ERR, "Allocate cqe mem zone failed, dev_name: %s",
				    dev->data->name);
			err = -ENOMEM;
			goto alloc_cqe_ci_mz_fail;
		}
		memset(cqe_mz->addr, 0, vector_len * sizeof(*rxq->rx_cqe));
		rxq->cqe_mz = cqe_mz;
		rxq->cqe_start_paddr = cqe_mz->iova;
		rxq->cqe_start_vaddr = cqe_mz->addr;
		rxq->rx_cqe = (struct hinic3_rq_cqe *)rxq->cqe_start_vaddr;

		/* step5 fill cqe dma addr*/
		wqe_count = hinic3_rx_fill_wqe(rxq);
		if (wqe_count != rxq->q_depth) {
			PMD_DRV_LOG(ERR, "Fill rx wqe failed, wqe_count: %d, dev_name: %s",
				    wqe_count, dev->data->name);
			err = -ENOMEM;
			goto fill_rx_wqe_fail;
		}
	}

	return 0;

fill_rx_wqe_fail:
	hinic3_memzone_free(rxq->ci_mz);
	hinic3_memzone_free(rxq->cqe_mz);

alloc_cqe_ci_mz_fail:
	rte_free(rxq->cqe_addrs);

alloc_cqe_addrs_fail:
	rte_free(rxq->rx_info);

alloc_rx_info_fail:
	hinic3_memzone_free(rxq->rq_mz);

alloc_rq_mz_fail:
	rxq->db_addr = NULL;
alloc_db_err_fail:
	hinic3_memzone_free(rxq->pi_mz);

alloc_pi_mz_fail:
	if (IS_QPOOL_MODE(nic_dev->hwdev))
		hinic3_release_user_queue(nic_dev, qid);
mbuf_size_err:
get_rx_user_queue_fail:
	if (IS_QPOOL_MODE(nic_dev->hwdev) && !IS_SP230_NIC(nic_dev) && hwdev->qpool_qgrp_id != 0)
		hinic3_release_template(nic_dev);

alloc_template_fail:
	rte_free(rxq);
	nic_dev->rxqs[qid] = NULL;

	return err;
}

/**
 * Create the receive queue.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] qid
 *   Receive queue index.
 * @param[in] nb_desc
 *   Number of descriptors for receive queue.
 * @param[in] socket_id
 *   Socket index on which memory must be allocated.
 * @param rx_conf
 *   Thresholds parameters (unused_).
 * @param mp
 *   Memory pool for buffer allocations.
 *
 * @retval zero : Success
 * @retval non-zero : Failure
 */
static int hinic3_rx_queue_setup(struct rte_eth_dev *dev, uint16_t qid,
			uint16_t nb_desc, unsigned int socket_id,
			__rte_unused const struct rte_eth_rxconf *rx_conf,
			struct rte_mempool *mp)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_rxq *rxq = NULL;
	u16 rq_depth, rx_free_thresh;
	u32 buf_size, data_room, buf_room, max_frame_len;
	int err;

	if (!IS_QPOOL_MODE(nic_dev->hwdev)) {
		/* Queue depth must be equal to first queue */
 	 	if (nic_dev->rxq_depth == 0)
 	 		nic_dev->rxq_depth = nb_desc;
 	 	else if (nb_desc != nic_dev->rxq_depth) {
 	 		PMD_DRV_LOG(WARNING, "rxq%u depth:%u is not equal to first queue depth:%u.\n",
 	 			qid, nb_desc, nic_dev->rxq_depth);
 	 		nb_desc = nic_dev->rxq_depth;
		}
	} else {
		err = hinic3_verify_queue_depth(nic_dev, &nb_desc, HINIC3_VERIFY_RX_DEPTH);
 		if (err) {
 			PMD_DRV_LOG(ERR, "Get queue depth failed");
 			return -EINVAL;
 		}
	}

	/* Queue depth must be power of 2, otherwise will be aligned up */
	rq_depth = (nb_desc & (nb_desc - 1)) ? ((u16)(1U << (ilog2(nb_desc) + 1))) : nb_desc;

	/*
	 * Validate number of receive descriptors.
	 * It must not exceed hardware maximum and minimum.
	 */
	if (rq_depth > HINIC3_MAX_QUEUE_DEPTH ||
		rq_depth < HINIC3_MIN_QUEUE_DEPTH) {
		PMD_DRV_LOG(ERR, "RX queue depth is out of range from %d to %d,"
			    "(nb_desc: %d, q_depth: %d, port: %d queue: %d)",
			    HINIC3_MIN_QUEUE_DEPTH, HINIC3_MAX_QUEUE_DEPTH,
			    (int)nb_desc, (int)rq_depth,
			    (int)dev->data->port_id, (int)qid);
		return -EINVAL;
	}

	/*
	 * The RX descriptor ring will be cleaned after rxq->rx_free_thresh
	 * descriptors are used or if the number of descriptors required
	 * to transmit a packet is greater than the number of free RX
	 * descriptors.
	 * The following constraints must be satisfied:
	 *  -rx_free_thresh must be greater than 0.
	 *  -rx_free_thresh must be less than the size of the ring minus 1.
	 * When set to zero use default values.
	 */
	if (rx_conf->rx_free_thresh) {
		rx_free_thresh = (u16)rx_conf->rx_free_thresh;
	} else if (nic_dev->config.rx_cqe_compact_en) {
		/* The compact rearm watermark is raised to cut rearm overhead. */
		rx_free_thresh = HINIC3_COMPACT_RX_FREE_THRESH;
	} else {
		rx_free_thresh = HINIC3_DEFAULT_RX_FREE_THRESH;
	}
	if (rx_free_thresh >= (rq_depth - 1)) {
		PMD_DRV_LOG(ERR, "rx_free_thresh must be less than the number "
			    "of RX descriptors minus 1, rx_free_thresh: %u port: %d queue: %d)",
			    (unsigned int)rx_free_thresh,
			    (int)dev->data->port_id, (int)qid);

		return -EINVAL;
	}

	rxq = rte_zmalloc_socket("hinic3_rq", sizeof(struct hinic3_rxq),
				 RTE_CACHE_LINE_SIZE, (int)socket_id);
	if (!rxq) {
		PMD_DRV_LOG(ERR, "Allocate rxq[%d] failed, dev_name: %s",
			    qid, dev->data->name);

		return -ENOMEM;
	}

	/* Init rq parameters */
	rxq->nic_dev = nic_dev;
	nic_dev->rxqs[qid] = rxq;
	rxq->is_sp560_nic = IS_SP560_NIC(nic_dev);
	rxq->mb_pool = mp;
	rxq->q_id = qid;
	rxq->next_to_update = 0;
	rxq->q_depth = rq_depth;
	rxq->q_mask = rq_depth - 1;
	rxq->delta = rq_depth;
	rxq->cons_idx = 0;
	rxq->prod_idx = 0;
	rxq->rx_free_thresh = rx_free_thresh;
	rxq->rxinfo_align_end = rxq->q_depth - rxq->rx_free_thresh;
	rxq->port_id = dev->data->port_id;
	rxq->wait_time_cycle = HINIC3_RX_WAIT_CYCLE_THRESH;
	rxq->rx_dma_align = nic_dev->config.rx_dma_align;
	rxq->rx_empty_loop = nic_dev->config.rx_empty_loop;

	/*
	 * If buf_len used for function table, need to translated.
	 *
	 * When rx_dma_align is enabled, rearm folds the DMA offset into
	 * data_off: up to (rx_dma_align - 1) bytes in alignment mode, exactly
	 * rx_dma_align bytes in direct-offset mode. The negotiated buf_len must
	 * stay large enough to hold the maximum frame even after reserving that
	 * margin.
	 */
	data_room = (u32)rte_pktmbuf_data_room_size(rxq->mb_pool);
	max_frame_len = HINIC3_MAX_RX_PKT_LEN(dev->data->dev_conf.rxmode);
	buf_room = data_room - RTE_PKTMBUF_HEADROOM;
	if (rxq->rx_dma_align) {
		u32 align_margin = hinic3_rx_dma_align_is_offset(rxq->rx_dma_align) ?
				   rxq->rx_dma_align : rxq->rx_dma_align - 1;

		if (buf_room >= align_margin + max_frame_len)
			buf_room -= align_margin;
		else {
			PMD_DRV_LOG(WARNING,
				    "rxq%u: mbuf data_room %u cannot hold the max "
				    "frame length %u with rx_dma_align=%u; "
				    "rx_dma_align disabled.",
				    qid, data_room, max_frame_len, rxq->rx_dma_align);
			rxq->rx_dma_align = 0;
		}
	}

	err = hinic3_convert_rx_buf_size(buf_room, &buf_size);
	if (err) {
		PMD_DRV_LOG(ERR, "Adjust buf size failed, dev_name: %s",
			    dev->data->name);
		goto adjust_bufsize_fail;
	}

	if (buf_size < max_frame_len)
		PMD_DRV_LOG(WARNING,
			    "rxq%u: mbuf data_room %u cannot hold the max frame "
			    "length %u in one buffer (buf_len %u); such frames "
			    "will be received via scattered RX.",
			    qid, data_room, max_frame_len, buf_size);

	/* rx_dma_align is device-wide; log it once with the first queue. */
	if (qid == 0)
		PMD_DRV_LOG(INFO, "rxq%u: data_room: %u, rx_buff_len: %u, "
			    "max_frame_len: %u, rx_dma_align: %u",
			    qid, data_room, buf_size, max_frame_len, rxq->rx_dma_align);
	if (nic_dev->config.rx_cqe_compact_en) {
		/* Default rx wqe type set to compact wqe if NIC supports compact rx CQE */
		rxq->wqe_type = HINIC3_COMPACT_RQ_WQE;
	} else {
		if ((buf_size >= HINIC3_RX_BUF_SIZE_4K) && (buf_size < HINIC3_RX_BUF_SIZE_16K))
			rxq->wqe_type = HINIC3_EXTEND_RQ_WQE;
		else
			rxq->wqe_type = HINIC3_NORMAL_RQ_WQE;
	}

	rxq->wqebb_shift = HINIC3_RQ_WQEBB_SHIFT + rxq->wqe_type;
	rxq->wqebb_size = (u16)BIT(rxq->wqebb_shift);

	rxq->buf_len = (u16)buf_size;
	rxq->rx_buff_shift = ilog2(rxq->buf_len);

	err = hinic3_rx_queue_dma_create(dev, rxq, qid, socket_id);
 	if (err) {
		goto rx_queue_dma_fail;
	}

	/* Record rxq pointer in rte_eth rx_queues */
	dev->data->rx_queues[qid] = rxq;

	return 0;

adjust_bufsize_fail:
	rte_free(rxq);
	nic_dev->rxqs[qid] = NULL;
rx_queue_dma_fail:
	return err;
}

static int hinic3_get_tx_user_queue(struct hinic3_nic_dev *nic_dev, struct hinic3_txq *txq)
{
	struct drv_cmd_user_queue_get queueinfo;
	struct msg_module msg_to_kernel;
	int in_size, out_size, err;
	u32 module = IS_SP230_NIC(nic_dev) ? SEND_TO_BIFUR_DRIVER : SEND_TO_NIC_DRIVER;
	queueinfo.lcore_id = nic_dev->global_id;
	queueinfo.func_id = hinic3_global_func_id(nic_dev->hwdev);
	queueinfo.qid = txq->q_id;

	(void)memset(&msg_to_kernel, 0, sizeof(msg_to_kernel));
	in_size = sizeof(queueinfo);
	out_size = sizeof(queueinfo);

	fill_ioctl_msg(&msg_to_kernel, module, GET_USER_QUEUE_ID, in_size, out_size,
		&queueinfo, &queueinfo);
	err = ioctl(nic_dev->fd, 0, &msg_to_kernel);
	if (err < 0)
		PMD_DRV_LOG(ERR, "Get tx user queue error: %d.", errno);

	txq->local_qid = queueinfo.local_qid;

	return err;
}

static int
hinic3_tx_queue_dma_create(struct rte_eth_dev *dev, struct hinic3_txq *txq,
			   uint16_t qid, unsigned int socket_id)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_hwdev *hwdev = nic_dev->hwdev;
	const struct rte_memzone *sq_mz = NULL;
	const struct rte_memzone *ci_mz = NULL;
	void *db_addr = NULL;
	u32 queue_buf_size;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
		/* alloc template if not */
		if (!IS_SP230_NIC(nic_dev) && hwdev->qpool_qgrp_id == 0) {
			err = hinic3_alloc_template(nic_dev);
			if (err < 0)
				goto alloc_template_fail;
		}

		err = hinic3_get_tx_user_queue(nic_dev, txq);
		if (err < 0)
			goto get_tx_user_queue_fail;
	} else {
		txq->local_qid = txq->q_id;
	}

	ci_mz = hinic3_dma_zone_reserve(dev, "hinic3_sq_ci", qid,
					HINIC3_CI_Q_ADDR_SIZE,
					HINIC3_CI_Q_ADDR_SIZE, (int)socket_id);
	if (!ci_mz) {
		PMD_DRV_LOG(ERR, "Allocate txq[%d] ci_mz failed, dev_name: %s",
			    qid, dev->data->name);
		err = -ENOMEM;
		goto alloc_ci_mz_fail;
	}
	txq->ci_mz = ci_mz;
	txq->ci_dma_base = ci_mz->iova;
	txq->ci_vaddr_base = (volatile u16 *)ci_mz->addr;

	queue_buf_size = BIT(txq->wqebb_shift) * txq->q_depth;
	sq_mz = hinic3_dma_zone_reserve(dev, "hinic3_sq_mz", qid,
					queue_buf_size, RTE_PGSIZE_256K,
					(int)socket_id);
	if (!sq_mz) {
		PMD_DRV_LOG(ERR, "Allocate txq[%d] sq_mz failed, dev_name: %s",
			    qid, dev->data->name);
		err = -ENOMEM;
		goto alloc_sq_mz_fail;
	}

	memset(sq_mz->addr, 0, queue_buf_size);
	txq->sq_mz = sq_mz;
	txq->queue_buf_paddr = sq_mz->iova;
	txq->queue_buf_vaddr = sq_mz->addr;
	txq->sq_head_addr = (u64)txq->queue_buf_vaddr;
	txq->sq_bot_sge_addr = txq->sq_head_addr + queue_buf_size;

	/* TSO requires multi-segment SGE path: when any TSO offload is
	 * enabled, force multi_segs=true regardless of MULTI_SEGS flag.
	 */
	txq->multi_segs = (dev->data->dev_conf.txmode.offloads &
			   (RTE_ETH_TX_OFFLOAD_MULTI_SEGS |
			    RTE_ETH_TX_OFFLOAD_TCP_TSO |
			    RTE_ETH_TX_OFFLOAD_UDP_TSO |
			    RTE_ETH_TX_OFFLOAD_VXLAN_TNL_TSO |
			    RTE_ETH_TX_OFFLOAD_GRE_TNL_TSO |
			    RTE_ETH_TX_OFFLOAD_IPIP_TNL_TSO |
			    RTE_ETH_TX_OFFLOAD_GENEVE_TNL_TSO |
			    RTE_ETH_TX_OFFLOAD_UDP_TNL_TSO |
			    RTE_ETH_TX_OFFLOAD_IP_TNL_TSO)) ? true : false;

	err = hinic3_alloc_db_addr(hwdev, &db_addr, HINIC3_DB_TYPE_SQ);
	if (err) {
		PMD_DRV_LOG(ERR, "Alloc sq doorbell addr failed");
		goto alloc_db_err_fail;
	}
	txq->db_addr = db_addr;

	txq->tx_info = rte_zmalloc_socket("tx_info",
					  txq->q_depth * sizeof(*txq->tx_info),
					  RTE_CACHE_LINE_SIZE, (int)socket_id);
	if (!txq->tx_info) {
		PMD_DRV_LOG(ERR, "Allocate tx_info failed, dev_name: %s",
			    dev->data->name);
		err = -ENOMEM;
		goto alloc_tx_info_fail;
	}

	return 0;

alloc_tx_info_fail:
	rte_free(txq->tx_info);
	txq->db_addr = NULL;
alloc_db_err_fail:
	hinic3_memzone_free(txq->sq_mz);

alloc_sq_mz_fail:
	hinic3_memzone_free(txq->ci_mz);

alloc_ci_mz_fail:
get_tx_user_queue_fail:
	if (IS_QPOOL_MODE(nic_dev->hwdev) && !IS_SP230_NIC(nic_dev) && hwdev->qpool_qgrp_id != 0)
		(void)hinic3_release_template(nic_dev);
alloc_template_fail:
	rte_free(txq);
	nic_dev->txqs[qid] = NULL;
	return err;
}

/**
 * Create the transmit queue.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] queue_idx
 *   Transmit queue index.
 * @param[in] nb_desc
 *   Number of descriptors for transmit queue.
 * @param[in] socket_id
 *   Socket index on which memory must be allocated.
 * @param[in] tx_conf
 *   Tx queue configuration parameters (unused_).
 *
 * @retval zero : Success
 * @retval non-zero : Failure
 */
static int hinic3_tx_queue_setup(struct rte_eth_dev *dev, uint16_t qid,
			 uint16_t nb_desc, unsigned int socket_id,
			 __rte_unused const struct rte_eth_txconf *tx_conf)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_txq *txq = NULL;
	u16 sq_depth, tx_free_thresh;
	int err;

	if (!IS_QPOOL_MODE(nic_dev->hwdev)) {
		/* Queue depth must be equal to first queue */
 	 	if (nic_dev->txq_depth == 0)
 	 		nic_dev->txq_depth = nb_desc;
 	 	else if (nb_desc != nic_dev->txq_depth) {
 	 		PMD_DRV_LOG(WARNING, "txq%u depth:%u is not equal to first queue depth:%u.\n",
 	 			qid, nb_desc, nic_dev->txq_depth);
 	 		nb_desc = nic_dev->txq_depth;
		}
	} else {
		err = hinic3_verify_queue_depth(nic_dev, &nb_desc, HINIC3_VERIFY_TX_DEPTH);
 		if (err) {
 			PMD_DRV_LOG(ERR, "Get queue depth failed");
 			return -EINVAL;
 		}
	}

	/* Queue depth must be power of 2, otherwise will be aligned up */
	sq_depth = (nb_desc & (nb_desc - 1)) ?
		   ((u16)(1U << (ilog2(nb_desc) + 1))) : nb_desc;

	/*
	 * Validate number of transmit descriptors.
	 * It must not exceed hardware maximum and minimum.
	 */
	if (sq_depth > HINIC3_MAX_QUEUE_DEPTH ||
		sq_depth < HINIC3_MIN_QUEUE_DEPTH) {
		PMD_DRV_LOG(ERR, "TX queue depth is out of range from %d to %d,"
			    "(nb_desc: %d, q_depth: %d, port: %d queue: %d)",
			    HINIC3_MIN_QUEUE_DEPTH, HINIC3_MAX_QUEUE_DEPTH,
			    (int)nb_desc, (int)sq_depth,
			    (int)dev->data->port_id, (int)qid);
		return -EINVAL;
	}

	/*
	 * The TX descriptor ring will be cleaned after txq->tx_free_thresh
	 * descriptors are used or if the number of descriptors required
	 * to transmit a packet is greater than the number of free TX
	 * descriptors.
	 * The following constraints must be satisfied:
	 *  -tx_free_thresh must be greater than 0.
	 *  -tx_free_thresh must be less than the size of the ring minus 1.
	 * When set to zero use default values.
	 */
	tx_free_thresh = (u16)((tx_conf->tx_free_thresh) ?
		tx_conf->tx_free_thresh : HINIC3_DEFAULT_TX_FREE_THRESH);
	if (tx_free_thresh >= (sq_depth - 1)) {
		PMD_DRV_LOG(ERR, "tx_free_thresh must be less than the number of tx "
			    "descriptors minus 1, tx_free_thresh: %u port: %d queue: %d",
			    (unsigned int)tx_free_thresh,
			    (int)dev->data->port_id, (int)qid);
		return -EINVAL;
	}

	txq = rte_zmalloc_socket("hinic3_tx_queue", sizeof(struct hinic3_txq),
				 RTE_CACHE_LINE_SIZE, (int)socket_id);
	if (!txq) {
		PMD_DRV_LOG(ERR, "Allocate txq[%d] failed, dev_name: %s",
			    qid, dev->data->name);
		return -ENOMEM;
	}
	nic_dev->txqs[qid] = txq;
	txq->nic_dev = nic_dev;
	txq->q_id = qid;
	txq->q_depth = sq_depth;
	txq->q_mask = sq_depth - 1;
	txq->cons_idx = 0;
	txq->prod_idx = 0;
	txq->wqebb_shift = HINIC3_SQ_WQEBB_SHIFT;
	txq->wqebb_size = (u16)BIT(txq->wqebb_shift);
	txq->tx_free_thresh = tx_free_thresh;
	txq->owner = 1;
	txq->nic_type = (u8)nic_dev->nic_type;
	txq->non_tso_max_pkt_len = 
		!IS_SP230_NIC(nic_dev) ? MAX_SINGLE_SGE_SIZE : HINIC3_MAX_JUMBO_FRAME_SIZE;
	txq->tx_free_loop = nic_dev->config.tx_free_loop;
	if (nic_dev->dcb->dcb_on)
		txq->cos = nic_dev->dcb->txq_cos[qid];
	else {
		if (!ODD_NUMBER_QUEUE_ID(qid) &&
			hinic3_cmd_vf_lag(nic_dev->hwdev, hinic3_global_func_id(nic_dev->hwdev), HINIC3_CMD_OPCODE_GET) == 1)
			txq->cos = SELECT_OTHER_COS_ID(nic_dev->default_cos);
		else
			txq->cos = nic_dev->default_cos;
	}

	if (IS_SP230_NIC(nic_dev))
			txq->cos = nic_dev->cos_map[(int)(txq->cos) & nic_dev->cos_mask];

	txq->tx_wqe_compact_task = HINIC3_SUPPORT_TX_WQE_COMPACT_TASK(nic_dev);

	err = hinic3_tx_queue_dma_create(dev, txq, qid, socket_id);
	if (err)
		return -ENOMEM;

	/* Record txq pointer in rte_eth tx_queues */
	dev->data->tx_queues[qid] = txq;

	return 0;
}

#ifndef DPDK_21_11
static void hinic3_rx_queue_release(void *queue)
{
	struct hinic3_rxq *rxq = queue;
#else
static void hinic3_rx_queue_release(struct rte_eth_dev *dev, uint16_t queue_id)
{
	if (dev == NULL || dev->data == NULL || dev->data->rx_queues == NULL) {
		PMD_DRV_LOG(WARNING, "rx queue is null when release");
		return;
	}
	if (queue_id >= dev->data->nb_rx_queues) {
		PMD_DRV_LOG(WARNING, "eth_dev: %s, rx queue id: %u is illegal",
			dev->data->name, queue_id);
		return;
	}
	struct hinic3_rxq *rxq = dev->data->rx_queues[queue_id];
#endif
	struct hinic3_nic_dev *nic_dev = NULL;
	int err;

	if (!rxq) {
		PMD_DRV_LOG(WARNING, "Rxq is null when release");
		return;
	}

	nic_dev = rxq->nic_dev;

	hinic3_free_rxq_mbufs(rxq);

	/* Free the padding allocated for the vector RX path. */
	if (rxq->nic_dev->vec_allowed)
		hinic3_free_rxq_padding(rxq);

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
		if (nic_dev->fd < 0) {
			PMD_DRV_LOG(WARNING, "NIC device queue release fd < 0. fd = %d", nic_dev->fd);
			goto release_resources;
		}

		if (rxq->q_id == 0 && nic_dev->hwdev->qpool_qgrp_id != 0) {
			err = hinic3_release_template(nic_dev);
			if (err < 0) {
				PMD_DRV_LOG(WARNING, "NIC device queue release template err, err = %d", err);
				goto release_resources;
			}
		}

		err = hinic3_release_user_queue(nic_dev, rxq->q_id);
		if (err < 0) {
			PMD_DRV_LOG(WARNING, "NIC device queue release user queue err, err = %d", err);
			goto release_resources;
		}
	}
release_resources:
	if (!rxq->is_hairpin) {
		if (nic_dev->config.rx_cqe_compact_en) {
			hinic3_memzone_free(rxq->ci_mz);
			rte_free(rxq->cqe_addrs);
		} else {
			hinic3_memzone_free(rxq->cqe_mz);
		}
		hinic3_memzone_free(rxq->rq_mz);
		hinic3_memzone_free(rxq->pi_mz);

		rte_free(rxq->rx_info);
		rxq->rx_info = NULL;
	}

	nic_dev->rxqs[rxq->q_id] = NULL;
	rte_free(rxq);
#ifdef DPDK_21_11
	dev->data->rx_queues[queue_id] = NULL;
#endif
}

#ifndef DPDK_21_11
static void hinic3_tx_queue_release(void *queue)
{
	struct hinic3_txq *txq = queue;
#else
static void hinic3_tx_queue_release(struct rte_eth_dev *dev, uint16_t queue_id)
{
	if (dev == NULL || dev->data == NULL || dev->data->tx_queues == NULL) {
		PMD_DRV_LOG(WARNING, "tx queue is null when release");
		return;
	}
	if (queue_id >= dev->data->nb_tx_queues) {
		PMD_DRV_LOG(WARNING, "eth_dev: %s, tx queue id: %u is illegal",
			dev->data->name, queue_id);
		return;
	}
	struct hinic3_txq *txq = dev->data->tx_queues[queue_id];
#endif
	struct hinic3_nic_dev *nic_dev = NULL;

	if (!txq) {
		PMD_DRV_LOG(WARNING, "Txq is null when release");
		return;
	}
	PMD_DRV_LOG(INFO, "%s txq_idx:%d queue release.\n", txq->nic_dev->dev_name, txq->q_id);
	nic_dev = txq->nic_dev;

	hinic3_free_txq_mbufs(txq);

	if (!txq->is_hairpin) {
		rte_free(txq->tx_info);
		txq->tx_info = NULL;

		hinic3_memzone_free(txq->sq_mz);

		hinic3_memzone_free(txq->ci_mz);
	}

	nic_dev->txqs[txq->q_id] = NULL;
	rte_free(txq);
#ifdef DPDK_21_11
	dev->data->tx_queues[queue_id] = NULL;
#endif
}

static int hinic3_dev_rx_queue_start(__rte_unused struct rte_eth_dev *dev,
				     __rte_unused uint16_t rq_id)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_rxq *rxq = NULL;
	int rc;

	if (rq_id < dev->data->nb_rx_queues) {
		rxq = dev->data->rx_queues[rq_id];

		rc = hinic3_start_rq(dev, rxq);
		if (rc) {
			PMD_DRV_LOG(ERR, "Start rx queue failed, eth_dev:%s, queue_idx:%d",
					dev->data->name, rq_id);
			return rc;
		}

		dev->data->rx_queue_state[rq_id] = RTE_ETH_QUEUE_STATE_STARTED;
	}

	if (!IS_QPOOL_MODE(nic_dev->hwdev) && !IS_SP230_NIC(nic_dev)) {
 		rc = hinic3_enable_rxq_fdir_filter(dev, (u32)rq_id, (u32)true);
 		if (rc) {
 			PMD_DRV_LOG(ERR, "Failed to enable rq : %d fdir filter.", rq_id);
 			return rc;
 		}
 	}

	return 0;
}

static int hinic3_dev_rx_queue_stop(__rte_unused struct rte_eth_dev *dev,
				    __rte_unused uint16_t rq_id)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_rxq *rxq = NULL;
	int rc;

	if (rq_id < dev->data->nb_rx_queues) {
		rxq = dev->data->rx_queues[rq_id];

		rc = hinic3_stop_rq(dev, rxq);
		if (rc) {
			PMD_DRV_LOG(ERR, "Stop rx queue failed, eth_dev:%s, queue_idx:%d",
					dev->data->name, rq_id);
			return rc;
		}

		dev->data->rx_queue_state[rq_id] = RTE_ETH_QUEUE_STATE_STOPPED;
	}

	if (!IS_QPOOL_MODE(nic_dev->hwdev) && !IS_SP230_NIC(nic_dev)) {
 		rc = hinic3_enable_rxq_fdir_filter(dev, (u32)rq_id, (u32)false);
 		if (rc) {
 			PMD_DRV_LOG(ERR, "Failed to disable rq : %d fdir filter.", rq_id);
 			return rc;
 		}
 	}

	return 0;
}

static int hinic3_dev_tx_queue_start(__rte_unused struct rte_eth_dev *dev,
				     __rte_unused uint16_t sq_id)
{
	struct hinic3_txq *txq = NULL;

	PMD_DRV_LOG(INFO, "Start tx queue, eth_dev:%s, queue_idx:%d",
		   dev->data->name, sq_id);

	if (sq_id >= dev->data->nb_tx_queues) {
		PMD_DRV_LOG(ERR, "sq_id %u exceeds nb_tx_queues %u",
			    sq_id, dev->data->nb_tx_queues);
		return -EINVAL;
	}

	txq = dev->data->tx_queues[sq_id];
	if (txq == NULL) {
		PMD_DRV_LOG(ERR, "txq[%u] is NULL", sq_id);
		return -EINVAL;
	}
	HINIC3_SET_TXQ_STARTED(txq);
	dev->data->tx_queue_state[sq_id] = RTE_ETH_QUEUE_STATE_STARTED;
	return 0;
}

static int hinic3_dev_tx_queue_stop(__rte_unused struct rte_eth_dev *dev,
				    __rte_unused uint16_t sq_id)
{
	struct hinic3_txq *txq = NULL;
	int rc;

	if (sq_id < dev->data->nb_tx_queues) {
		txq = dev->data->tx_queues[sq_id];
		rc = hinic3_stop_sq(txq);
		if (rc) {
			PMD_DRV_LOG(ERR, "Stop tx queue failed, eth_dev:%s, queue_idx:%d",
				   dev->data->name, sq_id);
			return rc;
		}

		HINIC3_SET_TXQ_STOPPED(txq);
		dev->data->tx_queue_state[sq_id] = RTE_ETH_QUEUE_STATE_STOPPED;
	}

	return 0;
}

int hinic3_dev_rx_queue_intr_enable(struct rte_eth_dev *dev,
				    uint16_t queue_id)
{
	struct rte_pci_device *pci_dev = RTE_ETH_DEV_TO_PCI(dev);
	struct rte_intr_handle *intr_handle = PCI_DEV_TO_INTR_HANDLE(pci_dev);
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u16 msix_intr;

	if (!rte_intr_dp_is_en(intr_handle) || !intr_handle->intr_vec)
		return 0;

	if (IS_SP230_NIC(nic_dev) && !dev->data->dev_conf.intr_conf.rxq)
		return 0;

	if (queue_id >= dev->data->nb_rx_queues)
		return -EINVAL;

	msix_intr = (u16)intr_handle->intr_vec[queue_id];
	hinic3_set_msix_auto_mask_state(nic_dev->hwdev, msix_intr,
					HINIC3_SET_MSIX_AUTO_MASK);
	hinic3_set_msix_state(nic_dev->hwdev, msix_intr, HINIC3_MSIX_ENABLE);

	return 0;
}

int hinic3_dev_rx_queue_intr_disable(struct rte_eth_dev *dev, uint16_t queue_id)
{
	struct rte_pci_device *pci_dev = RTE_ETH_DEV_TO_PCI(dev);
	struct rte_intr_handle *intr_handle = PCI_DEV_TO_INTR_HANDLE(pci_dev);
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u16 msix_intr;

	if (!rte_intr_dp_is_en(intr_handle) || !intr_handle->intr_vec)
		return 0;

	if (queue_id >= dev->data->nb_rx_queues)
		return -EINVAL;

	msix_intr = (u16)intr_handle->intr_vec[queue_id];
	hinic3_set_msix_auto_mask_state(nic_dev->hwdev, msix_intr,
					HINIC3_CLR_MSIX_AUTO_MASK);
	hinic3_set_msix_state(nic_dev->hwdev, msix_intr, HINIC3_MSIX_DISABLE);
	hinic3_misx_intr_clear_resend_bit(nic_dev->hwdev, msix_intr, MSIX_RESEND_TIMER_CLEAR);

	return 0;
}

#ifndef DPDK_20_11
static uint32_t hinic3_dev_rx_queue_count(__rte_unused struct rte_eth_dev *dev,
					  __rte_unused uint16_t rq_id)
{
	return 0;
}

static int hinic3_dev_rx_descriptor_done(__rte_unused void *rq,
					 __rte_unused uint16_t offset)
{
	return 0;
}

static int hinic3_dev_rx_descriptor_status(__rte_unused void *rx_queue,
					   __rte_unused uint16_t offset)
{
	return 0;
}

static int hinic3_dev_tx_descriptor_status(__rte_unused void *tx_queue,
					   __rte_unused uint16_t offset)
{
	return 0;
}
#endif

static int hinic3_set_lro(struct hinic3_nic_dev *nic_dev, struct rte_eth_conf *dev_conf)
{
	bool lro_en;
	int max_lro_size, lro_max_pkt_len;
	int err;

	/* Config lro */
	lro_en = (dev_conf->rxmode.offloads & RTE_ETH_RX_OFFLOAD_TCP_LRO) &&
			  (nic_dev->feature_cap & NIC_F_LRO);
	PMD_DRV_LOG(DEBUG, "lro is %d.", lro_en);
	max_lro_size = (int)(dev_conf->rxmode.max_lro_pkt_size);
	lro_max_pkt_len = max_lro_size / HINIC3_LRO_UNIT_WQE_SIZE ?
		      max_lro_size / HINIC3_LRO_UNIT_WQE_SIZE : 1;

	PMD_DRV_LOG(INFO, "max_lro_size: %d, rx_buff_len: %d, lro_max_pkt_len: %d",
		    max_lro_size, nic_dev->rx_buff_len, lro_max_pkt_len);
	PMD_DRV_LOG(INFO, "max_rx_pkt_len: %d", HINIC3_MAX_RX_PKT_LEN(dev_conf->rxmode));
	err = hinic3_set_rx_lro_state(nic_dev->hwdev, lro_en,
				      HINIC3_LRO_DEFAULT_TIME_LIMIT,
				      lro_max_pkt_len);
	if (err) {
		PMD_DRV_LOG(ERR, "Set lro state failed, err: %d", err);
	}
	return err;
}

static int hinic3_set_vlan(struct rte_eth_dev *dev, struct rte_eth_conf *dev_conf)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	bool vlan_filter, vlan_strip;
	int err;

	/* Config vlan filter */
	vlan_filter = dev_conf->rxmode.offloads & RTE_ETH_RX_OFFLOAD_VLAN_FILTER ?
		      true : false;

	err = hinic3_set_vlan_fliter(nic_dev->hwdev, vlan_filter);
	if (err) {
		PMD_DRV_LOG(ERR, "Config vlan filter failed, device: %s, port_id: %d, err: %d",
			    nic_dev->dev_name, dev->data->port_id, err);
		return err;
	}

	/* Config vlan stripping */
	vlan_strip = dev_conf->rxmode.offloads & RTE_ETH_RX_OFFLOAD_VLAN_STRIP ?
		     true : false;

	err = hinic3_set_rx_vlan_offload(nic_dev->hwdev, vlan_strip);
	if (err) {
		PMD_DRV_LOG(ERR, "Config vlan strip failed, device: %s, port_id: %d, err: %d",
			    nic_dev->dev_name, dev->data->port_id, err);
	}

	return err;
}

static int hinic3_set_rxtx_configure(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct rte_eth_conf *dev_conf = &dev->data->dev_conf;
	struct rte_eth_rss_conf *rss_conf = NULL;
	int err;

	/* Config rx mode */
	err = hinic3_set_rx_mode(nic_dev->hwdev, HINIC3_DEFAULT_RX_MODE);
	if (err) {
		PMD_DRV_LOG(ERR, "Set rx_mode: 0x%x failed",
			    HINIC3_DEFAULT_RX_MODE);
		return err;
	}
	nic_dev->rx_mode = HINIC3_DEFAULT_RX_MODE;

	/* Config rx checksum offload */
	if ((dev_conf->rxmode.offloads & RTE_ETH_RX_OFFLOAD_CHECKSUM) &&
	    !(nic_dev->feature_cap & NIC_F_RX_CSUM_DIS_BIT))
		nic_dev->rx_csum_en = HINIC3_DEFAULT_RX_CSUM_OFFLOAD;

	err = hinic3_set_lro(nic_dev, dev_conf);
	if (err) {
		PMD_DRV_LOG(ERR, "Set lro failed");
		return err;
	}
	/* Config RSS */
	if ((dev_conf->rxmode.mq_mode & RTE_ETH_MQ_RX_RSS_FLAG) &&
		nic_dev->num_rqs > 1) {
		rss_conf = &(dev_conf->rx_adv_conf.rss_conf);
		err = hinic3_update_rss_config(dev, rss_conf);
		if (err) {
			PMD_DRV_LOG(ERR, "Set rss config failed, err: %d", err);
			return err;
		}

		if (nic_dev->dcb->dcb_on) {
			err = hinic3_dcb_rss_init(nic_dev, nic_dev->dcb->dcb_on);
			if (err) {
				PMD_DRV_LOG(ERR, "Set dcb rss config failed, err: %d", err);
				return err;
			}
		}
	}

	err = hinic3_set_vlan(dev, dev_conf);
	if (err) {
		PMD_DRV_LOG(ERR, "Set vlan failed, err: %d", err);
		return err;
	}

	hinic3_init_rx_queue_list(nic_dev);

	return 0;
}

static void hinic3_remove_rxtx_configure(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u8 prio_tc[HINIC3_DCB_UP_MAX] = {0};

	hinic3_set_rx_mode(nic_dev->hwdev, 0);

	if (nic_dev->rss_state == HINIC3_RSS_ENABLE) {
		hinic3_rss_cfg(nic_dev->hwdev, HINIC3_RSS_DISABLE, 0, prio_tc);
		hinic3_rss_template_free(nic_dev->hwdev, 0);
		nic_dev->rss_state = HINIC3_RSS_DISABLE;
	}
}

static bool hinic3_find_vlan_filter(struct hinic3_nic_dev *nic_dev,
				    uint16_t vlan_id)
{
	u32 vid_idx, vid_bit;

	vid_idx = HINIC3_VFTA_IDX(vlan_id);
	vid_bit = HINIC3_VFTA_BIT(vlan_id);

	return (nic_dev->vfta[vid_idx] & vid_bit) ? true : false;
}

static void hinic3_store_vlan_filter(struct hinic3_nic_dev *nic_dev,
					u16 vlan_id, bool on)
{
	u32 vid_idx, vid_bit;

	vid_idx = HINIC3_VFTA_IDX(vlan_id);
	vid_bit = HINIC3_VFTA_BIT(vlan_id);

	if (on)
		nic_dev->vfta[vid_idx] |= vid_bit;
	else
		nic_dev->vfta[vid_idx] &= ~vid_bit;
}

static void hinic3_remove_all_vlanid(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	int vlan_id;
	u16 func_id;

	func_id = hinic3_global_func_id(nic_dev->hwdev);

	for (vlan_id = 1; vlan_id < RTE_ETHER_MAX_VLAN_ID; vlan_id++) {
		if (hinic3_find_vlan_filter(nic_dev, vlan_id)) {
			hinic3_del_vlan(nic_dev->hwdev, vlan_id, func_id);
			hinic3_store_vlan_filter(nic_dev, vlan_id, false);
		}
	}
}

static void hinic3_disable_interrupt(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct rte_pci_device *pci_dev = RTE_ETH_DEV_TO_PCI(dev);

	if (!hinic3_get_bit(HINIC3_DEV_INIT, &nic_dev->dev_status))
		return;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 		rte_intr_callback_unregister(PCI_DEV_TO_INTR_HANDLE(pci_dev),
 					     hinic3_dev_interrupt_handler_qpool, (void *)dev);
 	} else {
 		/* disable rte interrupt */
 		rte_intr_disable(PCI_DEV_TO_INTR_HANDLE(pci_dev));
 		rte_intr_callback_unregister(PCI_DEV_TO_INTR_HANDLE(pci_dev),
 					     hinic3_dev_interrupt_handler, (void *)dev);
 	}
}

static void hinic3_enable_interrupt(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct rte_pci_device *pci_dev = RTE_ETH_DEV_TO_PCI(dev);

	if (!hinic3_get_bit(HINIC3_DEV_INIT, &nic_dev->dev_status))
		return;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 		rte_intr_callback_register(PCI_DEV_TO_INTR_HANDLE(pci_dev),
 					   hinic3_dev_interrupt_handler_qpool, (void *)dev);
 	} else {
 		/* enable rte interrupt */
 		rte_intr_enable(PCI_DEV_TO_INTR_HANDLE(pci_dev));
 		rte_intr_callback_register(PCI_DEV_TO_INTR_HANDLE(pci_dev),
 					   hinic3_dev_interrupt_handler, (void *)dev);
 	}
}

#define HINIC3_RX_VEC_START RTE_INTR_VEC_RXTX_OFFSET

/* dp interrupt msix attribute */
#define HINIC3_TXRX_MSIX_PENDING_LIMIT       2
#define HINIC3_TXRX_MSIX_COALESC_TIMER       2
#define HINIC3_TXRX_MSIX_RESEND_TIMER_CFG    7

static int hinic3_init_rxq_msix_attr(void *hwdev, u16 msix_index)
{
	struct interrupt_info info = { 0 };
	int err;

	info.lli_set = 0;
	info.interrupt_coalesc_set = 1;
	info.pending_limt = HINIC3_TXRX_MSIX_PENDING_LIMIT;
	info.coalesc_timer_cfg = HINIC3_TXRX_MSIX_COALESC_TIMER;
	info.resend_timer_cfg = HINIC3_TXRX_MSIX_RESEND_TIMER_CFG;

	info.msix_index = msix_index;
	err = hinic3_set_interrupt_cfg(hwdev, info);
	if (err) {
		PMD_DRV_LOG(ERR, "Set msix attr failed, msix_index %d\n",
			    msix_index);
		return -EFAULT;
	}

	return 0;
}

static void hinic3_deinit_rxq_intr(struct rte_eth_dev *dev)
{
	struct rte_intr_handle *intr_handle = dev->intr_handle;

	rte_intr_efd_disable(intr_handle);
	if (intr_handle->intr_vec) {
		rte_free(intr_handle->intr_vec);
		intr_handle->intr_vec = NULL;
	}
}

static int hinic3_init_rxq_intr(struct rte_eth_dev *dev)
{
	struct rte_intr_handle *intr_handle = NULL;
	struct hinic3_nic_dev *nic_dev = NULL;
	struct hinic3_rxq *rxq = NULL;
	u32 nb_rx_queues, i;
	int err;

	intr_handle = dev->intr_handle;
	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);

	if (!IS_SP230_NIC(nic_dev) && !dev->data->dev_conf.intr_conf.rxq)
		return 0;

	if (!rte_intr_cap_multiple(intr_handle)) {
		PMD_DRV_LOG(ERR, "Rx queue interrupts require MSI-X interrupts"
			" (vfio-pci driver)\n");
		return -ENOTSUP;
	}

	nb_rx_queues = dev->data->nb_rx_queues;
	err = rte_intr_efd_enable(intr_handle, nb_rx_queues);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to enable event fds for Rx queue interrupts\n");
		return err;
	}

	intr_handle->intr_vec = rte_zmalloc("hinic_intr_vec",
					    nb_rx_queues * sizeof(int), 0);
	if (intr_handle->intr_vec == NULL) {
		PMD_DRV_LOG(ERR, "Failed to allocate intr_vec\n");
		rte_intr_efd_disable(intr_handle);
		return -ENOMEM;
	}
#ifdef DPDK_21_11
	intr_handle->vec_list_size = nb_rx_queues;
#endif
	for (i = 0; i < nb_rx_queues; i++)
		intr_handle->intr_vec[i] = (int)(i + HINIC3_RX_VEC_START);

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		rxq = dev->data->rx_queues[i];
		rxq->dp_intr_en = 1;
		rxq->msix_entry_idx = (u16)intr_handle->intr_vec[i];

		err = hinic3_init_rxq_msix_attr(nic_dev->hwdev,
						rxq->msix_entry_idx);
		if (err) {
			hinic3_deinit_rxq_intr(dev);
			return err;
		}
	}

	return 0;
}

static int hinic3_init_sw_rxtxqs(struct hinic3_nic_dev *nic_dev)
{
	u32 txq_size;
	u32 rxq_size;

	/* Allocate software txq array */
	txq_size = nic_dev->max_sqs * sizeof(*nic_dev->txqs);
	nic_dev->txqs = rte_zmalloc("hinic3_txqs", txq_size,
				    RTE_CACHE_LINE_SIZE);
	if (!nic_dev->txqs) {
		PMD_DRV_LOG(ERR, "Allocate txqs failed");
		return -ENOMEM;
	}

	/* Allocate software rxq array */
	rxq_size = nic_dev->max_rqs * sizeof(*nic_dev->rxqs);
	nic_dev->rxqs = rte_zmalloc("hinic3_rxqs", rxq_size,
				    RTE_CACHE_LINE_SIZE);
	if (!nic_dev->rxqs) {
		/* Free txqs */
		rte_free(nic_dev->txqs);
		nic_dev->txqs = NULL;

		PMD_DRV_LOG(ERR, "Allocate rxqs failed");
		return -ENOMEM;
	}

	return 0;
}

static void hinic3_deinit_sw_rxtxqs(struct hinic3_nic_dev *nic_dev)
{
	rte_free(nic_dev->txqs);
	nic_dev->txqs = NULL;

	rte_free(nic_dev->rxqs);
	nic_dev->rxqs = NULL;
}

static void hinic3_disable_queue_intr(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct rte_intr_handle *intr_handle = dev->intr_handle;
	int msix_intr;
	int i;

	if (intr_handle->intr_vec == NULL) {
		return;
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		msix_intr = intr_handle->intr_vec[i];
		hinic3_set_msix_state(nic_dev->hwdev, (u16)msix_intr, HINIC3_MSIX_DISABLE);
		hinic3_misx_intr_clear_resend_bit(nic_dev->hwdev, (u16)msix_intr, MSIX_RESEND_TIMER_CLEAR);
	}

	return;
}

static int hinic3_refill_hairpinq(struct rte_eth_dev *dev)
{
	struct hinic3_rxq *rxq = NULL;
	struct hinic3_txq *txq = NULL;
	struct rte_eth_hairpin_conf conf;
	int ret;
	int i;
#ifdef DPDK_20_11
	conf.manual_bind = 1;
	conf.tx_explicit = 1;
#endif
#ifdef DPDK_22_11
	conf.use_locked_device_memory = 0;
	conf.use_rte_memory = 0;
	conf.force_memory = 0;
#endif
	conf.peer_count = 0;
	for (i=0; i < dev->data->nb_rx_queues; i++) {
		rxq = dev->data->rx_queues[i];
		if (rxq == NULL) {
			ret = hinic3_rx_hairpin_queue_setup(dev, i, HINIC3_MIN_QUEUE_DEPTH, &conf);
			if (ret != 0)
				return ret;
		}
	}
	for (i=0; i < dev->data->nb_tx_queues; i++) {
		txq = dev->data->tx_queues[i];
		if (txq == NULL) {
			ret = hinic3_tx_hairpin_queue_setup(dev, i, HINIC3_MIN_QUEUE_DEPTH, &conf);
			if (ret != 0)
				return ret;
		}
	}
	return 0;
}

static void hinic3_print_hairpin_map(struct rte_eth_dev *dev)
{
	struct hinic3_rxq *rxq = NULL;
	struct rte_eth_hairpin_conf *conf;
	int i;
	for (i=0; i < dev->data->nb_rx_queues; i++) {
		rxq = dev->data->rx_queues[i];
		if (rxq == NULL || !rxq->is_hairpin)
			continue;
		conf = &rxq->hairpin_conf;
		if (conf->peer_count == 0)
			PMD_DRV_LOG(INFO, "Port %u rxq %u usable", dev->data->port_id, i);
		else
			PMD_DRV_LOG(INFO, "Port %u rxq %u -> Port %u txq %u",
						dev->data->port_id, i, conf->peers[0].port, conf->peers[0].queue);
	}
}


/**
 * SW RSS parse failure log (debug only).
 *
 * A -1 return includes the normal fallback case of "not a VXLAN-GPE packet",
 * so per-packet logging would flood the log under mixed traffic. Delegate to
 * the common rate-limited log with a private limit of one message per second.
 */
static void hinic3_sw_rss_parse_fail_log(const char *reason,
					 uint16_t pkt_len,
					 uint16_t offset)
{
	static uint64_t last_tsc;
	static uint64_t interval_tsc = 0;

	if (unlikely(interval_tsc == 0))
		interval_tsc = rte_get_tsc_hz();

	HINIC3_LOG_LIMITED(RTE_LOG_DEBUG, &last_tsc, interval_tsc,
			   "SW RSS parse failed: %s, pkt_len: %u, offset: %u",
			   reason, (unsigned int)pkt_len, (unsigned int)offset);
}

/**
 * Parse the 4-tuple following the IP header and compute the SW RSS hash.
 *
 * Compared with the old implementation that first filled a full-length tuple
 * (HINIC3_SW_RSS_HASH_KEY_MAX_LEN) and then hashed it as a whole, only the
 * valid fields are hashed here per address family:
 *   IPv4: src(4)+dst(4)+sport(2)+dport(2) = 12B
 *   IPv6: src(16)+dst(16)+sport(2)+dport(2) = 36B
 * This shortens the CRC input and avoids zero padding / uninitialized reads of
 * the high part of the tuple in the IPv4 case.
 *
 * @return 0 on success (*hash is valid), -1 on parse failure
 */
static int hinic3_sw_rss_parse_transport(const uint8_t *pkt,
						uint16_t pkt_len, uint16_t offset,
						uint32_t *hash)
{
	uint8_t key[HINIC3_SW_RSS_HASH_KEY_MAX_LEN];
	uint8_t version;
	uint8_t next_proto;
	uint16_t ip_hdr_len;
	uint16_t key_len;
	uint16_t l4_off;

	/* The minimum IPv4 header is 20B; one bounds check covers both the
	 * version byte and the port read. */
	if (unlikely(offset + sizeof(struct rte_ipv4_hdr) > pkt_len)) {
		hinic3_sw_rss_parse_fail_log("L3 header truncated",
					     pkt_len, offset);
		return -1;
	}

	version = pkt[offset] >> HINIC3_SW_RSS_IP_VERSION_SHIFT;
	if (likely(version == IPV4_VERSION)) {
		const struct rte_ipv4_hdr *ip4 =
			(const struct rte_ipv4_hdr *)(pkt + offset);
		ip_hdr_len = HINIC3_SW_RSS_IPV4_HDR_LEN(ip4);
		if (unlikely(ip_hdr_len < sizeof(struct rte_ipv4_hdr))) {
			hinic3_sw_rss_parse_fail_log("invalid IPv4 IHL",
						     pkt_len, offset);
			return -1;
		}
		/* src/dst are contiguous in the IPv4 header, fetch both at once */
		rte_memcpy(key, &ip4->src_addr,
			   HINIC3_SW_RSS_IPV4_ADDR_PAIR_LEN);
		key_len = HINIC3_SW_RSS_IPV4_ADDR_PAIR_LEN;
		next_proto = ip4->next_proto_id;
	} else if (version == IPV6_VERSION) {
		const struct rte_ipv6_hdr *ip6 =
			(const struct rte_ipv6_hdr *)(pkt + offset);
		if (unlikely(offset + sizeof(struct rte_ipv6_hdr) > pkt_len)) {
			hinic3_sw_rss_parse_fail_log("IPv6 header truncated",
						     pkt_len, offset);
			return -1;
		}
		rte_memcpy(key, HINIC3_IPV6_HDR_SRC_ADDR(ip6),
			   HINIC3_SW_RSS_IPV6_ADDR_LEN);
		rte_memcpy(key + HINIC3_SW_RSS_IPV6_ADDR_LEN,
			   HINIC3_IPV6_HDR_DST_ADDR(ip6),
			   HINIC3_SW_RSS_IPV6_ADDR_LEN);
		key_len = HINIC3_SW_RSS_IPV6_ADDR_PAIR_LEN;
		next_proto = ip6->proto;
		ip_hdr_len = sizeof(struct rte_ipv6_hdr);
	} else {
		hinic3_sw_rss_parse_fail_log("unsupported IP version",
					     pkt_len, offset);
		return -1;
	}

	l4_off = offset + ip_hdr_len;
	/* TCP/UDP ports sit at the same offset in the transport header, so only
	 * the port pair is fetched */
	if (next_proto == IPPROTO_TCP || next_proto == IPPROTO_UDP) {
		if (unlikely(l4_off + HINIC3_SW_RSS_L4_PORT_PAIR_LEN >
			     pkt_len)) {
			hinic3_sw_rss_parse_fail_log("L4 ports truncated",
						     pkt_len, l4_off);
			return -1;
		}
		rte_memcpy(key + key_len, pkt + l4_off,
			   HINIC3_SW_RSS_L4_PORT_PAIR_LEN);
		key_len += HINIC3_SW_RSS_L4_PORT_PAIR_LEN;
	}

	*hash = rte_hash_crc(key, key_len, 0);
	return 0;
}

/**
 * Parse the inner header of a VXLAN-GPE packet and compute the SW RSS hash.
 *
 * Supports any combination of outer/inner IPv4 and IPv6:
 *   VXLAN-GPE next_protocol: 0x01=IPv4, 0x02=IPv6, 0x03=Ethernet (containing
 *   IPv4/IPv6), 0x04=NSH (containing IPv4/IPv6)
 *
 * @param m        mbuf pointer
 * @param hash     output: hash value used for distribution
 * @return         0 on success, -1 on parse failure (not VXLAN-GPE or invalid
 *                 packet)
 */
static inline int hinic3_parse_vxlan_gpe_inner(struct rte_mbuf *m,
					       uint32_t *hash)
{
	const uint8_t *pkt = rte_pktmbuf_mtod(m, const uint8_t *);
	uint16_t pkt_len = rte_pktmbuf_data_len(m);
	uint16_t offset = sizeof(struct rte_ether_hdr);
	uint8_t version;
	uint8_t next_protocol;

	/* Outer IP header: IPv4 or IPv6. Check bounds once using the minimum
	 * IPv4 header length; this covers both the version byte read and the full
	 * header access of the IPv4 branch. */
	if (unlikely(pkt_len < offset + sizeof(struct rte_ipv4_hdr))) {
		hinic3_sw_rss_parse_fail_log("outer L3 truncated",
					     pkt_len, offset);
		return -1;
	}

	version = pkt[offset] >> HINIC3_SW_RSS_IP_VERSION_SHIFT;
	if (likely(version == IPV4_VERSION)) {
		const struct rte_ipv4_hdr *ip4 =
			(const struct rte_ipv4_hdr *)(pkt + offset);
		uint16_t ihl = HINIC3_SW_RSS_IPV4_HDR_LEN(ip4);

		if (unlikely(ihl < sizeof(struct rte_ipv4_hdr))) {
			hinic3_sw_rss_parse_fail_log("outer IPv4 IHL invalid",
						     pkt_len, offset);
			return -1;
		}
		if (unlikely(ip4->next_proto_id != IPPROTO_UDP)) {
			hinic3_sw_rss_parse_fail_log("outer proto not UDP",
						     pkt_len, offset);
			return -1;
		}
		offset += ihl;
	/* Fixed ipv6 len, not available for variable len */
	} else if (version == IPV6_VERSION) {
		const struct rte_ipv6_hdr *ip6 =
			(const struct rte_ipv6_hdr *)(pkt + offset);

		if (unlikely(pkt_len < offset + sizeof(struct rte_ipv6_hdr))) {
			hinic3_sw_rss_parse_fail_log("outer IPv6 truncated",
						     pkt_len, offset);
			return -1;
		}
		if (unlikely(ip6->proto != IPPROTO_UDP)) {
			hinic3_sw_rss_parse_fail_log("outer proto not UDP",
						     pkt_len, offset);
			return -1;
		}
		offset += sizeof(struct rte_ipv6_hdr);
	} else {
		hinic3_sw_rss_parse_fail_log("outer L3 version unsupported",
					     pkt_len, offset);
		return -1;
	}

	/* Outer UDP header + VXLAN-GPE header; one bounds check covers both.
	 * next_protocol is at byte [3] of the VXLAN-GPE header. */
	if (unlikely(pkt_len < offset + sizeof(struct rte_udp_hdr) +
		     HINIC3_VXLAN_GPE_HDR_LEN)) {
		hinic3_sw_rss_parse_fail_log("VXLAN-GPE header truncated",
					     pkt_len, offset);
		return -1;
	}
	offset += sizeof(struct rte_udp_hdr);
	next_protocol = pkt[offset + HINIC3_VXLAN_GPE_NEXT_PROTO_OFFSET];
	offset += HINIC3_VXLAN_GPE_HDR_LEN;

	/* Locate the inner IP according to the VXLAN-GPE next_protocol:
	 *   0x01=IPv4, 0x02=IPv6, 0x03=Ethernet (containing IPv4/IPv6),
	 *   0x04=NSH (containing IPv4/IPv6)
	 */
	if (next_protocol == HINIC3_SW_RSS_VXLAN_GPE_NEXT_PROTO_ETHERNET) {
		if (unlikely(pkt_len < offset + sizeof(struct rte_ether_hdr))) {
			hinic3_sw_rss_parse_fail_log("inner Ethernet truncated",
						     pkt_len, offset);
			return -1;
		}
		offset += sizeof(struct rte_ether_hdr);
	} else if (next_protocol == HINIC3_SW_RSS_VXLAN_GPE_NEXT_PROTO_NSH) {
		/* NSH (RFC 8300): the Length field is the low 6 bits of the 16-bit
		 * ver_flags_ttl_len and describes the length of the whole NSH header
		 * (base header + SPH + context headers) in 4-byte units. Use it to
		 * skip the NSH header and locate the inner IPv4/IPv6.
		 */
		if (unlikely(pkt_len < offset + HINIC3_NSH_BASE_HDR_LEN)) {
			hinic3_sw_rss_parse_fail_log("NSH header truncated",
						     pkt_len, offset);
			return -1;
		}
		if (unlikely((pkt[offset + HINIC3_NSH_LEN_OFFSET] &
			      HINIC3_NSH_LEN_MASK) < HINIC3_NSH_MIN_LEN_WORDS)) {
			hinic3_sw_rss_parse_fail_log("NSH length invalid",
						     pkt_len, offset);
			return -1;
		}
		offset += (uint16_t)(pkt[offset + HINIC3_NSH_LEN_OFFSET] &
				     HINIC3_NSH_LEN_MASK) << HINIC3_NSH_LEN_SHIFT;
		if (unlikely(offset > pkt_len)) {
			hinic3_sw_rss_parse_fail_log("NSH length exceeds packet",
						     pkt_len, offset);
			return -1;
		}
	}

	/* Inner IP + transport 4-tuple, produce the hash directly */
	return hinic3_sw_rss_parse_transport(pkt, pkt_len, offset, hash);
}

/* Forward declaration: used by trace_hook */
static void hinic3_sw_rss_flush(struct hinic3_nic_dev *nic_dev,
                                struct hinic3_sw_rss_cache *cache,
                                uint16_t target_q);

/**
 * VXLAN-GPE trace hook -- packet parsing + hash distribution
 *
 * Every DPDK core calls this hook after receiving packets; it parses the inner
 * header and distributes the packet to the target queue by hash.
 * Non-VXLAN-GPE packets are distributed to the current core (keeping the
 * original RSS distribution).
 * Distribution is batched: packets are first put into the cache indexed by
 * target queue, and once HINIC3_SW_RSS_CACHE_THRESH is reached they are
 * enqueued in one rte_ring_enqueue_burst, amortizing the contention cost of
 * each enqueue. This hook never frees mbufs; mbufs left over from a failed
 * enqueue are freed by the flush helper.
 * Note: all cores perform HW RX + hash, no longer limited to one dedicated RX
 * core.
 *
 * @param m        mbuf to process
 * @param nic_dev  NIC device structure
 * @param my_qid   queue ID of the current core
 * @param cache    per-target-queue batch caches of this core (num_rqs entries)
 * @return         0 on success
 */
int hinic3_sw_rss_trace_hook(struct rte_mbuf *m,
							 struct hinic3_nic_dev *nic_dev,
							 uint16_t my_qid,
							 struct hinic3_sw_rss_cache *cache)
{
    uint32_t hash;
    uint16_t target_q;

    /* Try to parse the VXLAN-GPE inner header and get the hash directly (no
     * intermediate tuple copy) */
    if (hinic3_parse_vxlan_gpe_inner(m, &hash) == 0) {
        /* Use a bitmask instead of an expensive udiv when num_rqs is a power
         * of 2 */
        if (nic_dev->rss_q_pow2)
            target_q = hash & nic_dev->rss_q_mask;
        else
            target_q = hash % nic_dev->num_rqs;
        m->hash.rss = hash;
        m->ol_flags |= HINIC3_PKT_RX_RSS_HASH;
    } else {
        /* Not a VXLAN-GPE packet, keep distributing to the current core */
        target_q = my_qid;
    }

    /* Cache first: record the timestamp of the first mbuf in this batch, and
     * enqueue the whole batch once the threshold is reached; a cache below the
     * threshold is flushed immediately by the RX exit when the ring is empty
     * (low traffic), and extreme cases are covered by the low-frequency
     * timeout safety net. */
    if (cache[target_q].cnt == 0)
        cache[target_q].last_tsc = rte_get_tsc_cycles();
    cache[target_q].mbufs[cache[target_q].cnt++] = m;
    if (cache[target_q].cnt == HINIC3_SW_RSS_CACHE_THRESH)
        hinic3_sw_rss_flush(nic_dev, &cache[target_q], target_q);

    return 0;
}

/**
 * Enqueue the mbufs of one target queue cache to its ring in a batch.
 * Mbufs that cannot be enqueued because the ring is full are freed.
 */
static void hinic3_sw_rss_flush(struct hinic3_nic_dev *nic_dev,
                                struct hinic3_sw_rss_cache *cache,
                                uint16_t target_q)
{
    /* Load into a local variable first: this prevents the compiler from
     * reloading cache->cnt from memory repeatedly after calls such as
     * rte_pktmbuf_free_bulk. */
    uint16_t cnt = cache->cnt;
    uint16_t n;

    if (cnt == 0)
        return;

    n = rte_ring_enqueue_burst(nic_dev->sw_rss_rings[target_q],
                               (void **)cache->mbufs, cnt, NULL);
    /* Free the mbufs that were not enqueued (in bulk, avoiding the loop cost
     * of per-packet free) and account the drops to the target queue's xstat.
     * Enqueue failure is an abnormal path and multiple RX cores may drop to
     * the same target queue, so accumulate atomically. */
    if (unlikely(n < cnt)) {
        struct hinic3_rxq *target_rxq = nic_dev->rxqs[target_q];

        if (target_rxq)
            __atomic_fetch_add(&target_rxq->rxq_stats.sw_rss_drop_pkts,
                               cnt - n, __ATOMIC_RELAXED);
#ifdef DPDK_21_11
        rte_pktmbuf_free_bulk(&cache->mbufs[n], cnt - n);
#else
        /* rte_pktmbuf_free_bulk() is experimental before DPDK 21.11, so
         * fall back to a plain loop to keep -Werror=deprecated-declarations
         * builds clean. */
        {
            uint16_t i;

            for (i = n; i < cnt; i++)
                rte_pktmbuf_free(cache->mbufs[i]);
        }
#endif
    }

    cache->cnt = 0;
}

/**
 * Flush the expired target queue caches of this core (low-traffic delivery
 * guarantee).
 *
 * Only caches with cnt > 0 whose first mbuf timestamp is older than
 * sw_rss_flush_us are enqueued. Under high traffic the cache reaches
 * HINIC3_SW_RSS_CACHE_THRESH first and is enqueued by trace_hook in a batch;
 * this function only serves low-traffic / traffic-stopped scenarios where the
 * cache cannot reach 32 packets, preventing packets from lingering.
 *
 * The call frequency is reduced by the RX entry using
 * HINIC3_SW_RSS_FLUSH_CHK_MASK (once every 64 receives) and does not affect
 * the batch enqueue behavior under high traffic.
 */
void hinic3_sw_rss_flush_expired(struct hinic3_nic_dev *nic_dev,
                                 struct hinic3_sw_rss_cache *cache)
{
    uint16_t q_id;
    uint64_t now = rte_get_tsc_cycles();

    for (q_id = 0; q_id < nic_dev->num_rqs; q_id++) {
        if (cache[q_id].cnt == 0)
            continue;
        if (now - cache[q_id].last_tsc >= nic_dev->sw_rss_flush_tsc)
            hinic3_sw_rss_flush(nic_dev, &cache[q_id], q_id);
    }
}

/**
 * Flush all target queue caches of this core (no timeout check; only used by
 * the device stop / release path).
 */
void hinic3_sw_rss_flush_all(struct hinic3_nic_dev *nic_dev,
                             struct hinic3_sw_rss_cache *cache)
{
    uint16_t q_id;

    for (q_id = 0; q_id < nic_dev->num_rqs; q_id++)
        hinic3_sw_rss_flush(nic_dev, &cache[q_id], q_id);
}


static int hinic3_sw_rss_init(struct hinic3_nic_dev *nic_dev)
{
    char ring_name[RTE_RING_NAMESIZE];
    uint16_t q_id;
    uint32_t ring_size;
    /* Note: the enqueue side is multi-producer, so MP_ENQ (default) is
     * required; SC_DEQ is used since each core performs a single dequeue.
     * RING_F_MP_RTS_ENQ (relaxed tail sync) only exists since DPDK 20.11. */
#ifdef DPDK_20_11
    unsigned int mp_sc_flags = RING_F_MP_RTS_ENQ | RING_F_SC_DEQ;
#else
    unsigned int mp_sc_flags = RING_F_SC_DEQ;
#endif

    /* When SW RSS is disabled no resource is allocated, avoiding extra
     * hugepage usage on spurious calls and adding no new failure point to
     * dev_start.
     */
    if (!nic_dev->config.rx_sw_rss)
        return 0;

    /* MP/SC mode: multiple RX cores (multi-producer) enqueue and each ring is
     * dequeued by a single core; a larger ring is needed to absorb bursts,
     * typically q_depth 1024 */
    ring_size = (uint32_t)nic_dev->rxqs[0]->q_depth * 4;

    /* Precompute the fast target_q modulo mask: use & instead of an expensive
     * udiv when num_rqs is a power of 2 */
    if (nic_dev->num_rqs > 0 &&
        (nic_dev->num_rqs & (nic_dev->num_rqs - 1)) == 0) {
        nic_dev->rss_q_pow2 = true;
        nic_dev->rss_q_mask = nic_dev->num_rqs - 1;
    } else {
        nic_dev->rss_q_pow2 = false;
        nic_dev->rss_q_mask = 0;
    }

    /* Convert the cache timeout flush threshold: us -> tsc cycles
     * (1s = 1000000us) */
    nic_dev->sw_rss_flush_tsc = (uint64_t)nic_dev->config.sw_rss_flush_us *
                                rte_get_tsc_hz() / 1000000;

    /* 1. Allocate the MP/SC ring pointer array */
    nic_dev->sw_rss_rings = rte_zmalloc_socket("sw_rss_rings",
        nic_dev->num_rqs * sizeof(struct rte_ring *), RTE_CACHE_LINE_SIZE, rte_socket_id());
    if (!nic_dev->sw_rss_rings) {
        PMD_DRV_LOG(ERR,
                    "SW RSS: failed to allocate rings array, dev_name: %s, "
                    "num_rqs: %u, errno: %d",
                    nic_dev->dev_name, (unsigned int)nic_dev->num_rqs,
                    rte_errno);
        return -ENOMEM;
    }

    /* 2. Create one MP/SC ring per queue (each core finally dequeues from
     * here) */
    for (q_id = 0; q_id < nic_dev->num_rqs; q_id++) {
        snprintf(ring_name, sizeof(ring_name), "sw_rss_q%d_%s",
                 q_id, nic_dev->dev_name);
        nic_dev->sw_rss_rings[q_id] = rte_ring_create(ring_name, ring_size,
            rte_socket_id(), mp_sc_flags);
        if (!nic_dev->sw_rss_rings[q_id]) {
            PMD_DRV_LOG(ERR,
                        "SW RSS: failed to create ring %s, q_id: %u, "
                        "size: %u, errno: %d",
                        ring_name, (unsigned int)q_id,
                        (unsigned int)ring_size, rte_errno);
            goto free_rings;
        }

        nic_dev->rxqs[q_id]->sw_rss_ring = nic_dev->sw_rss_rings[q_id];
    }

    /* 3. Allocate the per-target-queue batch cache for each RX core (rxq) */
    for (q_id = 0; q_id < nic_dev->num_rqs; q_id++) {
        struct hinic3_rxq *rxq = nic_dev->rxqs[q_id];
        if (!rxq)
            continue;
        rxq->sw_rss_cache = rte_zmalloc_socket("sw_rss_cache",
            nic_dev->num_rqs * sizeof(struct hinic3_sw_rss_cache),
            RTE_CACHE_LINE_SIZE, rte_socket_id());
        if (!rxq->sw_rss_cache) {
            PMD_DRV_LOG(ERR,
                        "SW RSS: failed to allocate cache, dev_name: %s, "
                        "q_id: %u, num_rqs: %u, errno: %d",
                        nic_dev->dev_name, (unsigned int)q_id,
                        (unsigned int)nic_dev->num_rqs, rte_errno);
            goto free_caches;
        }
    }

    nic_dev->sw_rss_enabled = true;
    return 0;

free_caches:
    for (q_id = 0; q_id < nic_dev->num_rqs; q_id++) {
        if (nic_dev->rxqs[q_id]) {
            rte_free(nic_dev->rxqs[q_id]->sw_rss_cache);
            nic_dev->rxqs[q_id]->sw_rss_cache = NULL;
        }
    }

free_rings:
    for (q_id = 0; q_id < nic_dev->num_rqs; q_id++) {
        if (nic_dev->sw_rss_rings[q_id]) {
            rte_ring_free(nic_dev->sw_rss_rings[q_id]);
            nic_dev->sw_rss_rings[q_id] = NULL;
        }
    }
    rte_free(nic_dev->sw_rss_rings);
    nic_dev->sw_rss_rings = NULL;
    return -ENOMEM;
}

static void hinic3_sw_rss_uninit(struct hinic3_nic_dev *nic_dev)
{
    struct rte_mbuf *m;
    uint16_t q_id;

    if (!nic_dev->sw_rss_enabled)
        return;

    /* First flush and free the batch caches of all rxqs (in case mbufs
     * remain) */
    for (q_id = 0; q_id < nic_dev->num_rqs; q_id++) {
        struct hinic3_rxq *rxq = nic_dev->rxqs[q_id];
        if (rxq && rxq->sw_rss_cache) {
            hinic3_sw_rss_flush_all(nic_dev, rxq->sw_rss_cache);
            rte_free(rxq->sw_rss_cache);
            rxq->sw_rss_cache = NULL;
        }
    }

    /* Drain and free the mbufs remaining in all MP/SC rings */
    for (q_id = 0; q_id < nic_dev->num_rqs; q_id++) {
        if (nic_dev->sw_rss_rings[q_id]) {
            while (rte_ring_sc_dequeue(nic_dev->sw_rss_rings[q_id],
                                        (void **)&m) == 0)
                rte_pktmbuf_free(m);
            rte_ring_free(nic_dev->sw_rss_rings[q_id]);
            nic_dev->sw_rss_rings[q_id] = NULL;
        }
        if (nic_dev->rxqs[q_id])
            nic_dev->rxqs[q_id]->sw_rss_ring = NULL;
    }

    /* Free the ring pointer array */
    rte_free(nic_dev->sw_rss_rings);
    nic_dev->sw_rss_rings = NULL;

    nic_dev->sw_rss_enabled = false;
}

/**
 * Start the device.
 *
 * Initialize function table, rxq and txq context, config rx offload, and enable
 * vport and port to prepare receiving packets.
 *
 * @param[in] eth_dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero : Success
 * @retval non-zero : Failure
 */

static int hinic3_dev_start_qpool(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	struct hinic3_rxq *rxq = NULL;
	int i;
	int err;

	hinic3_get_func_rx_buf_size(nic_dev);
	err = hinic3_get_kernel_mtu(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Get kernel mtu failed, dev_name: %s",
			    eth_dev->data->name);
		return err;
	}

	/* reset rx and tx queue */
	hinic3_reset_rx_queue(eth_dev);
	hinic3_reset_tx_queue(eth_dev);

	/* Init txq and rxq context */
	err = hinic3_flush_assign_qps_res(nic_dev->hwdev);
	if (err) {
		PMD_DRV_LOG(ERR, "Flush assign qp resources failed, dev_name: %s",
			    eth_dev->data->name);
		return err;
	}

	err = hinic3_init_qp_ctxts(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init qp context failed, dev_name: %s",
			    eth_dev->data->name);
		return err;
	}

	/* Set rx configuration: rss/checksum/rxmode/lro */
	err = hinic3_set_rxtx_configure(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Set rx config failed, dev_name: %s",
			    eth_dev->data->name);
	}

	/* Add scatter support if scatter mode should be enabled */
	if (eth_dev->data->dev_conf.rxmode.offloads & RTE_ETH_RX_OFFLOAD_SCATTER) {
		eth_dev->data->scattered_rx = true;
	} else {
		eth_dev->data->scattered_rx = false;
		if ((nic_dev->mtu_size + HINIC3_ETH_OVERHEAD - RTE_ETHER_CRC_LEN) > nic_dev->rx_buff_len) {
			err = -EINVAL;
			PMD_DRV_LOG(ERR,
				    "no enough rx buff space(%d) to contain the max packet size with out crc(%d)",
				    nic_dev->rx_buff_len,
				    nic_dev->mtu_size + HINIC3_ETH_OVERHEAD - RTE_ETHER_CRC_LEN);
			goto scatter_mtu_conflict;
		}
	}

	err = hinic3_start_all_rqs(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Set rx config failed, dev_name: %s",
			    eth_dev->data->name);
		goto start_rqs_fail;
	}

	hinic3_start_all_sqs(eth_dev);

	/* Update eth_dev link status */
	if (eth_dev->data->dev_conf.intr_conf.lsc != 0)
		(void)hinic3_link_update(eth_dev, 0);

	hinic3_set_bit(HINIC3_DEV_START, &nic_dev->dev_status);

	return 0;

start_rqs_fail:
scatter_mtu_conflict:
	/* Flush tx && rx chip resources in case of setting vport fake fail */
	(void)hinic3_flush_qps_res(nic_dev->hwdev);
	rte_delay_ms(DEV_START_DELAY_MS);
	for (i = 0; i < eth_dev->data->nb_rx_queues; i++) {
		rxq = nic_dev->rxqs[i];
		if (!rxq)
			continue;
		hinic3_remove_rq_from_rx_queue_list(nic_dev, rxq->q_id);
		hinic3_free_rxq_mbufs(rxq);
		hinic3_dev_rx_queue_intr_disable(eth_dev, rxq->q_id);
		eth_dev->data->rx_queue_state[i] = RTE_ETH_QUEUE_STATE_STOPPED;
		eth_dev->data->tx_queue_state[i] = RTE_ETH_QUEUE_STATE_STOPPED;
	}
	hinic3_remove_rxtx_configure(eth_dev);

	hinic3_free_qp_ctxts(nic_dev->hwdev);

	return err;
}

/*
 * Pick the hardware RX burst for a port: the single place that maps the
 * CQE mode / NIC capability / vector / SW-RSS combination to a burst
 * function. Used by hinic3_dev_init() and by the SW-RSS single-queue
 * fallback in hinic3_dev_start() (with allow_sw_rss=false, because that
 * path needs the plain hardware burst, not the SW-RSS wrapper).
 *
 *   integrated compact CQE (rx_cqe_compact_en=1): compact-cqe burst (+vec)
 *   separate CQE queue, HW compact capable NIC : sep_compact burst
 *   separate CQE queue, otherwise              : plain burst (+vec)
 *
 * SW RSS wraps whichever hardware burst was chosen: it calls it internally,
 * so the outer entry point is hinic3_recv_pkts_sw_rss. rx_sw_rss has already
 * been folded to 0 on non-SP230 NICs by hinic3_nic_common_config_get().
 */
static void hinic3_select_rx_burst(struct hinic3_nic_dev *nic_dev,
				   struct rte_eth_dev *eth_dev, bool allow_sw_rss)
{
	if (nic_dev->config.rx_cqe_compact_en == HINIC3_RX_CQE_COMPACT_EN) {
		eth_dev->rx_pkt_burst = hinic3_recv_pkts_compact_cqe;
#ifdef RTE_ARCH_ARM
		if (nic_dev->vec_allowed == 1)
			eth_dev->rx_pkt_burst = hinic3_recv_pkts_compact_cqe_vec;
#endif
#ifdef RTE_ARCH_X86_64
		if (nic_dev->vec_allowed == 1 &&
		    rte_cpu_get_flag_enabled(RTE_CPUFLAG_AVX2))
			eth_dev->rx_pkt_burst =
				hinic3_recv_pkts_compact_cqe_vec_avx2;
#endif
	} else {
		if (HINIC3_SUPPORT_RX_HW_COMPACT_CQE(nic_dev))
			eth_dev->rx_pkt_burst = hinic3_recv_pkts_sep_compact_cqe;
		else
			eth_dev->rx_pkt_burst = hinic3_recv_pkts;
#ifdef RTE_ARCH_ARM
		if (nic_dev->vec_allowed == 1)
			eth_dev->rx_pkt_burst = hinic3_recv_pkts_vec;
#endif
	}

	if (allow_sw_rss && nic_dev->config.rx_sw_rss)
		eth_dev->rx_pkt_burst = hinic3_recv_pkts_sw_rss;
}

static int hinic3_dev_start(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev = NULL;
	u64 nic_features;
	struct hinic3_rxq *rxq = NULL;
	int i;
	int err;

	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	err = hinic3_copy_mempool_init(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Create copy mempool failed, dev_name: %s",
			 eth_dev->data->name);
		goto init_mpool_fail;
	}
	hinic3_update_msix_info(nic_dev->hwdev->hwif);

	nic_features = hinic3_get_driver_feature(nic_dev);
	/* You can update the features supported by the driver according to the
	 * scenario here
	 */
	nic_features &= DEFAULT_DRV_FEATURE;
	hinic3_update_driver_feature(nic_dev, nic_features);

	/* Init SW RSS before QPOOL mode check, so that it is available
	 * in both QPOOL and non-QPOOL modes.
	 * Allocate rings/caches only when rx_sw_rss is explicitly enabled:
	 * existing users without it should not pay extra hugepage cost, nor
	 * should this add a new dev_start failure point.
	 * rx_sw_rss is already 0 on NICs that do not support it.
	 */
	if (nic_dev->config.rx_sw_rss) {
		if (nic_dev->num_rqs > 1) {
			err = hinic3_sw_rss_init(nic_dev);
			if (err) {
				PMD_DRV_LOG(ERR, "Init SW RSS failed, dev_name: %s",
					    eth_dev->data->name);
				goto sw_rss_init_fail;
			}
		} else {
			PMD_DRV_LOG(WARNING,
				    "SW RSS enabled but num_rqs: %u < 2, "
				    "fallback to HW receive, dev_name: %s",
				    (unsigned int)nic_dev->num_rqs,
				    eth_dev->data->name);
			/* A single RX queue cannot be distributed by SW RSS, so
			 * install the plain hardware RX burst directly instead of
			 * taking the per-burst fallback path in
			 * hinic3_recv_pkts_sw_rss().
			 */
			hinic3_select_rx_burst(nic_dev, eth_dev, false);
		}
	}

	if (IS_QPOOL_MODE(nic_dev->hwdev))
 		return hinic3_dev_start_qpool(eth_dev);

	hinic3_disable_interrupt(eth_dev);
	if (!IS_SP230_NIC(nic_dev)) {
		err = hinic3_refill_hairpinq(eth_dev);
		if (err) {
			PMD_DRV_LOG(ERR, "Refill hairpinq fail, dev_name: %s", eth_dev->data->name);
			goto refill_hairpin_fail;
		}
		hinic3_print_hairpin_map(eth_dev);
	}
	err = hinic3_init_rxq_intr(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init rxq intr fail, eth_dev:%s",
			    eth_dev->data->name);
		goto init_rxq_intr_fail;
	}

	hinic3_get_func_rx_buf_size(nic_dev);
	err = hinic3_init_function_table(nic_dev->hwdev, nic_dev->rx_buff_len);
	if (err) {
		PMD_DRV_LOG(ERR, "Init function table failed, dev_name: %s",
			    eth_dev->data->name);
		goto init_func_tbl_fail;
	}

	err = hinic3_set_feature_to_hw(nic_dev->hwdev, &nic_dev->feature_cap, 1);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to set nic features to hardware, err %d\n", err);
		goto get_feature_err;
	}

	/* reset rx and tx queue */
	hinic3_reset_rx_queue(eth_dev);
	hinic3_reset_tx_queue(eth_dev);

	/* Init txq and rxq context */
	err = hinic3_init_qp_ctxts(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init qp context failed, dev_name: %s",
			    eth_dev->data->name);
		goto init_qp_fail;
	}

	/* Set default mtu */
	err = hinic3_set_port_mtu(nic_dev->hwdev, nic_dev->mtu_size);
	if (err) {
		PMD_DRV_LOG(ERR, "Set mtu_size[%d] failed, dev_name: %s",
			    nic_dev->mtu_size, eth_dev->data->name);
		goto set_mtu_fail;
	}
	eth_dev->data->mtu = nic_dev->mtu_size;

	/* Set rx configuration: rss/checksum/rxmode/lro */
	err = hinic3_set_rxtx_configure(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Set rx config failed, dev_name: %s",
			    eth_dev->data->name);
		goto set_rxtx_config_fail;
	}

	/* Add scatter support if scatter mode should be enabled */
	if (eth_dev->data->dev_conf.rxmode.offloads & RTE_ETH_RX_OFFLOAD_SCATTER) {
		eth_dev->data->scattered_rx = true;
	} else {
		eth_dev->data->scattered_rx = false;
		if ((nic_dev->mtu_size + HINIC3_ETH_OVERHEAD - RTE_ETHER_CRC_LEN) > nic_dev->rx_buff_len) {
			err = -EINVAL;
			PMD_DRV_LOG(ERR,
				    "no enough rx buff space(%d) to contain the max packet size with out crc(%d)",
				    nic_dev->rx_buff_len,
				    nic_dev->mtu_size + HINIC3_ETH_OVERHEAD - RTE_ETHER_CRC_LEN);
			goto scatter_mtu_conflict;
		}
	}	

	/* enable dev interrupt */
	hinic3_enable_interrupt(eth_dev);
	err = hinic3_start_all_rqs(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Set rx config failed, dev_name: %s",
			    eth_dev->data->name);
		goto start_rqs_fail;
	}

	hinic3_start_all_sqs(eth_dev);

	/* Open virtual port and ready to start packet receiving */
	err = hinic3_set_vport_enable(nic_dev->hwdev, true);
	if (err) {
		PMD_DRV_LOG(ERR, "Enable vport failed, dev_name: %s",
			    eth_dev->data->name);
		goto en_vport_fail;
	}

	/* Open physical port and start packet receiving */
	err = hinic3_set_port_enable(nic_dev->hwdev, true);
	if (err) {
		PMD_DRV_LOG(ERR, "Enable physical port failed, dev_name: %s",
			    eth_dev->data->name);
		goto en_port_fail;
	}

	hinic3_tm_dev_start_proc(eth_dev);

	/* Update eth_dev link status */
	if (eth_dev->data->dev_conf.intr_conf.lsc != 0)
		(void)hinic3_link_update(eth_dev, 0);

	hinic3_set_bit(HINIC3_DEV_START, &nic_dev->dev_status);

	return 0;

en_port_fail:
	(void)hinic3_set_vport_enable(nic_dev->hwdev, false);

en_vport_fail:
	/* Flush tx && rx chip resources in case of setting vport fake fail */
	(void)hinic3_flush_qps_res(nic_dev->hwdev);
	rte_delay_ms(DEV_START_DELAY_MS);
	for (i = 0; i < nic_dev->num_rqs; i++) {
		rxq = nic_dev->rxqs[i];
		if (rxq == NULL || rxq->is_hairpin)
			continue;
		hinic3_remove_rq_from_rx_queue_list(nic_dev, rxq->q_id);
		hinic3_free_rxq_mbufs(rxq);
		hinic3_dev_rx_queue_intr_disable(eth_dev, rxq->q_id);
		eth_dev->data->rx_queue_state[i] = RTE_ETH_QUEUE_STATE_STOPPED;
		eth_dev->data->tx_queue_state[i] = RTE_ETH_QUEUE_STATE_STOPPED;
	}

start_rqs_fail:
	hinic3_remove_rxtx_configure(eth_dev);
scatter_mtu_conflict:
set_rxtx_config_fail:
set_mtu_fail:
	hinic3_free_qp_ctxts(nic_dev->hwdev);

init_qp_fail:
get_feature_err:
init_func_tbl_fail:
	hinic3_deinit_rxq_intr(eth_dev);
init_rxq_intr_fail:
refill_hairpin_fail:
	hinic3_copy_mempool_uninit(nic_dev);
sw_rss_init_fail:
	hinic3_sw_rss_uninit(nic_dev);
init_mpool_fail:
	return err;
}

static int hinic3_copy_mempool_init(struct hinic3_nic_dev *nic_dev)
{
	nic_dev->cpy_mpool = rte_mempool_lookup(HINCI3_CPY_MEMPOOL_NAME);
	if (nic_dev->cpy_mpool == NULL) {
		nic_dev->cpy_mpool =
		rte_pktmbuf_pool_create(HINCI3_CPY_MEMPOOL_NAME,
					HINIC3_COPY_MEMPOOL_DEPTH, HINIC3_COPY_MEMPOOL_CACHE, 0,
					HINIC3_COPY_MBUF_SIZE,
					(int)rte_socket_id());
		if (nic_dev->cpy_mpool == NULL) {
			PMD_DRV_LOG(ERR, "Create copy mempool failed, errno: %d, dev_name: %s",
				    rte_errno, HINCI3_CPY_MEMPOOL_NAME);
			return -ENOMEM;
		}
	}

	return 0;
}

static void hinic3_copy_mempool_uninit(struct hinic3_nic_dev *nic_dev)
{
	nic_dev->cpy_mpool = NULL;
}

/**
 * Stop the device.
 *
 * Stop phy port and vport, flush pending io request, clean context configure
 * and free io resourece.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 */
#ifdef DPDK_20_11
static int hinic3_dev_stop(struct rte_eth_dev *dev)
#else
static void hinic3_dev_stop(struct rte_eth_dev *dev)
#endif
{
	struct hinic3_nic_dev *nic_dev;
	struct rte_eth_link link;
	int err;
	uint16_t i;

	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	if (!hinic3_test_and_clear_bit(HINIC3_DEV_START,
				       &nic_dev->dev_status)) {
		PMD_DRV_LOG(INFO, "Device %s already stopped",
			    nic_dev->dev_name);
#ifdef DPDK_20_11
		return 0;
#endif
	}
	/* sp230 and sp560 vf function not support dcb cmd */
	if (nic_dev->dcb->dcb_on) {
		if (IS_SP620_NIC(nic_dev) ||
		    !HINIC3_IS_VF(nic_dev->hwdev))
			hinic3_sync_dcb_state(nic_dev->hwdev, 1, 0);
	}
	/* Clear recorded link status */
	memset(&link, 0, sizeof(link));
	(void)rte_eth_linkstatus_set(dev, &link);

	/*
	 * Delete the rules installed by this process while the mailbox channel
	 * is still usable, otherwise the hardware entries keep pointing to the
	 * queues being torn down below. The application handles are not
	 * released here: they stay alive until rte_flow_destroy() or
	 * rte_eth_dev_close().
	 */
	(void)hinic3_flow_remove_all_rules(dev);

	if (!IS_QPOOL_MODE(nic_dev->hwdev)) {
		hinic3_tm_dev_stop_proc(dev);

		/* Stop phy port and vport */
 		err = hinic3_set_port_enable(nic_dev->hwdev, false);
 		if (err)
 			PMD_DRV_LOG(WARNING, "Disable phy port failed, error: %d, "
 					     "dev_name: %s, port_id: %d", err, dev->data->name,
 					     dev->data->port_id);

 		err = hinic3_set_vport_enable(nic_dev->hwdev, false);
 		if (err)
 			PMD_DRV_LOG(WARNING, "Disable vport failed, error: %d, "
 					     "dev_name: %s, port_id: %d", err, dev->data->name,
 					     dev->data->port_id);

 		/* disable dp interrupt */
 		hinic3_disable_queue_intr(dev);
 		hinic3_deinit_rxq_intr(dev);

		/* Flush pending io request */
		hinic3_flush_txqs(nic_dev);

		/* After set vport disable 100ms,
		 * no packets will be send to host
		 */
		rte_delay_ms(DEV_STOP_DELAY_MS);

 		hinic3_flush_qps_res(nic_dev->hwdev);

 		/* Clean root context */
 		hinic3_free_qp_ctxts(nic_dev->hwdev);
 	} else {
		hinic3_flush_txqs(nic_dev);
		rte_delay_ms(DEV_STOP_DELAY_MS);
 		hinic3_flush_assign_qps_res(nic_dev->hwdev);
 	}

	/* Clean RSS table and rx_mode */
	hinic3_remove_rxtx_configure(dev);

	/* Free all tx and rx mbufs */
	hinic3_free_all_txq_mbufs(nic_dev);
	hinic3_sw_rss_uninit(nic_dev);
	hinic3_free_all_rxq_mbufs(nic_dev);

	/* Free mempool */
	hinic3_copy_mempool_uninit(nic_dev);

	for (i = 0; i < dev->data->nb_rx_queues; i++)
		dev->data->rx_queue_state[i] = RTE_ETH_QUEUE_STATE_STOPPED;
	for (i = 0; i < dev->data->nb_tx_queues; i++)
		dev->data->tx_queue_state[i] = RTE_ETH_QUEUE_STATE_STOPPED;

	nic_dev->rxq_depth = 0;
	nic_dev->txq_depth = 0;

	/* Clear scatter rx flag */
	dev->data->scattered_rx = false;

#ifdef DPDK_20_11
	return 0;
#endif
}

static void hinic3_dev_release(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	struct rte_pci_device *pci_dev = RTE_ETH_DEV_TO_PCI(eth_dev);
	int qid;
	hinic3_pmd_ipsec_uninit(eth_dev);

	/* Release io resource */
	for (qid = 0; qid < nic_dev->num_sqs; qid++)
#ifdef DPDK_21_11
		hinic3_tx_queue_release(eth_dev, qid);
#else
		hinic3_tx_queue_release(nic_dev->txqs[qid]);
#endif

	for (qid = 0; qid < nic_dev->num_rqs; qid++)
#ifdef DPDK_21_11
		hinic3_rx_queue_release(eth_dev, qid);
#else
		hinic3_rx_queue_release(nic_dev->rxqs[qid]);
#endif

	hinic3_deinit_sw_rxtxqs(nic_dev);

	hinic3_deinit_mac_addr(eth_dev);
	rte_free(nic_dev->mc_list);

	hinic3_remove_all_vlanid(eth_dev);

	hinic3_clear_bit(HINIC3_DEV_INTR_EN, &nic_dev->dev_status);

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 		(void)rte_intr_callback_unregister(PCI_DEV_TO_INTR_HANDLE(pci_dev),
 					   hinic3_dev_interrupt_handler_qpool,
 					   (void *)eth_dev);
 	} else {
 		hinic3_set_msix_state(nic_dev->hwdev, 0, HINIC3_MSIX_DISABLE);
 		rte_intr_disable(PCI_DEV_TO_INTR_HANDLE(pci_dev));
 		(void)rte_intr_callback_unregister(PCI_DEV_TO_INTR_HANDLE(pci_dev),
 					   hinic3_dev_interrupt_handler,
 					   (void *)eth_dev);
 	}

	/* Destroy rx mode mutex */
	hinic3_mutex_destroy(&nic_dev->rx_mode_mutex);

	hinic3_free_nic_hwdev(nic_dev->hwdev);
	hinic3_free_hwdev(nic_dev->hwdev);

	if (IS_QPOOL_MODE(nic_dev->hwdev))
		close(nic_dev->fd);

	eth_dev->rx_pkt_burst = NULL;
	eth_dev->tx_pkt_burst = NULL;
	eth_dev->dev_ops = NULL;

	rte_free(nic_dev->hwdev);
	nic_dev->hwdev = NULL;
	rte_free(nic_dev->ptype_tbl);
	nic_dev->ptype_tbl = NULL;
	hinic3_tm_conf_uninit(eth_dev);
	rte_free(nic_dev->ets);
	nic_dev->ets = NULL;
	rte_free(nic_dev->dcb);
	nic_dev->dcb = NULL;
}

/**
 * Close the device.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 */
#ifdef DPDK_20_11
static int hinic3_dev_close(struct rte_eth_dev *eth_dev)
#else
static void hinic3_dev_close(struct rte_eth_dev *eth_dev)
#endif
{
	struct hinic3_nic_dev *nic_dev =
		HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);

	if (rte_eal_process_type() != RTE_PROC_PRIMARY) {
#ifdef DPDK_20_11
	return 0;
#else
	return;
#endif
	}

	if (hinic3_test_and_set_bit(HINIC3_DEV_CLOSE, &nic_dev->dev_status)) {
		PMD_DRV_LOG(WARNING, "Device %s already closed",
			    nic_dev->dev_name);
#ifdef DPDK_20_11
		return 0;
#endif
	}

	hinic3_dev_stop(eth_dev);
	(void)hinic3_flow_remove_all_rules(eth_dev);
	hinic3_flow_free_stale_handles(eth_dev);

	hinic3_dev_release(eth_dev);
#ifdef DPDK_20_11
	return 0;
#endif
}

static int hinic3_dev_reset(__rte_unused struct rte_eth_dev *dev)
{
	return 0;
}

#define MIN_RX_BUFFER_SIZE 256
#define MIN_RX_BUFFER_SIZE_SMALL_MODE 1518

static int hinic3_dev_set_mtu(struct rte_eth_dev *dev, uint16_t mtu)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	uint32_t frame_size = mtu + HINIC3_ETH_OVERHEAD - RTE_ETHER_CRC_LEN;
	int err = 0;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 	 	PMD_DRV_LOG(WARNING, "Qpool mode not support set mtu.");
 	 	return 0;
 	}

	PMD_DRV_LOG(INFO, "Set port mtu, port_id: %d, mtu: %d, max_pkt_len: %d",
		    dev->data->port_id, mtu, HINIC3_MTU_TO_PKTLEN(mtu));

	if (mtu < HINIC3_MIN_MTU_SIZE || mtu > HINIC3_MAX_MTU_SIZE) {
		PMD_DRV_LOG(ERR, "Invalid mtu: %d, must between %d and %d",
			    mtu, HINIC3_MIN_MTU_SIZE, HINIC3_MAX_MTU_SIZE);
		return -EINVAL;
	}

	if (dev->data->dev_started && !dev->data->scattered_rx &&
		frame_size > nic_dev->rx_buff_len) {
			PMD_DRV_LOG(ERR, "failed to set mtu because current is"
					"not scattered rx mode, frame_size: %u, rx_buff_len: %u",
					frame_size, nic_dev->rx_buff_len);
			return -EOPNOTSUPP;
		}

	err = hinic3_set_port_mtu(nic_dev->hwdev, mtu);
	if (err) {
		PMD_DRV_LOG(ERR, "Set port mtu failed, err: %d", err);
		return err;
	}

	/* Update max frame size */
	HINIC3_MAX_RX_PKT_LEN(dev->data->dev_conf.rxmode) = HINIC3_MTU_TO_PKTLEN(mtu);
	nic_dev->mtu_size = mtu;
	return err;
}

/**
 * Add or delete vlan id.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] vlan_id
 *   Vlan id is used to filter vlan packets
 * @param[in] enable
 *   Disable or enable vlan filter function
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_vlan_filter_set(struct rte_eth_dev *dev,
				  uint16_t vlan_id, int enable)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	int err = 0;
	u16 func_id;

	if (vlan_id > RTE_ETHER_MAX_VLAN_ID)
		return -EINVAL;

	if (vlan_id == 0)
		return 0;

	func_id = hinic3_global_func_id(nic_dev->hwdev);

	if (enable) {
		/* If vlanid is already set, just return */
		if (hinic3_find_vlan_filter(nic_dev, vlan_id)) {
			PMD_DRV_LOG(INFO, "Vlan %u has been added, device: %s",
				    vlan_id, nic_dev->dev_name);
			return 0;
		}

		err = hinic3_add_vlan(nic_dev->hwdev, vlan_id, func_id);
	} else {
		/* If vlanid can't be found, just return */
		if (!hinic3_find_vlan_filter(nic_dev, vlan_id)) {
			PMD_DRV_LOG(INFO, "Vlan %u is not in the vlan filter list, device: %s",
				    vlan_id, nic_dev->dev_name);
			return 0;
		}

		err = hinic3_del_vlan(nic_dev->hwdev, vlan_id, func_id);
	}

	if (err) {
		PMD_DRV_LOG(ERR, "%s vlan failed, func_id: %d, vlan_id: %d, err: %d",
			    enable ? "Add" : "Remove", func_id, vlan_id, err);
		return err;
	}

	hinic3_store_vlan_filter(nic_dev, vlan_id, enable);

	PMD_DRV_LOG(INFO, "%s vlan %u succeed, device: %s",
		    enable ? "Add" : "Remove", vlan_id, nic_dev->dev_name);

	return 0;
}

/**
 * Enable or disable vlan offload.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] mask
 *   Definitions used for VLAN setting, vlan filter of vlan strip
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_vlan_offload_set(struct rte_eth_dev *dev, int mask)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct rte_eth_rxmode *rxmode = &dev->data->dev_conf.rxmode;
	bool on;
	int err;

	/* Enable or disable VLAN filter */
	if (mask & RTE_ETH_VLAN_FILTER_MASK) {
		on = (rxmode->offloads & RTE_ETH_RX_OFFLOAD_VLAN_FILTER) ?
			true : false;
		err = hinic3_set_vlan_fliter(nic_dev->hwdev, on);
		if (err) {
			PMD_DRV_LOG(ERR, "%s vlan filter failed, device: %s, port_id: %d, err: %d",
				    on ? "Enable" : "Disable",
				    nic_dev->dev_name, dev->data->port_id, err);
			return err;
		}

		PMD_DRV_LOG(INFO, "%s vlan filter succeed, device: %s, port_id: %d",
			    on ? "Enable" : "Disable",
			    nic_dev->dev_name, dev->data->port_id);
	}

	/* Enable or disable VLAN stripping */
	if (mask & RTE_ETH_VLAN_STRIP_MASK) {
		on = (rxmode->offloads & RTE_ETH_RX_OFFLOAD_VLAN_STRIP) ?
		     true : false;
		err = hinic3_set_rx_vlan_offload(nic_dev->hwdev, on);
		if (err) {
			PMD_DRV_LOG(ERR, "%s vlan strip failed, device: %s, port_id: %d, err: %d",
				    on ? "Enable" : "Disable",
				    nic_dev->dev_name, dev->data->port_id, err);
			return err;
		}

		PMD_DRV_LOG(INFO, "%s vlan strip succeed, device: %s, port_id: %d",
			    on ? "Enable" : "Disable",
			    nic_dev->dev_name, dev->data->port_id);
	}
	return 0;
}

/**
 * Enable allmulticast mode.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_dev_allmulticast_enable(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u32 rx_mode;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 		PMD_DRV_LOG(WARNING, "Qpool mode not support set allmulticast enable.");
 		return -ENOTSUP;
 	}

	err = hinic3_mutex_lock(&nic_dev->rx_mode_mutex);
	if (err)
		return err;

	rx_mode = nic_dev->rx_mode | HINIC3_RX_MODE_MC_ALL;

	err = hinic3_set_rx_mode(nic_dev->hwdev, rx_mode);
	if (err) {
		(void)hinic3_mutex_unlock(&nic_dev->rx_mode_mutex);
		PMD_DRV_LOG(ERR, "Enable allmulticast failed, error: %d", err);
		return err;
	}

	nic_dev->rx_mode = rx_mode;

	(void)hinic3_mutex_unlock(&nic_dev->rx_mode_mutex);

	PMD_DRV_LOG(INFO, "Enable allmulticast succeed, nic_dev: %s, port_id: %d",
		    nic_dev->dev_name, dev->data->port_id);
	return 0;
}

/**
 * Disable allmulticast mode.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_dev_allmulticast_disable(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u32 rx_mode;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 		PMD_DRV_LOG(WARNING, "Qpool mode not support set allmulticast disable.");
 		return -ENOTSUP;
 	}

	err = hinic3_mutex_lock(&nic_dev->rx_mode_mutex);
	if (err)
		return err;

	rx_mode = nic_dev->rx_mode & (~HINIC3_RX_MODE_MC_ALL);

	err = hinic3_set_rx_mode(nic_dev->hwdev, rx_mode);
	if (err) {
		(void)hinic3_mutex_unlock(&nic_dev->rx_mode_mutex);
		PMD_DRV_LOG(ERR, "Disable allmulticast failed, error: %d", err);
		return err;
	}

	nic_dev->rx_mode = rx_mode;

	(void)hinic3_mutex_unlock(&nic_dev->rx_mode_mutex);

	PMD_DRV_LOG(INFO, "Disable allmulticast succeed, nic_dev: %s, port_id: %d",
		    nic_dev->dev_name, dev->data->port_id);
	return 0;
}

/**
 * Enable promiscuous mode.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_dev_promiscuous_enable(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u32 rx_mode;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 	 	PMD_DRV_LOG(WARNING, "Qpool mode not support set promiscuous enable.");
 	 	return -ENOTSUP;
 	}

	if (!(nic_dev->feature_cap & NIC_F_PROMISC)) {
		PMD_DRV_LOG(ERR, "nic_dev: %s, port_id: %d, do not support vf promisc: %" PRIu64 "",
			nic_dev->dev_name, dev->data->port_id, nic_dev->feature_cap);
		return -ENOTSUP;
	}

	err = hinic3_mutex_lock(&nic_dev->rx_mode_mutex);
	if (err)
		return err;

	rx_mode = nic_dev->rx_mode | HINIC3_RX_MODE_PROMISC;

	err = hinic3_set_rx_mode(nic_dev->hwdev, rx_mode);
	if (err) {
		(void)hinic3_mutex_unlock(&nic_dev->rx_mode_mutex);
		PMD_DRV_LOG(ERR, "Enable promiscuous failed");
		return err;
	}

	nic_dev->rx_mode = rx_mode;

	(void)hinic3_mutex_unlock(&nic_dev->rx_mode_mutex);

	PMD_DRV_LOG(INFO, "Enable promiscuous, nic_dev: %s, port_id: %d, promisc: %d",
		    nic_dev->dev_name, dev->data->port_id,
		    dev->data->promiscuous);
	return 0;
}

/**
 * Disable promiscuous mode.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_dev_promiscuous_disable(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u32 rx_mode;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 	 	PMD_DRV_LOG(WARNING, "Qpool mode not support set promiscuous disable.");
 	 	return -ENOTSUP;
 	}

	if (!(nic_dev->feature_cap & NIC_F_PROMISC)) {
		PMD_DRV_LOG(ERR, "nic_dev: %s, port_id: %d, do not support vf promisc: %" PRIu64 "",
			nic_dev->dev_name, dev->data->port_id, nic_dev->feature_cap);
		return -ENOTSUP;
	}

	err = hinic3_mutex_lock(&nic_dev->rx_mode_mutex);
	if (err)
		return err;

	rx_mode = nic_dev->rx_mode & (~HINIC3_RX_MODE_PROMISC);

	err = hinic3_set_rx_mode(nic_dev->hwdev, rx_mode);
	if (err) {
		(void)hinic3_mutex_unlock(&nic_dev->rx_mode_mutex);
		PMD_DRV_LOG(ERR, "Disable promiscuous failed");
		return err;
	}

	nic_dev->rx_mode = rx_mode;

	(void)hinic3_mutex_unlock(&nic_dev->rx_mode_mutex);

	PMD_DRV_LOG(INFO, "Disable promiscuous, nic_dev: %s, port_id: %d, promisc: %d",
		    nic_dev->dev_name, dev->data->port_id,
		    dev->data->promiscuous);
	return 0;
}

static int hinic3_dev_flow_ctrl_get(struct rte_eth_dev *dev,
				    struct rte_eth_fc_conf *fc_conf)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct nic_pause_config nic_pause;
	int err;

	err = hinic3_mutex_lock(&nic_dev->pause_mutuex);
	if (err)
		return err;

	memset(&nic_pause, 0, sizeof(nic_pause));
	err = hinic3_get_pause_info(nic_dev->hwdev, &nic_pause);
	if (err) {
		(void)hinic3_mutex_unlock(&nic_dev->pause_mutuex);
		return err;
	}

	if (nic_dev->pause_set || !nic_pause.auto_neg) {
		nic_pause.rx_pause = nic_dev->nic_pause.rx_pause;
		nic_pause.tx_pause = nic_dev->nic_pause.tx_pause;
	}

	fc_conf->autoneg = nic_pause.auto_neg;

	if (nic_pause.tx_pause && nic_pause.rx_pause)
		fc_conf->mode = RTE_ETH_FC_FULL;
	else if (nic_pause.tx_pause)
		fc_conf->mode = RTE_ETH_FC_TX_PAUSE;
	else if (nic_pause.rx_pause)
		fc_conf->mode = RTE_ETH_FC_RX_PAUSE;
	else
		fc_conf->mode = RTE_ETH_FC_NONE;

	(void)hinic3_mutex_unlock(&nic_dev->pause_mutuex);
	return 0;
}

static int hinic3_dev_flow_ctrl_set(struct rte_eth_dev *dev,
				    struct rte_eth_fc_conf *fc_conf)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct nic_pause_config nic_pause;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 	 	PMD_DRV_LOG(WARNING, "Qpool mode not support ctrl set.");
 	 	return -ENOTSUP;
 	}

	err = hinic3_mutex_lock(&nic_dev->pause_mutuex);
	if (err)
		return err;

	memset(&nic_pause, 0, sizeof(nic_pause));
	if (((fc_conf->mode & RTE_ETH_FC_FULL) == RTE_ETH_FC_FULL) ||
	    (fc_conf->mode & RTE_ETH_FC_TX_PAUSE))
		nic_pause.tx_pause = true;

	if (((fc_conf->mode & RTE_ETH_FC_FULL) == RTE_ETH_FC_FULL) ||
	    (fc_conf->mode & RTE_ETH_FC_RX_PAUSE))
		nic_pause.rx_pause = true;

	err = hinic3_set_pause_info(nic_dev->hwdev, nic_pause);
	if (err) {
		(void)hinic3_mutex_unlock(&nic_dev->pause_mutuex);
		return err;
	}

	nic_dev->pause_set = true;
	nic_dev->nic_pause.rx_pause = nic_pause.rx_pause;
	nic_dev->nic_pause.tx_pause = nic_pause.tx_pause;

	PMD_DRV_LOG(INFO, "Just support set tx or rx pause info, tx: %s, rx: %s\n",
		    nic_pause.tx_pause ? "on" : "off",
		    nic_pause.rx_pause ? "on" : "off");

	(void)hinic3_mutex_unlock(&nic_dev->pause_mutuex);
	return 0;
}

/**
 * Update the RSS hash key and RSS hash type.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] rss_conf
 *   RSS configuration data.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_rss_hash_update(struct rte_eth_dev *dev,
				  struct rte_eth_rss_conf *rss_conf)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_rss_type rss_type = {0};
	u64 rss_hf = rss_conf->rss_hf;
	int err = 0;

	if (nic_dev->rss_state == HINIC3_RSS_DISABLE) {
		if (rss_hf != 0)
			return -EINVAL;

		PMD_DRV_LOG(INFO, "RSS is not enabled");
		return 0;
	}

	if (rss_conf->rss_key_len > HINIC3_RSS_KEY_SIZE) {
		PMD_DRV_LOG(ERR, "Invalid RSS key, rss_key_len: %d",
			    rss_conf->rss_key_len);
		return -EINVAL;
	}

	if (rss_conf->rss_key) {
		err = hinic3_rss_set_hash_key(nic_dev->hwdev, rss_conf->rss_key,
					      rss_conf->rss_key_len);
		if (err) {
			PMD_DRV_LOG(ERR, "Set RSS hash key failed");
			return err;
		}
		memcpy((void *)nic_dev->rss_key, (void *)rss_conf->rss_key,
		       (size_t)rss_conf->rss_key_len);
	}

	rss_type.ipv4 = (rss_hf & (RTE_ETH_RSS_IPV4 | RTE_ETH_RSS_FRAG_IPV4 |
		RTE_ETH_RSS_NONFRAG_IPV4_OTHER)) ? 1 : 0;
	rss_type.tcp_ipv4 = (rss_hf & RTE_ETH_RSS_NONFRAG_IPV4_TCP) ? 1 : 0;
	rss_type.ipv6 = (rss_hf & (RTE_ETH_RSS_IPV6 | RTE_ETH_RSS_FRAG_IPV6 |
		RTE_ETH_RSS_NONFRAG_IPV6_OTHER)) ? 1 : 0;
	rss_type.tcp_ipv6 = (rss_hf & RTE_ETH_RSS_NONFRAG_IPV6_TCP) ? 1 : 0;
	rss_type.udp_ipv4 = (rss_hf & RTE_ETH_RSS_NONFRAG_IPV4_UDP) ? 1 : 0;
	rss_type.udp_ipv6 = (rss_hf & RTE_ETH_RSS_NONFRAG_IPV6_UDP) ? 1 : 0;

	err = hinic3_set_rss_type(nic_dev->hwdev, rss_type);
	if (err)
		PMD_DRV_LOG(ERR, "Set RSS type failed");
	nic_dev->rss_type = rss_type;
	return err;
}

/**
 * Get the RSS hash configuration.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[out] rss_conf
 *   RSS configuration data.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_rss_conf_get(struct rte_eth_dev *dev,
			       struct rte_eth_rss_conf *rss_conf)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_rss_type rss_type = {0};
	int err;

	if (!rss_conf)
		return -EINVAL;

	if (nic_dev->rss_state == HINIC3_RSS_DISABLE &&
	    nic_dev->dcb->dcb_on == 0) {
		rss_conf->rss_hf = 0;
		PMD_DRV_LOG(INFO, "RSS is not enabled");
		return 0;
	}

	if (rss_conf->rss_key &&
	    rss_conf->rss_key_len >= HINIC3_RSS_KEY_SIZE) {
		/*
		 * Get RSS key from driver to reduce the frequency of the MPU
		 * accessing the RSS memory.
		 */
		rss_conf->rss_key_len = sizeof(nic_dev->rss_key);
		memcpy((void *)rss_conf->rss_key, (void *)nic_dev->rss_key,
		       (size_t)rss_conf->rss_key_len);
	}

	err = hinic3_get_rss_type(nic_dev->hwdev, &rss_type);
	if (err)
		return err;

	rss_conf->rss_hf = 0;
	rss_conf->rss_hf |=  rss_type.ipv4 ? (RTE_ETH_RSS_IPV4 |
		RTE_ETH_RSS_FRAG_IPV4 | RTE_ETH_RSS_NONFRAG_IPV4_OTHER) : 0;
	rss_conf->rss_hf |=  rss_type.tcp_ipv4 ? RTE_ETH_RSS_NONFRAG_IPV4_TCP : 0;
	rss_conf->rss_hf |=  rss_type.ipv6 ? (RTE_ETH_RSS_IPV6 |
		RTE_ETH_RSS_FRAG_IPV6 | RTE_ETH_RSS_NONFRAG_IPV6_OTHER) : 0;
	rss_conf->rss_hf |=  rss_type.tcp_ipv6 ? RTE_ETH_RSS_NONFRAG_IPV6_TCP : 0;
	rss_conf->rss_hf |=  rss_type.udp_ipv4 ? RTE_ETH_RSS_NONFRAG_IPV4_UDP : 0;
	rss_conf->rss_hf |=  rss_type.udp_ipv6 ? RTE_ETH_RSS_NONFRAG_IPV6_UDP : 0;

	return 0;
}

/**
 * Get the RETA indirection table.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[out] reta_conf
 *   Pointer to RETA configuration structure array.
 * @param[in] reta_size
 *   Size of the RETA table.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_rss_reta_query(struct rte_eth_dev *dev,
				 struct rte_eth_rss_reta_entry64 *reta_conf,
				 uint16_t reta_size)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u32 indirtbl[HINIC3_RSS_INDIR_SIZE] = {0};
	u16 idx, shift;
	u16 i;
	int err;

	if (nic_dev->rss_state == HINIC3_RSS_DISABLE) {
		PMD_DRV_LOG(INFO, "RSS is not enabled");
		return 0;
	}

	err = hinic3_rss_get_indir_tbl(nic_dev->hwdev, indirtbl, HINIC3_RSS_INDIR_SIZE);
	if (err) {
		PMD_DRV_LOG(ERR, "Get RSS retas table failed, error: %d",
			    err);
		return err;
	}

	if ((reta_size != HINIC3_RSS_INDIR_SIZE && !IS_QPOOL_MODE(nic_dev->hwdev)) ||
	    (reta_size != nic_dev->indir_table_size && IS_QPOOL_MODE(nic_dev->hwdev) && IS_SP230_NIC(nic_dev))) {
		PMD_DRV_LOG(ERR, "Invalid reta size, reta_size: %d", reta_size);
		return -EINVAL;
	}

	for (i = 0; i < reta_size; i++) {
		idx = i / RTE_ETH_RETA_GROUP_SIZE;
		shift = i % RTE_ETH_RETA_GROUP_SIZE;
		if (reta_conf[idx].mask & (1ULL << shift))
			reta_conf[idx].reta[shift] = (uint16_t)indirtbl[i];
	}

	return 0;
}

/**
 * Update the RETA indirection table.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] reta_conf
 *   Pointer to RETA configuration structure array.
 * @param[in] reta_size
 *   Size of the RETA table.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_rss_reta_update(struct rte_eth_dev *dev,
				  struct rte_eth_rss_reta_entry64 *reta_conf,
				  uint16_t reta_size)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u32 indirtbl[HINIC3_RSS_INDIR_SIZE] = {0};
	u16 idx, shift;
	u16 i;
	int err;

	if (nic_dev->rss_state == HINIC3_RSS_DISABLE)
		return 0;

	if (reta_size != HINIC3_RSS_INDIR_SIZE) {
		PMD_DRV_LOG(ERR, "Invalid reta size, reta_size: %d", reta_size);
		return -EINVAL;
	}

	if (!reta_conf) {
		PMD_DRV_LOG(ERR, "reta_conf is NULL");
		return -EINVAL;
	}

	err = hinic3_rss_get_indir_tbl(nic_dev->hwdev, indirtbl, HINIC3_RSS_INDIR_SIZE);
	if (err)
		return err;

	/* Update RSS reta table */
	for (i = 0; i < reta_size; i++) {
		idx = i / RTE_ETH_RETA_GROUP_SIZE;
		shift = i % RTE_ETH_RETA_GROUP_SIZE;
		if (reta_conf[idx].mask & (1ULL << shift))
			indirtbl[i] = reta_conf[idx].reta[shift];
	}

	for (i = 0 ; i < reta_size; i++) {
		if (indirtbl[i] >= nic_dev->num_rqs) {
			PMD_DRV_LOG(ERR, "Invalid reta entry, index: %d, num_rqs: %d",
				    indirtbl[i], nic_dev->num_rqs);
			return -EFAULT;
		}
	}

	if (IS_QPOOL_MODE(nic_dev->hwdev))
 		err = hinic3_rss_set_indir_tbl_qpool(nic_dev->hwdev, indirtbl, HINIC3_RSS_INDIR_SIZE);
 	else
 		err = hinic3_rss_set_indir_tbl(nic_dev->hwdev, indirtbl, HINIC3_RSS_INDIR_SIZE);

	if (err)
		PMD_DRV_LOG(ERR, "Set RSS reta table failed");

	return err;
}

/**
 * Get device generic statistics.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[out] stats
 *   Stats structure output buffer.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int
#ifdef DPDK_25_11
hinic3_dev_stats_get(struct rte_eth_dev *dev, struct rte_eth_stats *stats,
		     struct eth_queue_stats *qstats)
#else
hinic3_dev_stats_get(struct rte_eth_dev *dev, struct rte_eth_stats *stats)
#endif
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_vport_stats vport_stats;
	struct hinic3_rxq *rxq = NULL;
	struct hinic3_txq *txq = NULL;
	int i, err, q_num;
	u64 rx_discards_pmd = 0;

	err = hinic3_get_vport_stats(nic_dev->hwdev, &vport_stats);
	if (err) {
		PMD_DRV_LOG(ERR, "Get vport stats from fw failed, nic_dev: %s",
			    nic_dev->dev_name);
		return err;
	}

	dev->data->rx_mbuf_alloc_failed = 0;

	/* Rx queue stats */
	q_num = (nic_dev->num_rqs < RTE_ETHDEV_QUEUE_STAT_CNTRS) ?
			nic_dev->num_rqs : RTE_ETHDEV_QUEUE_STAT_CNTRS;
	for (i = 0; i < q_num; i++) {
		u64 q_ipackets;

		rxq = nic_dev->rxqs[i];
		if (rxq == NULL)
			continue;
#ifdef HINIC3_XSTAT_MBUF_USE
		rxq->rxq_stats.left_mbuf = rxq->rxq_stats.alloc_mbuf - rxq->rxq_stats.free_mbuf;
#endif
		rxq->rxq_stats.errors = rxq->rxq_stats.other_errors;

		/* With SW RSS enabled, what queue i actually delivers to the
		 * application are the packets sent up by SW RSS, so use sw_rss_pkts
		 * as the per-queue RX count to make /ethdev/stats reflect the queue
		 * distribution after SW RSS; keep the hardware RX count otherwise.
		 */
		q_ipackets = nic_dev->config.rx_sw_rss ?
			     rxq->rxq_stats.sw_rss_pkts :
			     rxq->rxq_stats.packets;

#ifdef DPDK_25_11
		if (qstats) {
			qstats->q_ipackets[i] = q_ipackets;
			qstats->q_ibytes[i] = rxq->rxq_stats.bytes;
			qstats->q_errors[i] = rxq->rxq_stats.errors;
		}
#else
		stats->q_ipackets[i] = q_ipackets;
		stats->q_ibytes[i] = rxq->rxq_stats.bytes;
		stats->q_errors[i] = rxq->rxq_stats.errors;
#endif

		stats->ierrors += rxq->rxq_stats.errors;
		rx_discards_pmd += rxq->rxq_stats.dropped;
		dev->data->rx_mbuf_alloc_failed += rxq->rxq_stats.rx_nombuf;
	}

	/* Tx queue stats */
	q_num = (nic_dev->num_sqs < RTE_ETHDEV_QUEUE_STAT_CNTRS) ?
		nic_dev->num_sqs : RTE_ETHDEV_QUEUE_STAT_CNTRS;
	for (i = 0; i < q_num; i++) {
		txq = nic_dev->txqs[i];
		if (txq == NULL)
			continue;
#ifdef DPDK_25_11
		if (qstats) {
			qstats->q_opackets[i] = txq->txq_stats.packets;
			qstats->q_obytes[i] = txq->txq_stats.bytes;
		}
#else
		stats->q_opackets[i] = txq->txq_stats.packets;
		stats->q_obytes[i] = txq->txq_stats.bytes;
#endif
		stats->oerrors += (txq->txq_stats.tx_busy +
				  txq->txq_stats.off_errs);
	}

	if (IS_QPOOL_MODE(nic_dev->hwdev) || (HINIC3_IS_VF(nic_dev->hwdev) && IS_SP230_NIC(nic_dev))) {
		q_num = (nic_dev->num_rqs < HINIC3_QUEUE_STAT_CNTRS) ?
			nic_dev->num_rqs : HINIC3_QUEUE_STAT_CNTRS;

		for (i = 0; i < q_num; i++) {
			rxq = nic_dev->rxqs[i];
			if (rxq == NULL)
				continue;
			stats->ipackets += rxq->rxq_stats.packets;
			stats->ibytes += rxq->rxq_stats.bytes;
			stats->imissed += rxq->rxq_stats.dropped;
		}

		q_num = (nic_dev->num_sqs < HINIC3_QUEUE_STAT_CNTRS) ?
			nic_dev->num_sqs :  HINIC3_QUEUE_STAT_CNTRS;
		for (i = 0; i < q_num; i++) {
			txq = nic_dev->txqs[i];
			if (txq == NULL)
				continue;
			stats->opackets += txq->txq_stats.packets;
			stats->obytes += txq->txq_stats.bytes;
		}

		return 0;
	}

	/* Vport stats */
	stats->oerrors += vport_stats.tx_discard_vport;

	stats->imissed = vport_stats.rx_discard_vport + rx_discards_pmd;

	stats->ipackets = (vport_stats.rx_unicast_pkts_vport +
			  vport_stats.rx_multicast_pkts_vport +
			  vport_stats.rx_broadcast_pkts_vport -
			  rx_discards_pmd);

	stats->opackets = (vport_stats.tx_unicast_pkts_vport +
			  vport_stats.tx_multicast_pkts_vport +
			  vport_stats.tx_broadcast_pkts_vport);

	stats->ibytes = (vport_stats.rx_unicast_bytes_vport +
			vport_stats.rx_multicast_bytes_vport +
			vport_stats.rx_broadcast_bytes_vport);

	stats->obytes = (vport_stats.tx_unicast_bytes_vport +
			vport_stats.tx_multicast_bytes_vport +
			vport_stats.tx_broadcast_bytes_vport);
	return 0;
}

/**
 * Clear device generic statistics.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_dev_stats_reset(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	struct hinic3_rxq *rxq = NULL;
	struct hinic3_txq *txq = NULL;
	int qid;
	int err;

	err = hinic3_clear_vport_stats(nic_dev->hwdev);
	if (err)
		return err;

	for (qid = 0; qid < nic_dev->num_rqs; qid++) {
		rxq = nic_dev->rxqs[qid];
		if (rxq == NULL)
			continue;
		memset(&rxq->rxq_stats, 0, sizeof(struct hinic3_rxq_stats));
	}

	for (qid = 0; qid < nic_dev->num_sqs; qid++) {
		txq = nic_dev->txqs[qid];
		if (txq == NULL)
			continue;
		memset(&txq->txq_stats, 0, sizeof(struct hinic3_txq_stats));
	}

	return 0;
}

static u16
get_port_cir_drop(struct hinic3_nic_dev *nic_dev,
		  struct rte_eth_xstat *xstats)
{
	struct hinic3_cir_drop port_stats;
	u16 i;
	int err = 0;

	memset(&port_stats, 0, sizeof(port_stats));

	if (IS_SP620_NIC(nic_dev)) {
		err = hinic3_get_cir_drop(nic_dev->hwdev, &port_stats);
		if (err) {
			PMD_DRV_LOG(ERR, "Failed to get CPB cir drops from fw.");

			for (i = 0; i < ARRAY_LEN(hinic3_cir_drop_stats_strings); i++)
				xstats[i].value = 0;

			return ARRAY_LEN(hinic3_cir_drop_stats_strings);
		}
	}

	for (i = 0; i < ARRAY_LEN(hinic3_cir_drop_stats_strings); i++) {
		memcpy(&xstats[i].value,
		       (const char *)&port_stats + hinic3_cir_drop_stats_strings[i].offset,
		       sizeof(u64));
	}

	return ARRAY_LEN(hinic3_cir_drop_stats_strings);
}

/**
 * Get device extended statistics.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[out] xstats
 *   Pointer to rte extended stats table.
 * @param[in] n
 *   The size of the stats table.
 *
 * @retval positive: Number of extended stats on success and stats is filled
 * @retval negative: Failure
 */
static int hinic3_dev_xstats_get(struct rte_eth_dev *dev,
				 struct rte_eth_xstat *xstats, unsigned int n)
{
	struct hinic3_nic_dev *nic_dev;
	struct mag_phy_port_stats port_stats;
	struct hinic3_vport_stats vport_stats;
	struct hinic3_rxq *rxq = NULL;
	struct hinic3_rxq_stats rxq_stats;
	struct hinic3_txq *txq = NULL;
	struct hinic3_txq_stats txq_stats;
	u16 qid;
	u32 i;
	int err, count;

	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	count = hinic3_xstats_calc_num(nic_dev);
	if ((int)n < count)
		return count;

	count = 0;

	/* Get stats from rxq stats structure */
	for (qid = 0; qid < nic_dev->num_rqs; qid++) {
		rxq = nic_dev->rxqs[qid];
		if (rxq == NULL)
			continue;

#ifdef HINIC3_XSTAT_RXBUF_INFO
		hinic3_get_stats(rxq);
#endif

#ifdef HINIC3_XSTAT_MBUF_USE
		rxq->rxq_stats.left_mbuf = rxq->rxq_stats.alloc_mbuf - rxq->rxq_stats.free_mbuf;
#endif
		rxq->rxq_stats.errors = rxq->rxq_stats.csum_errors + rxq->rxq_stats.other_errors;

		memcpy((void *)&rxq_stats, (void *)&rxq->rxq_stats,
		       sizeof(rxq->rxq_stats));

		for (i = 0; i < HINIC3_RXQ_XSTATS_NUM; i++) {
			xstats[count].value =
				*(uint64_t *)(((char *)&rxq_stats) +
				hinic3_rxq_stats_strings[i].offset);
			xstats[count].id = count;
			count++;
		}
	}

	/* Get stats from txq stats structure */
	for (qid = 0; qid < nic_dev->num_sqs; qid++) {
		txq = nic_dev->txqs[qid];
		if (txq == NULL)
			continue;
		memcpy((void *)&txq_stats, (void *)&txq->txq_stats,
		       sizeof(txq->txq_stats));

		for (i = 0; i < HINIC3_TXQ_XSTATS_NUM; i++) {
			xstats[count].value =
				*(uint64_t *)(((char *)&txq_stats) +
				hinic3_txq_stats_strings[i].offset);
			xstats[count].id = count;
			count++;
		}
	}

	/* Get stats from vport stats structure */
	err = hinic3_get_vport_stats(nic_dev->hwdev, &vport_stats);
	if (err)
		return err;

	for (i = 0; i < HINIC3_VPORT_XSTATS_NUM; i++) {
		xstats[count].value =
			*(uint64_t *)(((char *)&vport_stats) +
			hinic3_vport_stats_strings[i].offset);
		xstats[count].id = count;
		count++;
	}

	/* Get stats from phy CPB stats structure */
	count += get_port_cir_drop(nic_dev, &xstats[count]);

	if (HINIC3_IS_VF(nic_dev->hwdev))
		return count;

	/* Get stats from phy port stats structure */
	err = hinic3_get_phy_port_stats(nic_dev->hwdev, &port_stats);
	if (err)
		return err;

	for (i = 0; i < HINIC3_PHYPORT_XSTATS_NUM; i++) {
		xstats[count].value = *(uint64_t *)(((char *)&port_stats) +
				hinic3_phyport_stats_strings[i].offset);
		xstats[count].id = count;
		count++;
	}

	return count;
}

/**
 * Clear device extended statistics.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_dev_xstats_reset(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	int err;

	err = hinic3_dev_stats_reset(dev);
	if (err)
		return err;

	if (hinic3_func_type(nic_dev->hwdev) != TYPE_VF) {
		err = hinic3_clear_phy_port_stats(nic_dev->hwdev);
		if (err)
			return err;
	}

	return 0;
}

/**
 * Retrieve names of extended device statistics
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[out] xstats_names
 *   Buffer to insert names into.
 *
 * @return
 *   Number of xstats names.
 */
static int hinic3_dev_xstats_get_names(struct rte_eth_dev *dev,
				       struct rte_eth_xstat_name *xstats_names,
				       __rte_unused unsigned int limit)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	int count = 0;
	u16 i, q_num;

	if (xstats_names == NULL)
		return hinic3_xstats_calc_num(nic_dev);

	/* Get pmd rxq stats name */
	for (q_num = 0; q_num < nic_dev->num_rqs; q_num++) {
		for (i = 0; i < HINIC3_RXQ_XSTATS_NUM; i++) {
			snprintf(xstats_names[count].name,
				 sizeof(xstats_names[count].name),
				 "rxq%d_%s_pmd", q_num,
				 hinic3_rxq_stats_strings[i].name);
			count++;
		}
	}

	/* Get pmd txq stats name */
	for (q_num = 0; q_num < nic_dev->num_sqs; q_num++) {
		for (i = 0; i < HINIC3_TXQ_XSTATS_NUM; i++) {
			snprintf(xstats_names[count].name,
				 sizeof(xstats_names[count].name),
				 "txq%d_%s_pmd", q_num,
				 hinic3_txq_stats_strings[i].name);
			count++;
		}
	}

	/* Get vport stats name */
	for (i = 0; i < HINIC3_VPORT_XSTATS_NUM; i++) {
		snprintf(xstats_names[count].name,
			 sizeof(xstats_names[count].name),
			 "%s", hinic3_vport_stats_strings[i].name);
		count++;
	}

	/* Get phy CPB stats name */
	for (i = 0; i < HINIC3_CIR_DROP_XSTATS_NUM; i++) {
		snprintf(xstats_names[count].name,
			 sizeof(xstats_names[count].name),
			 "%s", hinic3_cir_drop_stats_strings[i].name);
		count++;
	}

	if (HINIC3_IS_VF(nic_dev->hwdev))
		return count;

	/* Get phy port stats name */
	for (i = 0; i < HINIC3_PHYPORT_XSTATS_NUM; i++) {
		snprintf(xstats_names[count].name,
			 sizeof(xstats_names[count].name),
			 "%s", hinic3_phyport_stats_strings[i].name);
		count++;
	}

	return count;
}

#ifdef DPDK_24_11
static const uint32_t *
hinic3_dev_supported_ptypes_get(__rte_unused struct rte_eth_dev *dev, size_t *no_of_elements)
#else
static const uint32_t *
hinic3_dev_supported_ptypes_get(__rte_unused struct rte_eth_dev *dev)
#endif
{
	static const uint32_t ptypes[] = {
		RTE_PTYPE_L3_IPV4_EXT_UNKNOWN,
		RTE_PTYPE_L3_IPV6_EXT_UNKNOWN,
		RTE_PTYPE_L4_TCP,
		RTE_PTYPE_L4_UDP,
		RTE_PTYPE_L4_SCTP,
		RTE_PTYPE_L4_NONFRAG,
		RTE_PTYPE_TUNNEL_IP,
		RTE_PTYPE_TUNNEL_GRE,
		RTE_PTYPE_TUNNEL_VXLAN,
		RTE_PTYPE_TUNNEL_VXLAN_GPE,
		RTE_PTYPE_TUNNEL_GENEVE,
		RTE_PTYPE_INNER_L3_IPV4_EXT_UNKNOWN,
		RTE_PTYPE_INNER_L3_IPV6_EXT_UNKNOWN,
		RTE_PTYPE_INNER_L4_TCP,
		RTE_PTYPE_INNER_L4_UDP,
		RTE_PTYPE_INNER_L4_SCTP,
		RTE_PTYPE_INNER_L4_NONFRAG,
	};
#ifdef DPDK_24_11
	*no_of_elements = RTE_DIM(ptypes);
#endif
	return ptypes;
}

static void hinic3_rxq_info_get(struct rte_eth_dev *dev, uint16_t queue_id,
				struct rte_eth_rxq_info *rxq_info)
{
	struct hinic3_rxq *rxq = dev->data->rx_queues[queue_id];

	if (rxq == NULL) {
		PMD_DRV_LOG(ERR, "rxq is NULL for queue_id %u", queue_id);
		return;
	}
	rxq_info->mp = rxq->mb_pool;
	rxq_info->nb_desc = rxq->q_depth;
	rxq_info->scattered_rx = dev->data->scattered_rx;
}

static void hinic3_txq_info_get(struct rte_eth_dev *dev, uint16_t queue_id,
				struct rte_eth_txq_info *txq_qinfo)
{
	struct hinic3_txq *txq = dev->data->tx_queues[queue_id];

	if (txq == NULL) {
		PMD_DRV_LOG(ERR, "txq is NULL for queue_id %u", queue_id);
		return;
	}
	txq_qinfo->nb_desc = txq->q_depth;
}

/**
 * Update MAC address
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] addr
 *   Pointer to MAC address
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_set_mac_addr(struct rte_eth_dev *dev,
			       struct rte_ether_addr *addr)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	char mac_addr[RTE_ETHER_ADDR_FMT_SIZE];
	u16 func_id;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
		PMD_DRV_LOG(WARNING, "Qpool mode not support set mac addr.");
		return 0;
	}

	if (IS_BIFUR_MODE(nic_dev->hwdev)) {
		if (hinic3_bifur_is_shared_dev(nic_dev->hwdev->pci_dev)) {
			PMD_DRV_LOG(INFO, "The current mode not support set mac.");
			return -EPERM;
		}
	}

	if (!rte_is_valid_assigned_ether_addr(addr)) {
		rte_ether_format_addr(mac_addr, RTE_ETHER_ADDR_FMT_SIZE, addr);
		PMD_DRV_LOG(ERR, "Set invalid MAC address %s", mac_addr);
		return -EINVAL;
	}

	func_id = hinic3_global_func_id(nic_dev->hwdev);
	err = hinic3_update_mac(nic_dev->hwdev,
				nic_dev->default_addr.addr_bytes,
				addr->addr_bytes, 0, func_id);
	if (err)
		return err;

	rte_ether_addr_copy(addr, &nic_dev->default_addr);
	rte_ether_format_addr(mac_addr, RTE_ETHER_ADDR_FMT_SIZE,
			      &nic_dev->default_addr);

	PMD_DRV_LOG(INFO, "Set new MAC address %s", mac_addr);
	return 0;
}

/**
 * Remove a MAC address.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] index
 *   MAC address index.
 */
static void hinic3_mac_addr_remove(struct rte_eth_dev *dev, uint32_t index)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u16 func_id;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 	 	PMD_DRV_LOG(WARNING, "Qpool mode not support remove mac addr.");
 	 	return;
 	}

	if (index >= HINIC3_MAX_UC_MAC_ADDRS) {
		PMD_DRV_LOG(INFO, "Remove MAC index(%u) is out of range",
			    index);
		return;
	}

	func_id = hinic3_global_func_id(nic_dev->hwdev);
	err = hinic3_del_mac(nic_dev->hwdev,
			     dev->data->mac_addrs[index].addr_bytes,
			     0, func_id);
	if (err)
		PMD_DRV_LOG(ERR, "Remove MAC index(%u) failed", index);
}

/**
 * Add a MAC address.
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] mac_addr
 *   MAC address to register.
 * @param[in] index
 *   MAC address index.
 * @param[in] vmdq
 *   VMDq pool index to associate address with (unused_).
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_mac_addr_add(struct rte_eth_dev *dev,
			       struct rte_ether_addr *mac_addr, uint32_t index,
			       __rte_unused uint32_t vmdq)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	unsigned int i;
	u16 func_id;
	int err;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 	 	PMD_DRV_LOG(WARNING, "Qpool mode not support add mac addr.");
 	 	return -EINVAL;
 	}

	if (!rte_is_valid_assigned_ether_addr(mac_addr)) {
		PMD_DRV_LOG(ERR, "Add invalid MAC address");
		return -EINVAL;
	}

	if (index >= HINIC3_MAX_UC_MAC_ADDRS) {
		PMD_DRV_LOG(ERR, "Add MAC index(%u) is out of range", index);
		return -EINVAL;
	}

	/* Make sure this address doesn't already be configured */
	for (i = 0; i < HINIC3_MAX_UC_MAC_ADDRS; i++) {
		if (rte_is_same_ether_addr(mac_addr,
				&dev->data->mac_addrs[i])) {
			PMD_DRV_LOG(ERR, "MAC address is already configured");
			return -EADDRINUSE;
		}
	}

	func_id = hinic3_global_func_id(nic_dev->hwdev);
	err = hinic3_set_mac(nic_dev->hwdev, mac_addr->addr_bytes, 0, func_id);
	if (err)
		return err;

	return 0;
}

static void hinic3_delete_mc_addr_list(struct hinic3_nic_dev *nic_dev)
{
	u16 func_id;
	u32 i;

	if (IS_QPOOL_MODE(nic_dev->hwdev)) {
 	 	PMD_DRV_LOG(WARNING, "Qpool mode not support set mac addr list.");
 	 	return;
 	}

	func_id = hinic3_global_func_id(nic_dev->hwdev);

	for (i = 0; i < HINIC3_MAX_MC_MAC_ADDRS; i++) {
		if (rte_is_zero_ether_addr(&nic_dev->mc_list[i]))
			break;

		hinic3_del_mac(nic_dev->hwdev, nic_dev->mc_list[i].addr_bytes,
			       0, func_id);
		memset(&nic_dev->mc_list[i], 0, sizeof(struct rte_ether_addr));
	}
}

/**
 * Set multicast MAC address
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] mc_addr_set
 *   Pointer to multicast MAC address
 * @param[in] nb_mc_addr
 *   The number of multicast MAC address to set
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_set_mc_addr_list(struct rte_eth_dev *dev,
				   struct rte_ether_addr *mc_addr_set,
				   uint32_t nb_mc_addr)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	char mac_addr[RTE_ETHER_ADDR_FMT_SIZE];
	u16 func_id;
	int err;
	u32 i;

	func_id = hinic3_global_func_id(nic_dev->hwdev);

	/* Delete old multi_cast addrs firstly */
	hinic3_delete_mc_addr_list(nic_dev);

	if (nb_mc_addr > HINIC3_MAX_MC_MAC_ADDRS)
		return -EINVAL;

	for (i = 0; i < nb_mc_addr; i++) {
		if (!rte_is_multicast_ether_addr(&mc_addr_set[i])) {
			rte_ether_format_addr(mac_addr, RTE_ETHER_ADDR_FMT_SIZE,
					      &mc_addr_set[i]);
			PMD_DRV_LOG(ERR, "Set mc MAC addr failed, addr(%s) invalid",
				    mac_addr);
			return -EINVAL;
		}
	}

	for (i = 0; i < nb_mc_addr; i++) {
		err = hinic3_set_mac(nic_dev->hwdev, mc_addr_set[i].addr_bytes,
				     0, func_id);
		if (err) {
			hinic3_delete_mc_addr_list(nic_dev);
			return err;
		}

		rte_ether_addr_copy(&mc_addr_set[i], &nic_dev->mc_list[i]);
	}

	return 0;
}

/**
 * Manage flow director filter operations
 *
 * @param[in] dev
 *   Pointer to ethernet device structure.
 * @param[in] filter_type
 *   Filter type.
 * @param[in] filter_op
 *   Operation to perform.
 * @param[in] arg
 *   Pointer to operation-specific structure.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
#ifdef DPDK_21_11
static int hinic3_dev_filter_ctrl(struct rte_eth_dev *dev, const struct rte_flow_ops **arg)
{
	RTE_SET_USED(dev);
	*arg = &hinic3_flow_ops;
	return 0;
}
#else
static int hinic3_dev_filter_ctrl(struct rte_eth_dev *dev,
				  enum rte_filter_type filter_type,
				  enum rte_filter_op filter_op,
				  void *arg)
{
	RTE_SET_USED(dev);
	switch (filter_type) {
	case RTE_ETH_FILTER_GENERIC:
		if (filter_op != RTE_ETH_FILTER_GET)
			return -EINVAL;
		*(const void **)arg = &hinic3_flow_ops;
		break;
	default:
		PMD_DRV_LOG(INFO, "Filter type (%d) not supported",
			filter_type);
		return -EINVAL;
	}
	return 0;
}
#endif
static int hinic3_get_reg(__rte_unused struct rte_eth_dev *dev,
			  __rte_unused struct rte_dev_reg_info *regs)
{
	return 0;
}

#ifdef DPDK_20_11
static bool hinic3_fec_param_valid(uint32_t fec_param)
{
	if ((fec_param == HINIC3_FEC_MODE_LLRS)  ||
	    (fec_param == HINIC3_FEC_MODE_RS)    ||
	    (fec_param == HINIC3_FEC_MODE_BASER) ||
	    (fec_param == HINIC3_FEC_MODE_OFF)) {
		return true;
	}

	return false;
}

static int hinic3_fec_set(struct rte_eth_dev *dev, uint32_t fec_capa)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	int err;

	if (hinic3_fec_param_valid(fec_capa) == false) {
		PMD_DRV_LOG(ERR, "Fec param is valid, failed to set fec param.");
		return -EINVAL;
	}

	err = hinic3_set_fec_mode(nic_dev->hwdev, (u8)fec_capa);
	if (err) {
		PMD_DRV_LOG(ERR, "Set fec param failed: %d.", err);
		return err;
	}

	nic_dev->fec_mode = fec_capa;

	return 0;
}

static int hinic3_fec_get(struct rte_eth_dev *dev, uint32_t *fec_capa)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u8 advertised_fec = 0;
	int err;

	err = hinic3_get_fec_mode(nic_dev->hwdev, &advertised_fec, 0);
	if (err) {
		PMD_DRV_LOG(ERR, "Get fec parma failed: %d.", err);
		return err;
	}

	*fec_capa = (u32)advertised_fec;

	return 0;
}

static int hinic3_fec_capability_get(struct rte_eth_dev *dev,
			struct rte_eth_fec_capa *speed_fec_capa,
			unsigned int num)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	u8 supported_fec = 0;
	int err;

	if (speed_fec_capa == NULL)
		return HINIC3_FEC_CAPA_NUM_PER_SPEED;

	if (num < HINIC3_FEC_CAPA_NUM_PER_SPEED) {
		PMD_DRV_LOG(ERR, "Not enough array size(%u) to store FEC capabilities, should not be less than %u.",
			    num, HINIC3_FEC_CAPA_NUM_PER_SPEED);
		return -EINVAL;
	}

	err = hinic3_get_fec_mode(nic_dev->hwdev, 0, &supported_fec);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to get fec capability, err: %d.", err);
		return err;
	}

	speed_fec_capa->speed = nic_dev->hwdev->speed;
	speed_fec_capa->capa = (u32)supported_fec;

	if (speed_fec_capa->speed == RTE_ETH_SPEED_NUM_NONE ||
		speed_fec_capa->capa == 0)
		return -ENOTSUP;

	return HINIC3_FEC_CAPA_NUM_PER_SPEED;
}

#endif

static const struct eth_dev_ops hinic3_pmd_ops = {
	.dev_configure                 = hinic3_dev_configure,
	.dev_infos_get                 = hinic3_dev_infos_get,
	.dev_supported_ptypes_get      = hinic3_dev_supported_ptypes_get,
	.fw_version_get                = hinic3_fw_version_get,
	.dev_set_link_up               = hinic3_dev_set_link_up,
	.dev_set_link_down             = hinic3_dev_set_link_down,
	.link_update                   = hinic3_link_update,
	.rx_queue_setup                = hinic3_rx_queue_setup,
	.tx_queue_setup                = hinic3_tx_queue_setup,
	.rx_queue_release              = hinic3_rx_queue_release,
	.tx_queue_release              = hinic3_tx_queue_release,
	.rx_queue_start                = hinic3_dev_rx_queue_start,
	.rx_queue_stop                 = hinic3_dev_rx_queue_stop,
	.tx_queue_start                = hinic3_dev_tx_queue_start,
	.tx_queue_stop                 = hinic3_dev_tx_queue_stop,
	.rx_queue_intr_enable          = hinic3_dev_rx_queue_intr_enable,
	.rx_queue_intr_disable         = hinic3_dev_rx_queue_intr_disable,
#ifndef DPDK_20_11
	.rx_queue_count                = hinic3_dev_rx_queue_count,
#ifndef DPDK_21_11
	.rx_descriptor_done            = hinic3_dev_rx_descriptor_done,
#else
	.rx_descriptor_status          = hinic3_dev_rx_descriptor_done,
#endif
	.rx_descriptor_status          = hinic3_dev_rx_descriptor_status,
	.tx_descriptor_status          = hinic3_dev_tx_descriptor_status,
#endif
	.dev_start                     = hinic3_dev_start,
	.dev_stop                      = hinic3_dev_stop,
	.dev_close                     = hinic3_dev_close,
	.dev_reset                     = hinic3_dev_reset,
	.mtu_set                       = hinic3_dev_set_mtu,
	.vlan_filter_set               = hinic3_vlan_filter_set,
	.vlan_offload_set              = hinic3_vlan_offload_set,
	.allmulticast_enable           = hinic3_dev_allmulticast_enable,
	.allmulticast_disable          = hinic3_dev_allmulticast_disable,
	.promiscuous_enable            = hinic3_dev_promiscuous_enable,
	.promiscuous_disable           = hinic3_dev_promiscuous_disable,
	.flow_ctrl_get                 = hinic3_dev_flow_ctrl_get,
	.flow_ctrl_set                 = hinic3_dev_flow_ctrl_set,
	.rss_hash_update               = hinic3_rss_hash_update,
	.rss_hash_conf_get             = hinic3_rss_conf_get,
	.reta_update                   = hinic3_rss_reta_update,
	.reta_query                    = hinic3_rss_reta_query,
	.stats_get                     = hinic3_dev_stats_get,
	.stats_reset                   = hinic3_dev_stats_reset,
	.xstats_get                    = hinic3_dev_xstats_get,
	.xstats_reset                  = hinic3_dev_xstats_reset,
	.xstats_get_names              = hinic3_dev_xstats_get_names,
	.rxq_info_get                  = hinic3_rxq_info_get,
	.txq_info_get                  = hinic3_txq_info_get,
	.mac_addr_set                  = hinic3_set_mac_addr,
	.mac_addr_remove               = hinic3_mac_addr_remove,
	.mac_addr_add                  = hinic3_mac_addr_add,
	.set_mc_addr_list              = hinic3_set_mc_addr_list,
#ifndef DPDK_21_11
	.filter_ctrl                   = hinic3_dev_filter_ctrl,
#else
	.flow_ops_get                  = hinic3_dev_filter_ctrl,
#endif
	.get_reg                       = hinic3_get_reg,
	.get_dcb_info                  = hinic3_get_dcb_info,
	.tm_ops_get                    = hinic3_tm_ops_get,
	.hairpin_cap_get               = hinic3_hairpin_cap_get,
#ifdef DPDK_20_11
	.hairpin_get_peer_ports        = hinic3_hairpin_get_peer_ports,
#endif
	.rx_hairpin_queue_setup        = hinic3_rx_hairpin_queue_setup,
	.tx_hairpin_queue_setup        = hinic3_tx_hairpin_queue_setup,
	.tx_burst_mode_get             = hinic3_tx_burst_mode_get,
#ifdef DPDK_20_11
	.fec_get_capability	       = hinic3_fec_capability_get,
	.fec_get                       = hinic3_fec_get,
	.fec_set               	       = hinic3_fec_set,
#endif
};

static const struct eth_dev_ops hinic3_pmd_vf_ops = {
	.dev_configure                 = hinic3_dev_configure,
	.dev_infos_get                 = hinic3_dev_infos_get,
	.dev_supported_ptypes_get      = hinic3_dev_supported_ptypes_get,
	.fw_version_get                = hinic3_fw_version_get,
	.dev_set_link_up               = hinic3_dev_set_link_up,
	.dev_set_link_down             = hinic3_dev_set_link_down,
	.rx_queue_setup                = hinic3_rx_queue_setup,
	.tx_queue_setup                = hinic3_tx_queue_setup,
	.rx_queue_intr_enable          = hinic3_dev_rx_queue_intr_enable,
	.rx_queue_intr_disable         = hinic3_dev_rx_queue_intr_disable,

	.rx_queue_start                = hinic3_dev_rx_queue_start,
	.rx_queue_stop                 = hinic3_dev_rx_queue_stop,
	.tx_queue_start                = hinic3_dev_tx_queue_start,
	.tx_queue_stop                 = hinic3_dev_tx_queue_stop,

	.dev_start                     = hinic3_dev_start,
	.link_update                   = hinic3_link_update,
	.rx_queue_release              = hinic3_rx_queue_release,
	.tx_queue_release              = hinic3_tx_queue_release,
	.dev_stop                      = hinic3_dev_stop,
	.dev_close                     = hinic3_dev_close,
	.mtu_set                       = hinic3_dev_set_mtu,
	.vlan_filter_set               = hinic3_vlan_filter_set,
	.vlan_offload_set              = hinic3_vlan_offload_set,
	.allmulticast_enable           = hinic3_dev_allmulticast_enable,
	.allmulticast_disable          = hinic3_dev_allmulticast_disable,
	.promiscuous_enable            = hinic3_dev_promiscuous_enable,
	.promiscuous_disable           = hinic3_dev_promiscuous_disable,
	.rss_hash_update               = hinic3_rss_hash_update,
	.rss_hash_conf_get             = hinic3_rss_conf_get,
	.reta_update                   = hinic3_rss_reta_update,
	.reta_query                    = hinic3_rss_reta_query,
	.stats_get                     = hinic3_dev_stats_get,
	.stats_reset                   = hinic3_dev_stats_reset,
	.xstats_get                    = hinic3_dev_xstats_get,
	.xstats_reset                  = hinic3_dev_xstats_reset,
	.xstats_get_names              = hinic3_dev_xstats_get_names,
	.rxq_info_get                  = hinic3_rxq_info_get,
	.txq_info_get                  = hinic3_txq_info_get,
	.mac_addr_set                  = hinic3_set_mac_addr,
	.mac_addr_remove               = hinic3_mac_addr_remove,
	.mac_addr_add                  = hinic3_mac_addr_add,
	.set_mc_addr_list              = hinic3_set_mc_addr_list,
#ifndef DPDK_21_11
	.filter_ctrl                   = hinic3_dev_filter_ctrl,
#else
	.flow_ops_get                  = hinic3_dev_filter_ctrl,
#endif
	.get_dcb_info                  = hinic3_get_dcb_info,
	.tm_ops_get                    = hinic3_tm_ops_get,
	.hairpin_cap_get               = hinic3_hairpin_cap_get,
#ifdef DPDK_20_11
	.hairpin_get_peer_ports        = hinic3_hairpin_get_peer_ports,
#endif
	.rx_hairpin_queue_setup        = hinic3_rx_hairpin_queue_setup,
	.tx_hairpin_queue_setup        = hinic3_tx_hairpin_queue_setup,
	.tx_burst_mode_get             = hinic3_tx_burst_mode_get,
};

/**
 * Init mac_vlan table in hardwares.
 *
 * @param[in] eth_dev
 *   Pointer to ethernet device structure.
 *
 * @retval zero: Success
 * @retval non-zero: Failure
 */
static int hinic3_init_mac_table(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev =
				HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	u8 addr_bytes[RTE_ETHER_ADDR_LEN];
	u16 func_id = 0;
	int err = 0;

	err = hinic3_get_default_mac(nic_dev->hwdev, addr_bytes,
				     RTE_ETHER_ADDR_LEN);
	if (err)
		return err;

	rte_ether_addr_copy((struct rte_ether_addr *)addr_bytes,
			    &eth_dev->data->mac_addrs[0]);
	if (rte_is_zero_ether_addr(&eth_dev->data->mac_addrs[0]) ||
		rte_is_broadcast_ether_addr(&eth_dev->data->mac_addrs[0]))
		rte_eth_random_addr(eth_dev->data->mac_addrs[0].addr_bytes);

	func_id = hinic3_global_func_id(nic_dev->hwdev);
	err = hinic3_set_mac(nic_dev->hwdev,
			     eth_dev->data->mac_addrs[0].addr_bytes,
			     0, func_id);
	if (err && err != HINIC3_PF_SET_VF_ALREADY)
		return err;

	rte_ether_addr_copy(&eth_dev->data->mac_addrs[0],
			    &nic_dev->default_addr);

	return 0;
}

/**
 * Deinit mac_vlan table in hardware.
 *
 * @param[in] eth_dev
 *   Pointer to ethernet device structure.
 */
static void hinic3_deinit_mac_addr(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev =
				HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	u16 func_id = 0;
	int err;
	int i;

	func_id = hinic3_global_func_id(nic_dev->hwdev);

	for (i = 0; i < HINIC3_MAX_UC_MAC_ADDRS; i++) {
		if (rte_is_zero_ether_addr(&eth_dev->data->mac_addrs[i]))
			continue;

		err = hinic3_del_mac(nic_dev->hwdev,
				     eth_dev->data->mac_addrs[i].addr_bytes,
				     0, func_id);
		if (err && err != HINIC3_PF_SET_VF_ALREADY)
			PMD_DRV_LOG(ERR, "Delete mac table failed, dev_name: %s",
				    eth_dev->data->name);

		memset(&eth_dev->data->mac_addrs[i], 0,
		       sizeof(struct rte_ether_addr));
	}

	/* Delete multicast mac addrs */
	hinic3_delete_mc_addr_list(nic_dev);
}

static int hinic3_pf_get_default_cos(struct hinic3_hwdev *hwdev, u8 *cos_id)
{
	u8 default_cos = 0;
	u8 valid_cos_bitmap;
	u8 i;

	valid_cos_bitmap = hwdev->cfg_mgmt->svc_cap.cos_valid_bitmap;
	if (!valid_cos_bitmap) {
		PMD_DRV_LOG(ERR, "PF has none cos to support\n");
		return -EFAULT;
	}

	for (i = 0; i < HINIC3_COS_NUM_MAX; i++) {
		if (valid_cos_bitmap & BIT(i))
			 /* Find max cos id as default cos */
			default_cos = i;
	}

	*cos_id = default_cos;

	return 0;
}

static void hinic3_get_cos_mask(struct hinic3_hwdev *hwdev, u8 *cos_mask)
{
	u8 cos_mask_mode;

	cos_mask_mode = hwdev->cfg_mgmt->svc_cap.cos_mask_mode;
	if (!cos_mask_mode) {
		*cos_mask = HINIC3_DEFAULT_COS_MASK; /* default: 8 COS*/
		PMD_DRV_LOG(INFO,
			"cos mask not provided by firmware, use default 0x%x",
			HINIC3_DEFAULT_COS_MASK);
		return;
	}

	*cos_mask = cos_mask_mode;
}

static void hinic3_get_cos_mask_bitmap(struct hinic3_nic_dev *nic_dev)
{
	int i;
	u8 default_cos = 0;
	u8 cos_mask_bitmap = nic_dev->hwdev->cfg_mgmt->svc_cap.cos_mask_bitmap == 0
			? HINIC3_DEFAULT_COS_MASK_BITMAP
			: nic_dev->hwdev->cfg_mgmt->svc_cap.cos_mask_bitmap;

	PMD_DRV_LOG(INFO, "cos_mask_bitmap: 0x%x", cos_mask_bitmap);
	for (i = HINIC3_COS_NUM_MAX - 1; i >= 0; i--) {
		if (cos_mask_bitmap & BIT(i)) {
			default_cos = i;
			break;
		}
	}

	for (i = 0; i < HINIC3_COS_NUM_MAX; i++) {
		nic_dev->cos_map[i] = ((BIT(i) & cos_mask_bitmap) == 0) ? default_cos : i;
	}
}

static int hinic3_init_default_cos(struct hinic3_nic_dev *nic_dev)
{
	u8 cos_mask = 0;
	u8 cos_id = 0;
	int err;

	hinic3_get_cos_mask(nic_dev->hwdev, &cos_mask);

	if (!HINIC3_IS_VF(nic_dev->hwdev)) {
		err = hinic3_pf_get_default_cos(nic_dev->hwdev, &cos_id);
		if (err) {
			PMD_DRV_LOG(ERR, "Get PF default cos failed, err: %d", err);
			return err;
		}
	} else {
		err = hinic3_vf_get_default_cos(nic_dev->hwdev, &cos_id);
		if (err) {
			PMD_DRV_LOG(ERR, "Get VF default cos failed, err: %d", err);
			return err;
		}
	}

	nic_dev->cos_mask = cos_mask;
	nic_dev->default_cos = cos_id;
	PMD_DRV_LOG(INFO, "Default cos %d, cos mask %d", nic_dev->default_cos, nic_dev->cos_mask);
	return 0;
}

static int hinic3_set_default_hw_feature(struct hinic3_nic_dev *nic_dev)
{
	int err;
	hinic3_get_cos_mask_bitmap(nic_dev);
	err = hinic3_init_default_cos(nic_dev);
	if (err)
		return err;

	if (hinic3_func_type(nic_dev->hwdev) == TYPE_VF)
		return 0;

	err = hinic3_set_link_status_follow(nic_dev->hwdev,
					   HINIC3_LINK_FOLLOW_PORT);
	if (err == HINIC3_MGMT_CMD_UNSUPPORTED)
		PMD_DRV_LOG(WARNING, "Don't support to set link status follow phy port status");
	else if (err)
		return err;

	return 0;
}

static int hinic3_parse_version(const char *str, uint8_t *ver) {
	if (str == NULL || ver == NULL)
		return -EINVAL;

	uint8_t idx = 0;
	uint8_t val = 0;
	uint8_t char_cnt = 0;

	for (const char *p = str; *p; ++p) {
		if (++char_cnt > HINIC3_FW_VERSION_LEN)
			return -EINVAL;

		unsigned char c = *p;
		if (c >= '0' && c <= '9')
			val = val * 10 + (c - '0');
		else if (c == '.') {
				if (idx >= HINIC3_FW_VERSION_NUM - 1)
					return -EINVAL;
				ver[idx++] = val;
				val = 0;
		} else
			return -EINVAL;
	}
	if (idx != HINIC3_FW_VERSION_NUM - 1)
		return -EINVAL;

	ver[idx++] = val;
	return 0;
}

static int hinic3_check_fw_version(struct rte_eth_dev *eth_dev)
{
	char fw_version[HINIC3_FW_VERSION_LEN];
	int fw_size = HINIC3_FW_VERSION_LEN;
	uint8_t version[HINIC3_FW_VERSION_NUM];
	int ret = hinic3_fw_version_get(eth_dev, fw_version, fw_size);
	if (ret != 0) {
		PMD_DRV_LOG(ERR, "Get firmware version failed, err: %d", ret);
		return ret;
	}
	ret = hinic3_parse_version(fw_version, version);
	if(ret) {
		PMD_DRV_LOG(ERR, "Parse firmware version failed, err: %d", ret);
		return ret;
	}
	if (!strcmp(fw_version, "15.19.2.9")) {
		PMD_DRV_LOG(ERR, "Unsupported firmware version:%s", fw_version);
		return -ENOTSUP;
	}
	return 0;
}

static int hinic3_func_init(struct rte_eth_dev *eth_dev)
{
	struct hinic3_tcam_info *tcam_info = NULL;
	struct hinic3_nic_dev *nic_dev = NULL;
	struct rte_pci_device *pci_dev = NULL;
	unsigned long compact_cqe = 0;
	int err;

	pci_dev = RTE_ETH_DEV_TO_PCI(eth_dev);

	/* EAL is secondary and eth_dev is already created */
	if (rte_eal_process_type() != RTE_PROC_PRIMARY) {
		PMD_DRV_LOG(INFO, "Initialize %s in secondary process",
			    eth_dev->data->name);

		char name[RTE_ETH_NAME_MAX_LEN];
		snprintf(name, sizeof(name), "%s", eth_dev->data->name);
		eth_dev = rte_eth_dev_attach_secondary(name);
		if (eth_dev == NULL) {
			PMD_DRV_LOG(ERR, "can not attach rte ethdev, dev_name: %s", name);
			return -ENOMEM;
		}

		nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
		if (nic_dev == NULL) {
			PMD_DRV_LOG(ERR, "nic_dev hwdev is NULL, dev_name: %s", name);
			return -ENOMEM;
		}

		if (HINIC3_FUNC_TYPE(nic_dev->hwdev) == TYPE_VF) {
			eth_dev->dev_ops = &hinic3_pmd_vf_ops;
		} else {
			eth_dev->dev_ops = &hinic3_pmd_ops;
		}
		return 0;
	}

	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	memset(nic_dev, 0, sizeof(*nic_dev));

	if (access(BIFUR_GDEV_PATH, F_OK) == 0 && !is_sp230_pci_dev(pci_dev)) {
		if (hinic3_bifur_is_shared_dev(pci_dev)) {
			PMD_DRV_LOG(INFO, "It`s a shared vf for flow bifurcation");
			/* HINIC3_FUNC_EXCLUSIVE is default value. */
			nic_dev->hinic3_function_mode = HINIC3_FUNC_SHARED;
		}
	}

	nic_dev->id_table = pci_id_hinic3_map;
	nic_dev->nic_type = hinic3_get_nic_type(pci_dev);

	(void)snprintf(nic_dev->dev_name, sizeof(nic_dev->dev_name),
		       "dbdf-%.4x:%.2x:%.2x.%x",
		       pci_dev->addr.domain, pci_dev->addr.bus,
		       pci_dev->addr.devid, pci_dev->addr.function);

	/* Alloc mac_addrs */
	eth_dev->data->mac_addrs = rte_zmalloc("hinic3_mac",
		HINIC3_MAX_UC_MAC_ADDRS * sizeof(struct rte_ether_addr), 0);
	if (!eth_dev->data->mac_addrs) {
		PMD_DRV_LOG(ERR, "Allocate %zx bytes to store MAC addresses "
			    "failed, dev_name: %s",
			    HINIC3_MAX_UC_MAC_ADDRS *
			    sizeof(struct rte_ether_addr),
			    eth_dev->data->name);
		err = -ENOMEM;
		goto alloc_eth_addr_fail;
	}

	nic_dev->mc_list = rte_zmalloc("hinic3_mc",
		HINIC3_MAX_MC_MAC_ADDRS * sizeof(struct rte_ether_addr), 0);
	if (!nic_dev->mc_list) {
		PMD_DRV_LOG(ERR, "Allocate %zx bytes to store multicast "
			    "addresses failed, dev_name: %s",
			    HINIC3_MAX_MC_MAC_ADDRS *
			    sizeof(struct rte_ether_addr),
			    eth_dev->data->name);
		err = -ENOMEM;
		goto alloc_mc_list_fail;
	}

#ifndef DPDK_20_11
	/*
	 * Pass the information to the rte_eth_dev_close() that it should also
	 * release the private port resources.
	 */
	eth_dev->data->dev_flags |= RTE_ETH_DEV_CLOSE_REMOVE;
#endif

	/* Create hardware device */
	nic_dev->hwdev = rte_zmalloc("hinic3_hwdev", sizeof(*(nic_dev->hwdev)),
				     RTE_CACHE_LINE_SIZE);
	if (!nic_dev->hwdev) {
		PMD_DRV_LOG(ERR, "Allocate hwdev memory failed, dev_name: %s",
			    eth_dev->data->name);
		err = -ENOMEM;
		goto alloc_hwdev_mem_fail;
	}

	nic_dev->hwdev->pci_dev = pci_dev;
	nic_dev->hwdev->dev_handle = nic_dev;
	nic_dev->hwdev->eth_dev = eth_dev;
	nic_dev->hwdev->port_id = eth_dev->data->port_id;
	nic_dev->hwdev->qinfo_type = (access(BIFUR_GDEV_PATH, F_OK) == 0 &&
				      !is_sp230_pci_dev(pci_dev)) ?
				      HINIC3_QINFO_TYPE_BIFUR : HINIC3_QINFO_TYPE_NORMAL;

	err = hinic3_init_hwdev(nic_dev->hwdev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init chip hwdev failed, dev_name: %s",
			    eth_dev->data->name);
		goto init_hwdev_fail;
	}

	nic_dev->max_sqs = hinic3_func_max_sqs(nic_dev->hwdev);
	nic_dev->max_rqs = hinic3_func_max_rqs(nic_dev->hwdev);

	if (HINIC3_FUNC_TYPE(nic_dev->hwdev) == TYPE_VF)

		eth_dev->dev_ops = &hinic3_pmd_vf_ops;
	else
		eth_dev->dev_ops = &hinic3_pmd_ops;

	err = hinic3_init_nic_hwdev(nic_dev->hwdev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init nic hwdev failed, dev_name: %s",
			    eth_dev->data->name);
		goto init_nic_hwdev_fail;
	}

	err = hinic3_check_fw_version(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Check firmware version failed, err: %d", err);
		goto check_fw_version_fail;
	}
	err = hinic3_get_feature_from_hw(nic_dev->hwdev, &nic_dev->feature_cap, 1);
	if (err) {
		PMD_DRV_LOG(ERR, "Get nic feature from hardware failed, dev_name: %s",
			    eth_dev->data->name);
		goto get_cap_fail;
	}

	if (!IS_SP620_NIC(nic_dev)) {
		if (hinic3_read_module_param(nic_dev, "rq_wqe_type", &compact_cqe) != 0) {
			err = -EINVAL;
			goto get_cap_fail;
		}

		if (compact_cqe == 1)
			nic_dev->feature_cap &= ~(NIC_F_RX_SW_COMPACT_CQE | NIC_F_RX_HW_COMPACT_CQE);
	}

	err = hinic3_init_sw_rxtxqs(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init sw rxqs or txqs failed, dev_name: %s",
			    eth_dev->data->name);
		goto init_sw_rxtxqs_fail;
	}

	err = hinic3_init_mac_table(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init mac table failed, dev_name: %s",
			    eth_dev->data->name);
		goto init_mac_table_fail;
	}

	/* Set hardware feature to default status */
	err = hinic3_set_default_hw_feature(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Set hw default features failed, dev_name: %s",
			    eth_dev->data->name);
		goto set_default_feature_fail;
	}

	/* Register callback func to eal lib */
	err = rte_intr_callback_register(PCI_DEV_TO_INTR_HANDLE(pci_dev),
					 hinic3_dev_interrupt_handler,
					 (void *)eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Register intr callback failed, dev_name: %s",
			    eth_dev->data->name);
		goto reg_intr_cb_fail;
	}

	/* Enable uio/vfio intr/eventfd mapping */
	err = rte_intr_enable(PCI_DEV_TO_INTR_HANDLE(pci_dev));
	if (err) {
		PMD_DRV_LOG(ERR, "Enable rte interrupt failed, dev_name: %s",
			    eth_dev->data->name);
		goto enable_intr_fail;
	}

	err = hinic3_init_rx_ptype_table(eth_dev);
	if (err)
		PMD_DRV_LOG(ERR, "Failed to create ptype_table.");

	tcam_info = &nic_dev->tcam;
	memset(tcam_info, 0, sizeof(struct hinic3_tcam_info));
	TAILQ_INIT(&tcam_info->tcam_list);
	TAILQ_INIT(&tcam_info->tcam_dynamic_info.tcam_dynamic_list);
	TAILQ_INIT(&tcam_info->sem_tcam_list);
	TAILQ_INIT(&nic_dev->filter_ethertype_list);
	TAILQ_INIT(&nic_dev->filter_fdir_rule_list);
	TAILQ_INIT(&nic_dev->rss_template_list);
	TAILQ_INIT(&nic_dev->stale_flow_list);

	err = hinic3_mutex_init_shared(&nic_dev->rx_mode_mutex);
	if (err) {
		PMD_DRV_LOG(ERR, "Mutex init failed.");
		goto mutex_init_fail;
	}

	hinic3_set_bit(HINIC3_DEV_INTR_EN, &nic_dev->dev_status);

	hinic3_set_bit(HINIC3_DEV_INIT, &nic_dev->dev_status);
	PMD_DRV_LOG(INFO, "Initialize %s in primary succeed",
		    eth_dev->data->name);

#ifdef DPDK_20_11
	/**
	 * Queue xstats filled automatically by ethdev layer.
	 */
	eth_dev->data->dev_flags |= RTE_ETH_DEV_AUTOFILL_QUEUE_XSTATS;
#endif
	err = hinic3_dcb_init(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to init dcb: %d", err);
		goto dcb_init_fail;
	}

	hinic3_tm_conf_init(eth_dev);
	(void)hinic3_pmd_ipsec_init(eth_dev);

	return 0;

dcb_init_fail:
	hinic3_mutex_destroy(&nic_dev->rx_mode_mutex);
mutex_init_fail:
enable_intr_fail:
	(void)rte_intr_callback_unregister(PCI_DEV_TO_INTR_HANDLE(pci_dev),
					   hinic3_dev_interrupt_handler,
					   (void *)eth_dev);

reg_intr_cb_fail:
set_default_feature_fail:
	hinic3_deinit_mac_addr(eth_dev);

init_mac_table_fail:
	hinic3_deinit_sw_rxtxqs(nic_dev);

init_sw_rxtxqs_fail:
get_cap_fail:
check_fw_version_fail:
	hinic3_free_nic_hwdev(nic_dev->hwdev);

init_nic_hwdev_fail:
	hinic3_free_hwdev(nic_dev->hwdev);
	eth_dev->dev_ops = NULL;

init_hwdev_fail:
	rte_free(nic_dev->hwdev);
	nic_dev->hwdev = NULL;

alloc_hwdev_mem_fail:
	rte_free(nic_dev->mc_list);
	nic_dev->mc_list = NULL;

alloc_mc_list_fail:
	rte_free(eth_dev->data->mac_addrs);
	eth_dev->data->mac_addrs = NULL;

alloc_eth_addr_fail:
	PMD_DRV_LOG(ERR, "Initialize %s in primary failed",
		    eth_dev->data->name);
	return err;
}

static int hinic3_get_nic_fd(struct rte_eth_dev *eth_dev)
{
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	struct rte_pci_device *pci_dev = RTE_ETH_DEV_TO_PCI(eth_dev);
	char dev_file[PATH_MAX];
	int fd;
	if (IS_SP230_NIC(nic_dev))
		snprintf(dev_file, sizeof(dev_file), "/dev/bifur_cdev/" PCI_PRI_FMT,
			 pci_dev->addr.domain,
		 	 pci_dev->addr.bus,
			 pci_dev->addr.devid,
			 pci_dev->addr.function);
	else
		snprintf(dev_file, sizeof(dev_file), "/dev/nic_cdev/" PCI_PRI_FMT,
			 pci_dev->addr.domain,
			 pci_dev->addr.bus,
			 pci_dev->addr.devid,
			 pci_dev->addr.function);
	fd = open(dev_file, O_RDWR | O_TRUNC);
	if (fd < 0) {
		PMD_DRV_LOG(ERR, "Open nic_cdev file failed.\n");
		return -EINVAL;
	}

	return fd;
}

static int
hinic3_nic_common_args_check_handler(const char *key, const char *val, void *opaque)
{
	struct hinic3_nic_common_dev_config *config = opaque;
	signed long tmp;

	if (val == NULL || *val == '\0') {
		PMD_DRV_LOG(ERR, "Key %s is missing value.", key);
		return -EINVAL;
	}

	errno = 0;
	tmp = strtol(val, NULL, 0);
	if (errno) {
		rte_errno = errno;
		PMD_DRV_LOG(WARNING, "%s: \"%s\" is an invalid integer.", key, val);
		return -rte_errno;
	}

	if (strcmp(key, "rx_empty_threshold") == 0)
		config->rx_empty_threshold = tmp;
	else if (strcmp(key, "tx_free_loop") == 0)
		config->tx_free_loop = tmp;
	else if (strcmp(key, "tx_pending_limit") == 0)
		config->tx_pending_limit = tmp / HINIC3_CI_PENDING_LIMIT_UNIT;
	else if (strcmp(key, "tx_coalescing_time") == 0)
		config->tx_coalescing_time = tmp / HINIC3_CI_COALESCING_TIME_UNIT;
	else if (strcmp(key, "rx_cqe_compact_en") == 0)
		config->rx_cqe_compact_en = !!tmp;
	else if (strcmp(key, "rx_cqe_coalesce_num") == 0)
		config->rx_cqe_coalesce_num = tmp / HINIC3_CI_PENDING_LIMIT_UNIT;
	else if (strcmp(key, "rx_cqe_timer_loop") == 0)
		config->rx_cqe_timer_loop = tmp / HINIC3_CI_COALESCING_TIME_UNIT;
	else if (strcmp(key, "rx_dma_align") == 0) {
		if (!hinic3_rx_dma_align_is_valid(tmp)) {
			PMD_DRV_LOG(ERR,
				    "rx_dma_align=%lu is invalid; "
				    "must be 0, 1-15 (direct offset), "
				    "64, 128, 256 or 512.", tmp);
			return -EINVAL;
		}
		config->rx_dma_align = tmp;
	}
	else if (strcmp(key, "rx_empty_loop") == 0)
		config->rx_empty_loop = (unsigned int)tmp;
	else if (strcmp(key, "rx_sw_rss") == 0)
		config->rx_sw_rss = !!tmp;
	else if (strcmp(key, "sw_rss_flush_us") == 0)
		config->sw_rss_flush_us = (unsigned int)tmp;
	else {
		PMD_DRV_LOG(ERR, "Unknown parameter: %s", key);
		return -EINVAL;
	}

	return 0;
}

static int
hinic3_nic_common_config_get(struct rte_pci_device *pci_dev,
			     struct hinic3_nic_common_dev_config *config)
{
	int ret = 0;
	struct rte_kvargs *kvlist;
	struct rte_device *eal_dev = &pci_dev->device;

	/* Set private param defaults. */
	config->rx_empty_threshold = HINIC3_RX_EMPTY_THRESHOLD;
	config->tx_free_loop = HINIC3_DEFAULT_TX_FREE_LOOP;
	config->tx_pending_limit = HINIC3_DEFAULT_TX_CI_PENDING_LIMIT;
	config->tx_coalescing_time = HINIC3_DEFAULT_TX_CI_COALESCING_TIME;
	config->rx_cqe_compact_en = HINIC3_RX_CQE_COMPACT_EN;
	config->rx_cqe_coalesce_num = HINIC3_RX_CQE_COALESCE_NUM;
	config->rx_cqe_timer_loop = HINIC3_RX_CQE_TIMER_LOOP;
	config->rx_dma_align = 0;	/* disabled by default */
	config->rx_empty_loop = 0;	/* disabled by default */
	config->rx_sw_rss = 0; /* default disable sw rss */
	config->sw_rss_flush_us = 10; /* cache timeout flush threshold: 10us, balancing batching and low-traffic delivery latency */

	if (eal_dev->devargs == NULL)
		return 0;

	kvlist = rte_kvargs_parse(eal_dev->devargs->args, NULL);
	if (kvlist == NULL) {
		PMD_DRV_LOG(ERR, "nic private parameter err, the format must be '-a dev,[key]=[value]'.");
		return -EINVAL;
	}

	ret = rte_kvargs_process(kvlist, NULL, hinic3_nic_common_args_check_handler, config);
	if (ret)
		ret = -rte_errno;

	rte_kvargs_free(kvlist);

	/*
	 * SW RSS is an SP230-only feature. Fold the NIC check into the config
	 * here so that every downstream consumer only ever has to test
	 * config->rx_sw_rss, instead of repeating the capability predicate at
	 * each use site.
	 */
	if (config->rx_sw_rss && !is_sp230_pci_dev(pci_dev)) {
		PMD_DRV_LOG(WARNING,
			    "rx_sw_rss is only supported on SP230, ignoring it.");
		config->rx_sw_rss = 0;
	}

	PMD_DRV_LOG(
		INFO, "tx_pending_limit:%upkt, tx_coalescing_time:%uus, rx_cqe_coalesce_num:%upkt, rx_cqe_timer_loop:%uus, rx_dma_align:%u, rx_empty_loop:%u.",
		config->tx_pending_limit * HINIC3_CI_PENDING_LIMIT_UNIT, config->tx_coalescing_time * HINIC3_CI_COALESCING_TIME_UNIT,
		config->rx_cqe_coalesce_num * HINIC3_CI_PENDING_LIMIT_UNIT, config->rx_cqe_timer_loop * HINIC3_CI_COALESCING_TIME_UNIT,
		config->rx_dma_align, config->rx_empty_loop);
	return ret;
}

static void hinic3_nic_feature_init(struct hinic3_nic_dev *nic_dev)
{
	if ((HINIC3_SUPPORT_RX_HW_COMPACT_CQE(nic_dev) || HINIC3_SUPPORT_RX_SW_COMPACT_CQE(nic_dev)) &&
	   (nic_dev->config.rx_cqe_compact_en == HINIC3_RX_CQE_COMPACT_EN)) {
		nic_dev->config.rx_cqe_compact_en = HINIC3_RX_CQE_COMPACT_EN;
		PMD_DRV_LOG(INFO, "nic compact_cqe is on.");
	} else {
		nic_dev->config.rx_cqe_compact_en = 0;
		PMD_DRV_LOG(INFO, "nic compact_cqe is off.");
	}
}

static int hinic3_func_init_qpool(struct rte_eth_dev *eth_dev)
{
	struct hinic3_tcam_info *tcam_info = NULL;
	struct hinic3_nic_dev *nic_dev = NULL;
	struct rte_pci_device *pci_dev = NULL;
	unsigned long compact_cqe = 0;
	int err;

	pci_dev = RTE_ETH_DEV_TO_PCI(eth_dev);

	/* EAL is secondary and eth_dev is already created */
	if (rte_eal_process_type() != RTE_PROC_PRIMARY) {
		PMD_DRV_LOG(INFO, "Initialize %s in secondary process",
			    eth_dev->data->name);

		char name[RTE_ETH_NAME_MAX_LEN];
		snprintf(name, sizeof(name), "%s", eth_dev->data->name);
		eth_dev = rte_eth_dev_attach_secondary(name);
		if (eth_dev == NULL) {
			PMD_DRV_LOG(ERR, "can not attach rte ethdev, dev_name: %s", name);
			return -ENOMEM;
		}

		nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
		if (nic_dev == NULL) {
			PMD_DRV_LOG(ERR, "nic_dev hwdev is NULL, dev_name: %s", name);
			return -ENOMEM;
		}

		if (HINIC3_FUNC_TYPE(nic_dev->hwdev) == TYPE_VF)
			eth_dev->dev_ops = &hinic3_pmd_vf_ops;
		else
			eth_dev->dev_ops = &hinic3_pmd_ops;

		return 0;
	}

	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	memset(nic_dev, 0, sizeof(*nic_dev));
	nic_dev->id_table = pci_id_hinic3_map;
	nic_dev->nic_type = hinic3_get_nic_type(pci_dev);

	(void)snprintf(nic_dev->dev_name, sizeof(nic_dev->dev_name),
		       "dbdf-%.4x:%.2x:%.2x.%x",
		       pci_dev->addr.domain, pci_dev->addr.bus,
		       pci_dev->addr.devid, pci_dev->addr.function);

	/* Alloc mac_addrs */
	eth_dev->data->mac_addrs = rte_zmalloc("hinic3_mac",
		HINIC3_MAX_UC_MAC_ADDRS * sizeof(struct rte_ether_addr), 0);
	if (!eth_dev->data->mac_addrs) {
		PMD_DRV_LOG(ERR, "Allocate %zx bytes to store MAC addresses "
			    "failed, dev_name: %s",
			    HINIC3_MAX_UC_MAC_ADDRS *
			    sizeof(struct rte_ether_addr),
			    eth_dev->data->name);
		err = -ENOMEM;
		goto alloc_eth_addr_fail;
	}

	nic_dev->mc_list = rte_zmalloc("hinic3_mc",
		HINIC3_MAX_MC_MAC_ADDRS * sizeof(struct rte_ether_addr), 0);
	if (!nic_dev->mc_list) {
		PMD_DRV_LOG(ERR, "Allocate %zx bytes to store multicast "
			    "addresses failed, dev_name: %s",
			    HINIC3_MAX_MC_MAC_ADDRS *
			    sizeof(struct rte_ether_addr),
			    eth_dev->data->name);
		err = -ENOMEM;
		goto alloc_mc_list_fail;
	}

#ifndef DPDK_20_11
	/*
	 * Pass the information to the rte_eth_dev_close() that it should also
	 * release the private port resources.
	 */
	eth_dev->data->dev_flags |= RTE_ETH_DEV_CLOSE_REMOVE;
#endif

	nic_dev->hwdev = rte_zmalloc("hinic3_hwdev", sizeof(*(nic_dev->hwdev)),
				     RTE_CACHE_LINE_SIZE);
	if (!nic_dev->hwdev) {
		PMD_DRV_LOG(ERR, "Allocate hwdev memory failed, dev_name: %s",
			    eth_dev->data->name);
		err = -ENOMEM;
		goto alloc_hwdev_mem_fail;
	}

	nic_dev->hwdev->pci_dev = pci_dev;
	nic_dev->hwdev->dev_handle = nic_dev;
	nic_dev->hwdev->eth_dev = eth_dev;
	nic_dev->hwdev->port_id = eth_dev->data->port_id;
	nic_dev->hwdev->qinfo_type = HINIC3_QINFO_TYPE_QPOOL;

	nic_dev->fd = hinic3_get_nic_fd(eth_dev);
	if (nic_dev->fd < 0) {
		PMD_DRV_LOG(ERR, "Qpool func init get nic fd failed, fd: %d", nic_dev->fd);
		err = nic_dev->fd;
		goto get_nic_fd_fail;
	}

	err = hinic3_get_link_state_qpool(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Qpool not support start when netdev is down");
		goto link_state_err;
	}

	err = hinic3_init_hwdev(nic_dev->hwdev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init chip hwdev failed, dev_name: %s",
			    eth_dev->data->name);
		goto init_hwdev_fail;
	}

	nic_dev->max_sqs = hinic3_func_max_sqs(nic_dev->hwdev);
	nic_dev->max_rqs = hinic3_func_max_rqs(nic_dev->hwdev);

	if (HINIC3_FUNC_TYPE(nic_dev->hwdev) == TYPE_VF)
		eth_dev->dev_ops = &hinic3_pmd_vf_ops;
	else
		eth_dev->dev_ops = &hinic3_pmd_ops;

	err = hinic3_get_feature_from_hw(nic_dev->hwdev, &nic_dev->feature_cap, 1);
	if (err) {
		PMD_DRV_LOG(ERR, "Get nic feature from hardware failed, dev_name: %s",
			    eth_dev->data->name);
		goto get_cap_fail;
	}

	if (!IS_SP620_NIC(nic_dev)) {
		if (hinic3_read_module_param(nic_dev, "rq_wqe_type", &compact_cqe) != 0)
			goto get_cap_fail;

		if (compact_cqe == 1)
			nic_dev->feature_cap &= ~(NIC_F_RX_SW_COMPACT_CQE | NIC_F_RX_HW_COMPACT_CQE);
	}

	/*
	 * Flow rule extension and pooling are mutually exclusive: in pool mode
	 * the flow table is managed by qpool, so clear the FDIR extension
	 * capability bit to avoid the semantic rule (SEM) installation path.
	 */
	nic_dev->feature_cap &= ~NIC_F_FDIR_EXT;

	err = hinic3_init_sw_rxtxqs(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Init sw rxqs or txqs failed, dev_name: %s",
			    eth_dev->data->name);
		goto init_sw_rxtxqs_fail;
	}

#ifdef DPDK_21_11
	err = rte_intr_fd_set(pci_dev->intr_handle, nic_dev->fd);
	if (err) {
		PMD_DRV_LOG(ERR, "intr fd set failed, err = %d", err);
		goto set_default_feature_fail;
	}
	err = rte_intr_type_set(pci_dev->intr_handle, RTE_INTR_HANDLE_EXT);
	if (err) {
		PMD_DRV_LOG(ERR, "intr type set failed, err = %d", err);
		goto set_default_feature_fail;
	}
#else
	pci_dev->intr_handle.fd = nic_dev->fd;
	pci_dev->intr_handle.type = RTE_INTR_HANDLE_EXT;
#endif

	/* Register callback func to eal lib */
	err = rte_intr_callback_register(PCI_DEV_TO_INTR_HANDLE(pci_dev),
					 hinic3_dev_interrupt_handler_qpool,
					 (void *)eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Register intr callback failed, dev_name: %s",
			    eth_dev->data->name);
		goto reg_intr_cb_fail;
	}

	err = hinic3_init_rx_ptype_table(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to create ptype_table.");
		goto init_rx_ptype_table_fail;
	}

	err = hinic3_get_kernel_addr(eth_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Get kernel addr failed.");
		goto get_kernel_addr_fail;
	}

	tcam_info = &nic_dev->tcam;
	memset(tcam_info, 0, sizeof(struct hinic3_tcam_info));
	TAILQ_INIT(&tcam_info->tcam_list);
	TAILQ_INIT(&tcam_info->tcam_dynamic_info.tcam_dynamic_list);
	TAILQ_INIT(&tcam_info->sem_tcam_list);
	TAILQ_INIT(&nic_dev->filter_ethertype_list);
	TAILQ_INIT(&nic_dev->filter_fdir_rule_list);
	TAILQ_INIT(&nic_dev->rss_template_list);
	TAILQ_INIT(&nic_dev->stale_flow_list);

	hinic3_mutex_init_shared(&nic_dev->rx_mode_mutex);

	hinic3_set_bit(HINIC3_DEV_INTR_EN, &nic_dev->dev_status);

	hinic3_set_bit(HINIC3_DEV_INIT, &nic_dev->dev_status);
	PMD_DRV_LOG(INFO, "Initialize %s in primary succeed",
		    eth_dev->data->name);

#ifdef DPDK_20_11
	/**
	 * Queue xstats filled automatically by ethdev layer.
	 */
	eth_dev->data->dev_flags |= RTE_ETH_DEV_AUTOFILL_QUEUE_XSTATS;
#endif
	err = hinic3_dcb_init(nic_dev);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to init dcb: %d", err);
		goto dcb_init_fail;
	}
	(void)hinic3_pmd_ipsec_init(eth_dev);

	return 0;

dcb_init_fail:
get_kernel_addr_fail:
init_rx_ptype_table_fail:
	(void)rte_intr_callback_unregister(PCI_DEV_TO_INTR_HANDLE(pci_dev),
					   hinic3_dev_interrupt_handler_qpool,
					   (void *)eth_dev);
reg_intr_cb_fail:
#ifdef DPDK_21_11
set_default_feature_fail:
#endif
	hinic3_deinit_sw_rxtxqs(nic_dev);

init_sw_rxtxqs_fail:
get_cap_fail:
	hinic3_free_hwdev(nic_dev->hwdev);
	eth_dev->dev_ops = NULL;

init_hwdev_fail:
link_state_err:
	close(nic_dev->fd);
	nic_dev->fd = -1;
get_nic_fd_fail:
	rte_free(nic_dev->hwdev);
	nic_dev->hwdev = NULL;

alloc_hwdev_mem_fail:
	rte_free(nic_dev->mc_list);
	nic_dev->mc_list = NULL;

alloc_mc_list_fail:
	rte_free(eth_dev->data->mac_addrs);
	eth_dev->data->mac_addrs = NULL;

alloc_eth_addr_fail:
	PMD_DRV_LOG(ERR, "Initialize %s in primary failed",
		    eth_dev->data->name);
	return err;
}

static int hinic3_dev_init(struct rte_eth_dev *eth_dev)
{
	struct rte_pci_device *pci_dev = RTE_ETH_DEV_TO_PCI(eth_dev);;
	struct hinic3_nic_dev *nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(eth_dev);
	char dev_file[PATH_MAX];
	int err;

	if (is_sp230_pci_dev(pci_dev)) {
		snprintf(dev_file, sizeof(dev_file), "/sys/class/bifur_cdev/bifur_cdev!" PCI_PRI_FMT,
		 pci_dev->addr.domain,
		 pci_dev->addr.bus,
		 pci_dev->addr.devid,
		 pci_dev->addr.function);
	} else {
		snprintf(dev_file, sizeof(dev_file), "/sys/class/nic_cdev/nic_cdev!" PCI_PRI_FMT "/qinfo_mode",
		 pci_dev->addr.domain,
		 pci_dev->addr.bus,
		 pci_dev->addr.devid,
		 pci_dev->addr.function);
	}

	PMD_DRV_LOG(INFO, "Initializing %.4x:%.2x:%.2x.%x in %s process",
		    pci_dev->addr.domain, pci_dev->addr.bus,
		    pci_dev->addr.devid, pci_dev->addr.function,
		    (rte_eal_process_type() == RTE_PROC_PRIMARY) ?
		    "primary" : "secondary");

	PMD_DRV_LOG(INFO, "Network Interface pmd driver version: %s", HINIC3_PMD_DRV_VERSION);

	if (hinic3_qinfo_type_detect(dev_file, pci_dev) == HINIC3_QINFO_TYPE_QPOOL)
 		err = hinic3_func_init_qpool(eth_dev);
	else
		err = hinic3_func_init(eth_dev);
	if (err)
		return err;

	err = hinic3_nic_common_config_get(pci_dev, &nic_dev->config);
	if (err < 0) {
		PMD_DRV_LOG(ERR, "Failed to get nic device arguments: %s",
			strerror(rte_errno));
		return err;
	}

	hinic3_nic_feature_init(nic_dev);

	hinic3_select_rx_burst(nic_dev, eth_dev, true);

	/*
	 * TX burst selection follows the firmware capability bit, NOT the RX
	 * CQE mode: SP230/SP560 report NIC_F_TX_WQE_COMPACT_TASK and use the
	 * compact-task burst whose task-info layout is SQ_TASK_INFO_*; SP620
	 * uses the scalar burst with the SQ_TASK_INFO0_* layout. Mixing them
	 * up corrupts bit 19 of pkt_info0 (TUNNEL_FLAG vs VLAN_VALID), which
	 * breaks VLAN insertion / tunnel offload.
	 */
	if (HINIC3_SUPPORT_TX_WQE_COMPACT_TASK(nic_dev))
		eth_dev->tx_pkt_burst = hinic3_xmit_pkts_compact_task;
	else
		eth_dev->tx_pkt_burst = hinic3_xmit_pkts;

	return err;
}

static int hinic3_dev_uninit(struct rte_eth_dev *dev)
{
	struct hinic3_nic_dev *nic_dev;

	nic_dev = HINIC3_ETH_DEV_TO_PRIVATE_NIC_DEV(dev);
	hinic3_clear_bit(HINIC3_DEV_INIT, &nic_dev->dev_status);

	if (rte_eal_process_type() != RTE_PROC_PRIMARY)
		return 0;

#ifdef DPDK_20_11
	return hinic3_dev_close(dev);
#else
	hinic3_dev_close(dev);

	return 0;
#endif
}

static int hinic3_pci_probe(struct rte_pci_driver *pci_drv,
			    struct rte_pci_device *pci_dev)
{
	struct rte_pci_device *work_pci_dev = pci_dev;
	char dev_file[PATH_MAX];
	int ret = 0;
	int qinfo_type;
	if (is_sp230_pci_dev(pci_dev)) {
		snprintf(dev_file, sizeof(dev_file), "/sys/class/bifur_cdev/bifur_cdev!" PCI_PRI_FMT,
		 pci_dev->addr.domain,
		 pci_dev->addr.bus,
		 pci_dev->addr.devid,
		 pci_dev->addr.function);
	} else {
		snprintf(dev_file, sizeof(dev_file), "/sys/class/nic_cdev/nic_cdev!" PCI_PRI_FMT "/qinfo_mode",
		 pci_dev->addr.domain,
		 pci_dev->addr.bus,
		 pci_dev->addr.devid,
		 pci_dev->addr.function);
	}

	qinfo_type = hinic3_qinfo_type_detect(dev_file, pci_dev);

	PMD_DRV_LOG(INFO, "The current loading mode of the PMD driver is %s mode.",
		    qinfo_type == HINIC3_QINFO_TYPE_QPOOL ? "queue qpool" :
		    qinfo_type == HINIC3_QINFO_TYPE_BIFUR ? "traffic bifur" : "normal");

	if (qinfo_type == HINIC3_QINFO_TYPE_NORMAL) {
		if (pci_dev->mem_resource[HINIC3_PCI_DB_BAR].addr == NULL) {
			ret = rte_pci_map_device(pci_dev);
			if (ret != 0) {
				PMD_DRV_LOG(ERR, "Rte pci map device failed: %d", ret);
				return ret;
			}
		}
		pci_drv->drv_flags |= RTE_PCI_DRV_NEED_MAPPING;
	} else if (qinfo_type == HINIC3_QINFO_TYPE_BIFUR) {
		enum BIFUR_ACTION bifur_action = BIFUR_CONTINUE;
		ret = hinic3_bifur_pre_probe(pci_drv, pci_dev, &work_pci_dev, &bifur_action);
		if (ret != 0 || bifur_action == BIFUR_DONE) {
			PMD_DRV_LOG(ERR, "Bifur pre probe failed: %d", ret);
			return ret;
		}
	} else if (qinfo_type == HINIC3_QINFO_TYPE_QPOOL) {
		/* Queue pool mode only works with IOVA as PA. */
		if (rte_eal_iova_mode() != RTE_IOVA_PA) {
			PMD_DRV_LOG(ERR, "Queue pool mode requires IOVA mode 'PA', "
				    "but the current mode is '%s'; please start the "
				    "application with --iova-mode=pa",
				    rte_eal_iova_mode() == RTE_IOVA_VA ? "VA" : "DC");
			return -EINVAL;
		}
	}

	ret = rte_eth_dev_pci_generic_probe(work_pci_dev,
		sizeof(struct hinic3_nic_dev), hinic3_dev_init);
	return ret;
}

static int hinic3_pci_remove(struct rte_pci_device *pci_dev)
{
	int ret;
	ret = rte_eth_dev_pci_generic_remove(pci_dev, hinic3_dev_uninit);
	if (ret != 0) {
		PMD_DRV_LOG(ERR, "hinic3_pci_remove: rte remove failed!");
	}

	if (access(BIFUR_GDEV_PATH, F_OK) == 0 && !is_sp230_pci_dev(pci_dev))
		hinic3_bifur_post_remove(pci_dev);

	return ret;
}

static struct rte_pci_driver rte_hinic3_pmd = {
	.id_table = pci_id_hinic3_map,
	.drv_flags = RTE_PCI_DRV_INTR_LSC,
	.probe = hinic3_pci_probe,
	.remove = hinic3_pci_remove,
};

RTE_PMD_REGISTER_PCI(net_hinic3, rte_hinic3_pmd);
RTE_PMD_REGISTER_PCI_TABLE(net_hinic3, pci_id_hinic3_map);

RTE_INIT(hinic3_init_log)
{
	hinic3_logtype = rte_log_register("pmd.net.hinic3");
	if (hinic3_logtype >= 0)
		rte_log_set_level(hinic3_logtype, RTE_LOG_INFO);
}
