/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2025-2026 Huawei Technologies Co., Ltd
 */

#ifndef _HINIC3_PMD_SW_RSS_H_
#define _HINIC3_PMD_SW_RSS_H_

#include <rte_mbuf.h>
#include <rte_ring.h>

struct hinic3_nic_dev;

/* ===== VXLAN-GPE SW RSS batch cache ===== */
#define HINIC3_SW_RSS_CACHE_THRESH 32
/* Timeout check interval mask: scan for expired caches once every 64 receives
 * so that the scan cost is amortized.
 */
#define HINIC3_SW_RSS_FLUSH_CHK_MASK 0x3F
/* IP version: the high 4 bits of the first IP byte. */
#define HINIC3_SW_RSS_IP_VERSION_SHIFT		4
/* IPv4 IHL: the low 4 bits of version_ihl, expressed in 4-byte words. */
#define HINIC3_SW_RSS_IPV4_IHL_MASK		0x0F
#define HINIC3_SW_RSS_IPV4_IHL_SHIFT		2
/* Byte length of an IPv4 header, derived from its IHL field. */
#define HINIC3_SW_RSS_IPV4_HDR_LEN(ip4) \
	((uint16_t)(((ip4)->version_ihl & HINIC3_SW_RSS_IPV4_IHL_MASK) << \
		    HINIC3_SW_RSS_IPV4_IHL_SHIFT))

/* SW RSS hash key layout: IPv6 src + dst (32B) + L4 ports (4B). */
#define HINIC3_SW_RSS_HASH_KEY_MAX_LEN		36
/* IPv4 src_addr and dst_addr are contiguous, so both are fetched at once. */
#define HINIC3_SW_RSS_IPV4_ADDR_PAIR_LEN	8
#define HINIC3_SW_RSS_IPV6_ADDR_LEN		16
/* IPv6 src + dst address, used as the leading part of the hash key. */
#define HINIC3_SW_RSS_IPV6_ADDR_PAIR_LEN	32
/* TCP/UDP source port + destination port. */
#define HINIC3_SW_RSS_L4_PORT_PAIR_LEN		4

/* VXLAN-GPE header: flags(1) + reserved(1) + next_protocol(1) + vni(3). */
#define HINIC3_VXLAN_GPE_HDR_LEN		8
#define HINIC3_VXLAN_GPE_NEXT_PROTO_OFFSET	3

/* NSH header (RFC 8300): the base header is 8B and the Length field is the low
 * 6 bits of the 16-bit ver_flags_ttl_len, counting 4-byte words for the whole
 * NSH header (base header + SPH + context headers).
 */
#define HINIC3_NSH_BASE_HDR_LEN			8
#define HINIC3_NSH_LEN_OFFSET			1
#define HINIC3_NSH_LEN_MASK			0x3F
#define HINIC3_NSH_LEN_SHIFT			2
/* Minimum valid NSH length, in 4-byte words (base header only). */
#define HINIC3_NSH_MIN_LEN_WORDS		2

/* VXLAN-GPE next_protocol values, describing the encapsulated payload. */
enum hinic3_sw_rss_vxlan_gpe_next_proto {
	HINIC3_SW_RSS_VXLAN_GPE_NEXT_PROTO_IPV4 = 0x01,
	HINIC3_SW_RSS_VXLAN_GPE_NEXT_PROTO_IPV6 = 0x02,
	HINIC3_SW_RSS_VXLAN_GPE_NEXT_PROTO_ETHERNET = 0x03,
	HINIC3_SW_RSS_VXLAN_GPE_NEXT_PROTO_NSH = 0x04,
};

/* Per RX-core batch cache indexed by target queue.
 * cnt is placed first so that it shares the first cache line with the early
 * mbuf pointers; __rte_cache_aligned aligns each array element to 64B so that
 * adjacent entries never overlap across cache lines.
 */
struct hinic3_sw_rss_cache {
	uint16_t cnt;
	uint16_t reserved;
	uint64_t last_tsc;	/* tsc when the first mbuf of this batch was cached, used for the timeout flush decision */
	struct rte_mbuf *mbufs[HINIC3_SW_RSS_CACHE_THRESH];
} __rte_cache_aligned;

/* VXLAN-GPE SW RSS function declarations */
int hinic3_sw_rss_init(struct hinic3_nic_dev *nic_dev);
void hinic3_sw_rss_uninit(struct hinic3_nic_dev *nic_dev);
int hinic3_sw_rss_trace_hook(struct rte_mbuf *m,
			      struct hinic3_nic_dev *nic_dev,
			      uint16_t my_qid,
			      struct hinic3_sw_rss_cache *cache);
void hinic3_sw_rss_flush_expired(struct hinic3_nic_dev *nic_dev,
				 struct hinic3_sw_rss_cache *cache);
void hinic3_sw_rss_flush_all(struct hinic3_nic_dev *nic_dev,
			     struct hinic3_sw_rss_cache *cache);

#endif /* _HINIC3_PMD_SW_RSS_H_ */
