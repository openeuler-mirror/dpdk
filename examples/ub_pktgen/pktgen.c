/* SPDX-License-Identifier: BSD-3-Clause
 * ub_pktgen — packet generation, ub_ring (user role) init and the three
 * worker types (flush / collect / sender). Reference model: demo2/client.c.
 */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <netinet/in.h>

#include <rte_eal.h>
#include <rte_cycles.h>
#include <rte_ethdev.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_ether.h>
#include <rte_ip.h>
#include <rte_udp.h>
#include <rte_random.h>
#include <rte_hash_crc.h>
#include <rte_jhash.h>
#include <rte_thash.h>

#include <rte_ub_ring.h>
#include <rte_eth_ub_ring.h>

#include "ub_pktgen.h"
#include "fwd_table.h"

/* ---- global state ---- */
struct ub_pktgen_cfg g_cfg;

volatile sig_atomic_t g_running = 1;
volatile sig_atomic_t g_tx_on = 0;

struct rte_ub_ring_handle *g_ub;
int g_port_id = -1;
int g_lookup_mode;                      /* set once at startup by main() */
int g_fwd_ports[RTE_MAX_ETHPORTS];
uint32_t g_nb_fwd_ports;
uint32_t g_nb_rxq_port[RTE_MAX_ETHPORTS];
uint32_t g_nb_q;
uint32_t g_nb_rxq = 0;

/* forwarder assignment in launch order (indexed by forwarder number) */
struct forwarder_arg g_fwd_args[RTE_MAX_LCORE];

/* lookup-forward: provider list and per-forwarder queue blocks */
uint32_t g_prov_cnt;
uint32_t g_prov_idx[UB_RING_MAX_NODES];
uint32_t g_nb_fwd_workers;

/* Per-lcore statistics (plain counters, cache-line aligned in
 * ub_pktgen.h). Each worker lcore only writes its own slot, so the hot
 * path never touches a shared cache line; readers sum across lcores. */
struct ub_pktgen_lcore_stats g_ls[RTE_MAX_LCORE];

/* Per-lcore TX buckets: hash-scattered packets are gathered per ub TX
 * queue and flushed as a single burst when the bucket fills, or once it
 * has waited UB_PKTGEN_BUCKET_MAX_AGE rounds (a low-traffic queue must
 * not stall its packets). Each worker lcore touches only its own bucket. */
#define UB_PKTGEN_BUCKET_MAX_AGE 32   /* rounds a bucket may wait */

struct tx_bucket {
	struct rte_mbuf *m[UB_RING_MAX_QUEUES][UB_PKTGEN_MAX_BURST];
	uint16_t cnt[UB_RING_MAX_QUEUES];
	uint32_t birth[UB_RING_MAX_QUEUES];  /* round the bucket started filling */
};

static struct tx_bucket g_buckets[RTE_MAX_LCORE];

/* qstats RX-rate baseline: per-rxq packet counts and the TSC timestamp of the
 * previous qstats call, so each call reports the rate since the previous one
 * (same "since-last" semantics as the stats command). Only the control lcore
 * touches this, so no locking is needed. */
static uint64_t g_qr_prev[UB_RING_MAX_QUEUES];
static uint64_t g_qr_prev_tsc;

/* flush one bucket as a single TX burst. Frees the mbufs when free_after
 * is set (forward-mode RX'd mbufs); leaves them for reuse otherwise
 * (pktgen-mode mbufs are reused for the whole run). */
static uint16_t
bucket_flush(struct tx_bucket *b, uint32_t q, int tx_port,
	     struct ub_pktgen_lcore_stats *st, int free_after)
{
	uint16_t c = b->cnt[q];
	uint16_t s;

	if (c == 0)
		return 0;
	s = rte_eth_tx_burst(tx_port, (uint16_t)q, b->m[q], c);
	st->tx_pkts += s;
	st->tx_pkts_q[q] += s;
	st->tx_drop_q[q] += c - s;
	for (uint16_t i = 0; i < s; i++)
		st->tx_bytes += b->m[q][i]->pkt_len;
	if (free_after)
		for (uint16_t i = 0; i < c; i++)
			rte_pktmbuf_free(b->m[q][i]);
	b->cnt[q] = 0;
	return s;
}

/* add one packet to its queue's bucket; a full bucket flushes immediately */
static inline void
bucket_add(struct tx_bucket *b, uint32_t q, struct rte_mbuf *m, uint32_t round,
	   int tx_port, struct ub_pktgen_lcore_stats *st, int free_after)
{
	if (b->cnt[q] == 0)
		b->birth[q] = round;
	b->m[q][b->cnt[q]++] = m;
	if (b->cnt[q] == UB_PKTGEN_MAX_BURST)
		bucket_flush(b, q, tx_port, st, free_after);
}

/* flush, within the forwarder's own queue block, every bucket that has
 * waited >= UB_PKTGEN_BUCKET_MAX_AGE rounds */
static inline void
bucket_flush_stale(struct tx_bucket *b, uint32_t round, int tx_port,
		   struct ub_pktgen_lcore_stats *st, uint32_t q0,
		   uint32_t nq_own, int free_after)
{
	for (uint32_t q = q0; q < q0 + nq_own; q++)
		if (b->cnt[q] > 0 &&
		    round - b->birth[q] >= UB_PKTGEN_BUCKET_MAX_AGE)
			bucket_flush(b, q, tx_port, st, free_after);
}

/* flush every non-empty bucket (used by the pktgen sender and the forwarder
 * teardown, which cannot accumulate across rounds) */
static inline void
bucket_flush_all(struct tx_bucket *b, int tx_port,
		 struct ub_pktgen_lcore_stats *st, uint32_t nb_q, int free_after)
{
	for (uint32_t q = 0; q < nb_q; q++)
		if (b->cnt[q] > 0)
			bucket_flush(b, q, tx_port, st, free_after);
}

void
ub_pktgen_set_lcore_role(unsigned int lcore, const char *role)
{
	snprintf(g_ls[lcore].role, sizeof(g_ls[lcore].role), "%s", role);
}

void
ub_pktgen_dump_util(void)
{
	printf("\nPer-lcore utilization (work / total loops):\n");
	for (unsigned int l = 0; l < RTE_MAX_LCORE; l++) {
		if (!rte_lcore_is_enabled(l))
			continue;
		struct ub_pktgen_lcore_stats *st = &g_ls[l];
		double pct = st->loop_total ? 100.0 * (double)st->loop_work
					     / (double)st->loop_total : 0.0;
		const char *role = st->role[0] ? st->role : "control";
		printf("  lcore %2u [%-16s] %6.2f%%  (%" PRIu64 " / %" PRIu64 ")\n",
		       l, role, pct, st->loop_work, st->loop_total);
	}
}

void
ub_pktgen_dump_qstats(void)
{
	uint64_t rq[UB_RING_MAX_QUEUES] = {0};
	uint64_t tq[UB_RING_MAX_QUEUES] = {0};
	uint64_t dq[UB_RING_MAX_QUEUES] = {0};
	uint64_t total;
	uint64_t dropped;
	struct rte_eth_stats ns[RTE_MAX_ETHPORTS];
	int have_ns[RTE_MAX_ETHPORTS] = {0};
	int any_ns = 0;

	for (uint32_t p = 0; p < g_nb_fwd_ports; p++)
		if (rte_eth_stats_get(g_fwd_ports[p], &ns[p]) == 0)
			have_ns[p] = any_ns = 1;

	for (unsigned int l = 0; l < RTE_MAX_LCORE; l++) {
		if (!rte_lcore_is_enabled(l))
			continue;
		for (uint32_t q = 0; q < g_nb_rxq; q++)
			rq[q] += g_ls[l].rx_pkts_q[q];
		for (uint32_t q = 0; q < g_nb_q; q++) {
			tq[q] += g_ls[l].tx_pkts_q[q];
			dq[q] += g_ls[l].tx_drop_q[q];
		}
	}

	/* physical NIC drop counters (forward mode only): packets the NIC
	 * itself dropped before the app ever saw them */
	if (any_ns) {
		printf("\nNIC drops (phys ports):\n");
		for (uint32_t p = 0; p < g_nb_fwd_ports; p++) {
			uint64_t qerr = 0;
			uint32_t nq, q;

			if (!have_ns[p])
				continue;
			nq = RTE_MIN(g_nb_rxq_port[p],
				     (uint32_t)RTE_ETHDEV_QUEUE_STAT_CNTRS);
			for (q = 0; q < nq; q++)
				qerr += ns[p].q_errors[q];
			printf("  port %d: rx_nombuf=%" PRIu64 "  imissed=%" PRIu64
			       "  ierrors=%" PRIu64 "  tx_oerrors=%" PRIu64
			       "  q_errors=%" PRIu64 "\n",
			       g_fwd_ports[p], ns[p].rx_nombuf, ns[p].imissed,
			       ns[p].ierrors, ns[p].oerrors, qerr);
		}
	}

	/* mempool headroom: a NIC RX queue can only be refilled while the
	 * pool still has objects, so avail close to 0 means refill starves */
	{
		const char *mpn = g_nb_rxq > 0 ? "ub_pktgen_rx" : "ub_pktgen_tx";
		struct rte_mempool *mp = rte_mempool_lookup(mpn);

		if (mp != NULL) {
			printf("\nMempool %s:\n", mpn);
			printf("  avail=%u  in_use=%u  size=%u\n",
			       rte_mempool_avail_count(mp),
			       rte_mempool_in_use_count(mp), mp->size);
		}
	}

	/* hardware RX queue distribution (forward mode only) */
	if (g_nb_rxq > 0) {
		uint64_t rx_tsc = rte_rdtsc();
		double rx_secs = g_qr_prev_tsc ? (double)(rx_tsc - g_qr_prev_tsc)
					      / rte_get_tsc_hz() : 0.0;
		uint32_t idx = 0;

		total = 0;
		for (uint32_t q = 0; q < g_nb_rxq; q++)
			total += rq[q];
		printf("\nPer-hardware-RX-queue packets (%u queues on %u port(s), "
		       "rate since last qstats):\n", g_nb_rxq, g_nb_fwd_ports);
		printf("  port rxq     app-rx    share      Mpps    nic-rx    qerr\n");
		for (uint32_t p = 0; p < g_nb_fwd_ports; p++) {
			for (uint32_t q = 0; q < g_nb_rxq_port[p]; q++, idx++) {
				double pct = total ? 100.0 * (double)rq[idx] / (double)total : 0.0;
				double mpps = rx_secs > 0.0 ?
					      (double)(rq[idx] - g_qr_prev[idx]) / rx_secs / 1e6 : 0.0;
				uint64_t nic = 0, qerr = 0;

				if (have_ns[p] &&
				    q < (uint32_t)RTE_ETHDEV_QUEUE_STAT_CNTRS) {
					nic = ns[p].q_ipackets[q];
					qerr = ns[p].q_errors[q];
				}
				printf("  %4d %3u: %10" PRIu64 "  (%5.2f%%) %9.2f %10"
				       PRIu64 " %7" PRIu64 "\n", g_fwd_ports[p], q,
				       rq[idx], pct, mpps, nic, qerr);
			}
		}
		printf("  total:     app-rx=%" PRIu64 "  rate=%.2f Mpps\n", total,
		       rx_secs > 0.0 ? (double)total / rx_secs / 1e6 : 0.0);

		/* snapshot for the next call's delta */
		for (uint32_t q = 0; q < g_nb_rxq; q++)
			g_qr_prev[q] = rq[q];
		g_qr_prev_tsc = rx_tsc;
	}

	/* ub TX queue distribution: the app-level drop (drop, = rx->tx in
	 * forward mode / generated in pktgen mode) is what rte_eth_tx_burst()
	 * refused to accept */
	total = 0;
	dropped = 0;
	for (uint32_t q = 0; q < g_nb_q; q++) {
		total += tq[q];
		dropped += dq[q];
	}
	printf("\nPer-ub-TX-queue packets (%u queues):\n", g_nb_q);
	for (uint32_t q = 0; q < g_nb_q; q++) {
		double pct = total ? 100.0 * (double)tq[q] / (double)total : 0.0;
		printf("  queue %3u: tx=%" PRIu64 " (%5.2f%%)  drop=%" PRIu64 "\n",
		       q, tq[q], pct, dq[q]);
	}
	printf("  total:   tx=%" PRIu64 "  drop=%" PRIu64 "\n",
	       total, dropped);

	/* per-provider aggregate (+ LPM hit/miss counters in lookup mode).
	 * Queue -> provider via the O(1) reverse mapping. */
	if (g_prov_cnt > 0 && g_nb_fwd_workers > 0) {
		uint64_t hits = 0, miss = 0;

		printf("\nPer-provider TX (%s, %u provider(s)):\n",
		       g_lookup_mode ? "lookup-forward" : "hash-forward",
		       g_prov_cnt);
		for (uint32_t p = 0; p < g_prov_cnt; p++) {
			uint32_t pi = g_prov_idx[p];
			uint64_t ptq = 0, pdq = 0;
			char hn[64];

			for (uint32_t q = 0; q < g_nb_q; q++)
				if (rte_ub_ring_queue_to_provider(g_ub, q) == pi) {
					ptq += tq[q];
					pdq += dq[q];
				}
			rte_ub_ring_get_node_name(g_ub, pi, hn, sizeof(hn));
			printf("  node %u '%s': tx=%" PRIu64 "  drop=%" PRIu64
			       "\n", pi, hn, ptq, pdq);
		}
		if (g_lookup_mode) {
			uint64_t src_lo = 0, src_hi = 0;

			for (unsigned int l = 0; l < RTE_MAX_LCORE; l++) {
				if (!rte_lcore_is_enabled(l))
					continue;
				hits += g_ls[l].tbl_hits;
				miss += g_ls[l].tbl_miss;
				src_lo += g_ls[l].cls_src_lo;
				src_hi += g_ls[l].cls_src_hi;
			}
			printf("  LPM lookups: hit=%" PRIu64 "  miss(drop)=%"
			       PRIu64 "\n", hits, miss);
			printf("  classified src: <128.0.0.0=%" PRIu64
			       "  >=128.0.0.0=%" PRIu64 "\n", src_lo, src_hi);
		}
	}

	/* forwarder RX -> ub queue blocks: one global block per forwarder in
	 * hash mode, one block per provider in lookup mode */
	if (g_nb_rxq > 0 && g_nb_fwd_ports > 0) {
		int lookup = g_lookup_mode;

		printf("\nForwarder RX->queue-block mapping (%u forwarders, %s):\n",
		       g_nb_fwd_workers, lookup ? "per-provider" : "hash");
		for (uint32_t s = 0; s < g_nb_fwd_workers; s++) {
			const struct forwarder_arg *fa = &g_fwd_args[s];

			printf("  port %d rxq %3u: rx=%" PRIu64 "  blocks:",
			       fa->rx_port, fa->rx_q, rq[fa->rx_idx]);
			if (!lookup) {
				printf("  q%u+%u\n", fa->q0, fa->nq_own);
				continue;
			}
			for (uint32_t p = 0; p < g_prov_cnt; p++) {
				uint32_t pi = g_prov_idx[p];

				if (fa->nqown[pi])
					printf("  p%u:q%u+%u", pi,
					       fa->qbase[pi], fa->nqown[pi]);
			}
			printf("\n");
		}
	}

	/* RX burst size distribution (forward mode): per non-empty RX burst,
	 * how many packets the NIC returned in one poll — mirrors test-pmd's
	 * "set record_burst_stats on" spread */
	if (g_nb_rxq > 0) {
		uint64_t bs[UB_PKTGEN_MAX_BURST + 1] = {0};
		uint64_t btotal = 0;
		for (unsigned int l = 0; l < RTE_MAX_LCORE; l++) {
			if (!rte_lcore_is_enabled(l))
				continue;
			for (uint32_t s = 1; s <= UB_PKTGEN_MAX_BURST; s++) {
				bs[s] += g_ls[l].rx_burst_sizes[s];
				btotal += g_ls[l].rx_burst_sizes[s];
			}
		}
		printf("\nRX burst size distribution (non-empty bursts):\n");
		for (uint32_t s = 1; s <= UB_PKTGEN_MAX_BURST; s++) {
			if (bs[s] == 0)
				continue;
			double pct = btotal ? 100.0 * (double)bs[s] / (double)btotal : 0.0;
			printf("  burst %2u: %" PRIu64 "  (%5.2f%%)\n", s, bs[s], pct);
		}
		printf("  total:    %" PRIu64 " bursts\n", btotal);
	}
}

void
ub_pktgen_get_tx_stats(uint64_t *pkts, uint64_t *bytes)
{
	uint64_t p = 0, b = 0;

	for (unsigned int l = 0; l < RTE_MAX_LCORE; l++) {
		if (!rte_lcore_is_enabled(l))
			continue;
		p += g_ls[l].tx_pkts;
		b += g_ls[l].tx_bytes;
	}
	*pkts = p;
	*bytes = b;
}

uint64_t
ub_pktgen_get_rx_pkts(void)
{
	uint64_t p = 0;

	for (unsigned int l = 0; l < RTE_MAX_LCORE; l++) {
		if (!rte_lcore_is_enabled(l))
			continue;
		p += g_ls[l].rx_pkts;
	}
	return p;
}

void
ub_pktgen_reset_counters(void)
{
	for (unsigned int l = 0; l < RTE_MAX_LCORE; l++) {
		g_ls[l].loop_total = 0;
		g_ls[l].loop_work = 0;
		g_ls[l].tx_pkts = 0;
		g_ls[l].tx_bytes = 0;
		g_ls[l].rx_pkts = 0;
		g_ls[l].tbl_hits = 0;
		g_ls[l].tbl_miss = 0;
		g_ls[l].cls_src_lo = 0;
		g_ls[l].cls_src_hi = 0;
		for (uint32_t q = 0; q < g_nb_q; q++) {
			g_ls[l].tx_pkts_q[q] = 0;
			g_ls[l].tx_drop_q[q] = 0;
		}
		for (uint32_t q = 0; q < g_nb_rxq; q++)
			g_ls[l].rx_pkts_q[q] = 0;
		for (uint32_t s = 0; s <= UB_PKTGEN_MAX_BURST; s++)
			g_ls[l].rx_burst_sizes[s] = 0;
	}
	/* reset the physical NICs' own drop counters too, so qstats shows
	 * deltas since the reset */
	for (uint32_t p = 0; p < g_nb_fwd_ports; p++)
		rte_eth_stats_reset(g_fwd_ports[p]);

	/* drop the qstats RX-rate baseline so the next call restarts the
	 * "since last qstats" interval from this reset instead of mixing in
	 * pre-clear traffic */
	memset(g_qr_prev, 0, sizeof(g_qr_prev));
	g_qr_prev_tsc = 0;
}

/* ---- ub_ring (user role) init + ethdev attach/start ---- */
int
ub_pktgen_init(void)
{
	const char *pn[UB_RING_MAX_NODES];
	const char *un[UB_RING_MAX_NODES];

	for (uint32_t i = 0; i < g_cfg.nb_providers; i++)
		pn[i] = g_cfg.providers[i];
	for (uint32_t i = 0; i < g_cfg.nb_users; i++)
		un[i] = g_cfg.users[i];

	/* user cfg: pn/un node lists, region, prefix, ring geometry.
	 * The user's own rx_ring_count = 0 (the pktgen ub port is TX-only;
	 * recv on it returns 0). Request/response rings are full-mesh N
	 * slots in EVERY shm, so their depths are still required here. */
	struct rte_ub_ring_user_cfg uc;
	memset(&uc, 0, sizeof uc);
	uc.provider_nodes = pn;
	uc.nb_providers = g_cfg.nb_providers;
	uc.user_nodes = un;
	uc.nb_users = g_cfg.nb_users;
	uc.region = g_cfg.region;
	uc.shm_prefix = g_cfg.prefix;
	uc.rx_ring_count = 0;   /* user side: TX-only, no rx rings */
	uc.rx_ring_depth = 0;
	uc.req_ring_esize = 8;  /* bare packed {pi, offset} 8B elements */
	uc.req_ring_depth = 1024;
	uc.resp_ring_esize = 8;
	uc.resp_ring_depth = 1024;

	g_ub = rte_ub_ring_user_init(&uc);
	if (!g_ub) {
		fprintf(stderr, "ub_ring user init failed\n");
		return -1;
	}

	if (rte_ub_ring_enable_mpmc(g_ub) < 0) {
		fprintf(stderr, "ub_ring enable_mpmc failed\n");
		return -1;
	}

	g_port_id = rte_eth_ub_ring_attach("ub_pktgen_eth", g_ub);
	if (g_port_id < 0) {
		fprintf(stderr, "ub_ring ethdev attach failed\n");
		return -1;
	}

	g_nb_q = rte_ub_ring_get_total_queues(g_ub);

	struct rte_eth_conf conf = {
		.rxmode = { .max_lro_pkt_size = RTE_ETHER_MAX_LEN },
	};
	/* user side is TX-only: no RX queues on the ub port. */
	if (rte_eth_dev_configure(g_port_id, 0, g_nb_q, &conf) < 0) {
		fprintf(stderr, "ethdev configure failed\n");
		return -1;
	}
	if (rte_eth_dev_start(g_port_id) < 0) {
		fprintf(stderr, "ethdev start failed\n");
		return -1;
	}

	return 0;
}

void
ub_pktgen_cleanup(void)
{
	if (g_port_id >= 0) {
		rte_eth_dev_stop(g_port_id);
		rte_eth_dev_close(g_port_id);
	}
	for (uint32_t p = 0; p < g_nb_fwd_ports; p++) {
		rte_eth_dev_stop(g_fwd_ports[p]);
		rte_eth_dev_close(g_fwd_ports[p]);
	}
	if (g_ub)
		rte_ub_ring_fini(g_ub);
	g_ub = NULL;
	g_port_id = -1;
	g_nb_fwd_ports = 0;
}

/* ---- random 32-bit IPv4 address (never 0.0.0.0) ---- */
static uint32_t
rand_ip(void)
{
	uint32_t r;
	do {
		r = (uint32_t)rte_rand();
	} while (r == 0);
	return r;
}

/* ---- random total frame length within [min_frame, max_frame] ---- */
static uint32_t
rand_frame_len(void)
{
	return g_cfg.min_frame +
	       (uint32_t)rte_rand_max(g_cfg.max_frame - g_cfg.min_frame + 1);
}

/* ---- (re)fill one mbuf with a random eth + ipv4 + udp frame ---- */
static void
fill_packet(struct rte_mbuf *m)
{
	uint32_t payload_len = rand_frame_len() - UB_PKTGEN_HDR_LEN;

	struct rte_ether_hdr *eth;
	struct rte_ipv4_hdr *ip;
	struct rte_udp_hdr *udp;

	rte_pktmbuf_reset(m);

	eth = (struct rte_ether_hdr *)rte_pktmbuf_append(m, sizeof(*eth));
	ip  = (struct rte_ipv4_hdr *)rte_pktmbuf_append(m, sizeof(*ip));
	udp = (struct rte_udp_hdr *)rte_pktmbuf_append(m, sizeof(*udp));
	rte_pktmbuf_append(m, payload_len);

	/* ethernet (locally administered, fixed) */
	memset(&eth->dst_addr, 0x02, RTE_ETHER_ADDR_LEN);
	memset(&eth->src_addr, 0x03, RTE_ETHER_ADDR_LEN);
	eth->ether_type = rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4);

	/* ipv4 (random src/dst) */
	ip->version_ihl = 0x45;
	ip->type_of_service = 0;
	ip->total_length = rte_cpu_to_be_16(sizeof(*ip) + sizeof(*udp) +
					     payload_len);
	ip->packet_id = (rte_be16_t)rte_rand();
	ip->fragment_offset = 0;
	ip->time_to_live = 64;
	ip->next_proto_id = IPPROTO_UDP;
	ip->src_addr = rand_ip();
	ip->dst_addr = rand_ip();
	ip->hdr_checksum = 0;
	ip->hdr_checksum = rte_ipv4_cksum(ip);

	/* udp (random ports, no checksum) */
	udp->src_port = (rte_be16_t)rte_rand();
	udp->dst_port = (rte_be16_t)rte_rand();
	udp->dgram_len = rte_cpu_to_be_16(sizeof(*udp) + payload_len);
	udp->dgram_cksum = 0;
}

/* ---- flush worker: shadow_tx → shm tx_ring. Each flush lcore owns a
 * disjoint queue block [q0, q0+nq_own); every queue is owned by exactly
 * one flush lcore so the shm tx_ring's SP-enqueue contract holds. ---- */
int
flush_worker(void *arg)
{
	struct flush_arg *fa = arg;
	unsigned int lcore = rte_lcore_id();
	struct ub_pktgen_lcore_stats *st = &g_ls[lcore];

	while (g_running) {
		uint64_t done = 0;
		for (uint32_t i = 0; i < fa->nq_own; i++)
			done += rte_ub_ring_flush_tx(g_ub, fa->q0 + i);
		st->loop_total++;
		if (done)
			st->loop_work++;
	}
	return 0;
}

/* ---- collect (single thread): SC-dequeue this endpoint's OWN request
 * rings (the provider→user return path) and route the packed {pi, offset}
 * elements into pi's local data ring / shared ring. ---- */
int
collect_worker(void *arg)
{
	(void)arg;
	unsigned int lcore = rte_lcore_id();
	struct ub_pktgen_lcore_stats *st = &g_ls[lcore];

	while (g_running) {
		uint64_t n = rte_ub_ring_collect(g_ub);
		st->loop_total++;
		if (n)
			st->loop_work++;
	}
	return 0;
}

/* 4-tuple hash — defined below with the other hash helpers, forward
 * declared here because sender() calls it before its definition. */
static uint32_t hash4_tuple(struct rte_mbuf *m);

/* ---- sender: generate random frames, hash each 4-tuple to a ub TX queue,
 * and TX via the ub_ring ethdev ---- */
int
sender(void *a)
{
	struct sender_arg *sa = a;
	struct rte_mbuf *burst[UB_PKTGEN_MAX_BURST];
	uint32_t nb = g_cfg.burst;
	uint32_t n = 0;
	unsigned int lcore = rte_lcore_id();
	struct ub_pktgen_lcore_stats *st = &g_ls[lcore];
	struct tx_bucket *b = &g_buckets[lcore];

	if (nb > UB_PKTGEN_MAX_BURST)
		nb = UB_PKTGEN_MAX_BURST;

	/* each sender holds its burst of mbufs for the whole run: the PMD
	 * encodes (memcpy) their content into shm buffers on every TX, so the
	 * local mbufs are reused and freed only at exit. */
	for (; n < nb; n++) {
		burst[n] = rte_pktmbuf_alloc(sa->mp);
		if (!burst[n])
			break;
	}
	if (n == 0) {
		printf("[lcore %u] mempool exhausted, nothing to send\n",
		       rte_lcore_id());
		return 0;
	}

	while (g_running) {
		/* idle while TX is off: spin without touching any counter */
		if (!g_tx_on)
			continue;

		st->loop_total++;
		st->loop_work++;

		/* refresh each packet's random 4-tuple (src/dst IP + ports),
		 * hash it to a queue in this sender's own block, and gather it
		 * into that queue's bucket. A full bucket flushes as a burst
		 * immediately; the sender reuses its mbufs, so it cannot
		 * accumulate across rounds — flush every bucket at the end of
		 * each round. */
		for (uint32_t i = 0; i < n; i++) {
			fill_packet(burst[i]);
			uint32_t q = sa->q0 + hash4_tuple(burst[i]) % sa->nq_own;
			bucket_add(b, q, burst[i], 0, sa->port_id, st, 0);
		}
		bucket_flush_all(b, sa->port_id, st, g_nb_q, 0);
	}

	/* flush whatever is still gathered, then free the reused mbufs */
	bucket_flush_all(b, sa->port_id, st, g_nb_q, 0);
	for (uint32_t i = 0; i < n; i++)
		rte_pktmbuf_free(burst[i]);
	return 0;
}

/* ---- forward-mode 5-tuple key + hash ----
 * The key is the raw network-order 5-tuple (src/dst addr + src/dst port +
 * proto), packed with no padding; non-IP traffic keys on the MACs +
 * ethertype instead. The hash algorithm is selectable via --hash. */
static void
build_key(struct rte_mbuf *m, uint8_t key[40], uint32_t *len)
{
	struct rte_ether_hdr *eth = rte_pktmbuf_mtod(m, struct rte_ether_hdr *);
	uint16_t etype = rte_be_to_cpu_16(eth->ether_type);
	uint8_t *k = key;

	if (etype == RTE_ETHER_TYPE_IPV4) {
		struct rte_ipv4_hdr *ip = (struct rte_ipv4_hdr *)(eth + 1);
		uint8_t proto = ip->next_proto_id;
		memcpy(k, &ip->src_addr, 4); k += 4;
		memcpy(k, &ip->dst_addr, 4); k += 4;
		if (proto == IPPROTO_TCP || proto == IPPROTO_UDP) {
			/* TCP and UDP both start with src_port, dst_port */
			const uint8_t *l4 = (const uint8_t *)ip +
					    (ip->version_ihl & 0xf) * 4;
			memcpy(k, l4, 4); k += 4;
		}
		*k++ = proto;
	} else if (etype == RTE_ETHER_TYPE_IPV6) {
		struct rte_ipv6_hdr *ip6 = (struct rte_ipv6_hdr *)(eth + 1);
		memcpy(k, &ip6->src_addr, 16); k += 16;
		memcpy(k, &ip6->dst_addr, 16); k += 16;
		if (ip6->proto == IPPROTO_TCP || ip6->proto == IPPROTO_UDP) {
			const uint8_t *l4 = (const uint8_t *)(ip6 + 1);
			memcpy(k, l4, 4); k += 4;
		}
		*k++ = ip6->proto;
	} else {
		/* ARP / VLAN / anything else: hash the MACs + ethertype */
		memcpy(k, &eth->src_addr, 6); k += 6;
		memcpy(k, &eth->dst_addr, 6); k += 6;
		memcpy(k, &etype, 2); k += 2;
	}
	*len = k - key;
}

/* XOR-fold the key into a 32-bit hash. */
static uint32_t
xor_fold(const uint8_t *key, uint32_t len)
{
	uint32_t h = 0, i = 0, tail = 0;

	for (; i + 4 <= len; i += 4) {
		uint32_t w;
		memcpy(&w, key + i, 4);
		h ^= w;
	}
	for (; i < len; i++)
		tail = (tail << 8) | key[i];
	return h ^ tail;
}

/* Default DPDK RSS key (40 bytes, canonical byte order). rte_softrss()
 * consumes the key in this byte order directly, and this value matches the
 * hardware RSS default, so --hash=rss spreads flows the same way a NIC does. */
static const uint8_t rss_default_key[40] = {
	0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2,
	0x41, 0x67, 0x25, 0x3d, 0x43, 0xa3, 0x8f, 0xb0,
	0xd0, 0xca, 0x2b, 0xcb, 0xae, 0x7b, 0x30, 0xb4,
	0x77, 0xcb, 0x2d, 0xa3, 0x80, 0x30, 0xf2, 0x0c,
	0x6a, 0x42, 0xb7, 0x3b, 0xbe, 0xac, 0x01, 0xfa,
};

/* Toeplitz RSS hash of the packet's 3/4-tuple (src/dst addr + src/dst port)
 * via DPDK rte_softrss(). Addresses and ports are converted to host byte
 * order, as rte_softrss() requires. Non-IP traffic falls back to a CRC of the
 * MACs + ethertype. */
static uint32_t
rss_hash(struct rte_mbuf *m)
{
	struct rte_ether_hdr *eth = rte_pktmbuf_mtod(m, struct rte_ether_hdr *);
	uint16_t etype = rte_be_to_cpu_16(eth->ether_type);
	union rte_thash_tuple t;

	memset(&t, 0, sizeof(t));

	if (etype == RTE_ETHER_TYPE_IPV4) {
		struct rte_ipv4_hdr *ip = (struct rte_ipv4_hdr *)(eth + 1);
		t.v4.src_addr = rte_be_to_cpu_32(ip->src_addr);
		t.v4.dst_addr = rte_be_to_cpu_32(ip->dst_addr);
		if (ip->next_proto_id == IPPROTO_TCP ||
		    ip->next_proto_id == IPPROTO_UDP) {
			/* TCP and UDP both start with src_port, dst_port */
			const rte_be16_t *ports =
				(const rte_be16_t *)((const uint8_t *)ip +
					(ip->version_ihl & 0xf) * 4);
			t.v4.sport = rte_be_to_cpu_16(ports[0]);
			t.v4.dport = rte_be_to_cpu_16(ports[1]);
			return rte_softrss((uint32_t *)&t, RTE_THASH_V4_L4_LEN,
					   rss_default_key);
		}
		return rte_softrss((uint32_t *)&t, RTE_THASH_V4_L3_LEN,
				   rss_default_key);
	}

	if (etype == RTE_ETHER_TYPE_IPV6) {
		struct rte_ipv6_hdr *ip6 = (struct rte_ipv6_hdr *)(eth + 1);
		rte_thash_load_v6_addrs(ip6, &t);
		if (ip6->proto == IPPROTO_TCP || ip6->proto == IPPROTO_UDP) {
			const rte_be16_t *ports = (const rte_be16_t *)(ip6 + 1);
			t.v6.sport = rte_be_to_cpu_16(ports[0]);
			t.v6.dport = rte_be_to_cpu_16(ports[1]);
			return rte_softrss((uint32_t *)&t, RTE_THASH_V6_L4_LEN,
					   rss_default_key);
		}
		return rte_softrss((uint32_t *)&t, RTE_THASH_V6_L3_LEN,
				   rss_default_key);
	}

	/* ARP / VLAN / anything else: hash the MACs + ethertype */
	uint8_t key[14];
	memcpy(key,     &eth->src_addr, 6);
	memcpy(key + 6, &eth->dst_addr, 6);
	memcpy(key + 12, &etype, 2);
	return rte_hash_crc(key, sizeof(key), 0);
}

static uint32_t
hash5_tuple(struct rte_mbuf *m)
{
	/* rss hashes the tuple directly, no byte key needed */
	if (g_cfg.hash == UB_PKTGEN_HASH_RSS)
		return rss_hash(m);

	uint8_t key[40];
	uint32_t len;

	build_key(m, key, &len);

	switch (g_cfg.hash) {
	case UB_PKTGEN_HASH_CRC:
		return rte_hash_crc(key, len, 0);
	case UB_PKTGEN_HASH_JHASH:
		return rte_jhash(key, len, 0xdeadbeef);
	case UB_PKTGEN_HASH_XOR:
	default:
		return xor_fold(key, len);
	}
}

/* 4-tuple hash for the generated pktgen frames (always IPv4/UDP): src IP
 * + dst IP + src port + dst port. Picks the ub TX queue per packet so a
 * given flow stays pinned to one queue while uniform random 4-tuples
 * spread evenly across all queues. */
static uint32_t
hash4_tuple(struct rte_mbuf *m)
{
	/* rss hashes the tuple directly, no byte key needed */
	if (g_cfg.hash == UB_PKTGEN_HASH_RSS)
		return rss_hash(m);

	struct rte_ether_hdr *eth = rte_pktmbuf_mtod(m, struct rte_ether_hdr *);
	struct rte_ipv4_hdr *ip = (struct rte_ipv4_hdr *)(eth + 1);
	/* TCP and UDP both put src_port, dst_port first in the L4 header */
	const uint8_t *l4 = (const uint8_t *)ip +
			    (ip->version_ihl & 0xf) * 4;
	uint8_t key[12];

	memcpy(key,     &ip->src_addr, 4);
	memcpy(key + 4, &ip->dst_addr, 4);
	memcpy(key + 8, l4, 4);      /* src_port + dst_port */

	switch (g_cfg.hash) {
	case UB_PKTGEN_HASH_CRC:
		return rte_hash_crc(key, sizeof(key), 0);
	case UB_PKTGEN_HASH_JHASH:
		return rte_jhash(key, sizeof(key), 0xdeadbeef);
	case UB_PKTGEN_HASH_XOR:
	default:
		return xor_fold(key, sizeof(key));
	}
}

/* source/destination IPv4 (host order) of a packet; -1 if not IPv4 */
static int
pkt_ip4_addrs(struct rte_mbuf *m, uint32_t *sip, uint32_t *dip)
{
	struct rte_ether_hdr *eth = rte_pktmbuf_mtod(m, struct rte_ether_hdr *);

	if (rte_be_to_cpu_16(eth->ether_type) != RTE_ETHER_TYPE_IPV4)
		return -1;
	struct rte_ipv4_hdr *ip = (struct rte_ipv4_hdr *)(eth + 1);

	*sip = rte_be_to_cpu_32(ip->src_addr);
	*dip = rte_be_to_cpu_32(ip->dst_addr);
	return 0;
}

/* ---- forwarder: RX real frames from one physical NIC queue and forward
 * them into the ub mesh. One forwarder polls one (port, rxq) pair.
 *
 * The forwarding mode is fixed at startup by g_lookup_mode:
 *
 *  - hash (default): hash each packet's 5-tuple into the forwarder's own
 *    GLOBAL queue block [q0, q0+nq_own) and TX it.
 *  - lookup (--table=<file>): look the source/destination IPv4 up in the
 *    LPM tables (src rules first, dst rules fallback) to get a provider
 *    node pi, then hash the flow into the forwarder's own queue block on
 *    pi (miss -> drop + count).
 *
 * The forwarder is the sole allocator of every queue in its blocks, so the
 * ub_ring one-sender-per-queue contract holds in both modes. ---- */
int
forwarder(void *a)
{
	struct forwarder_arg *fa = a;
	struct rte_mbuf *burst[UB_PKTGEN_MAX_BURST];
	unsigned int lcore = rte_lcore_id();
	struct ub_pktgen_lcore_stats *st = &g_ls[lcore];
	struct tx_bucket *b = &g_buckets[lcore];
	uint32_t round = 0;

	while (g_running) {
		/* idle while TX is off: spin without touching any counter */
		if (!g_tx_on)
			continue;

		st->loop_total++;

		uint16_t n = rte_eth_rx_burst(fa->rx_port, fa->rx_q,
					      burst, UB_PKTGEN_MAX_BURST);
		if (n == 0)
			continue;
		st->loop_work++;
		st->rx_pkts += n;
		st->rx_pkts_q[fa->rx_idx] += n;
		st->rx_burst_sizes[n]++;   /* non-empty RX burst (n >= 1) */
		round++;

		if (!g_lookup_mode) {
			/* ---- hash mode: 5-tuple hash ----
			 * A forwarder owning a single ub TX queue feeds it
			 * directly with the whole RX burst — the ub PMD encodes
			 * + enqueues the burst as one unit — and frees the mbufs
			 * right after (the PMD only memcpy-copies them). With
			 * several owned queues, hash each packet into its own
			 * block and gather it into that queue's bucket. */
			if (fa->nq_own == 1) {
				uint16_t s = rte_eth_tx_burst(fa->tx_port,
							      (uint16_t)fa->q0,
							      burst, n);
				st->tx_pkts += s;
				st->tx_pkts_q[fa->q0] += s;
				st->tx_drop_q[fa->q0] += n - s;
				for (uint16_t i = 0; i < s; i++)
					st->tx_bytes += burst[i]->pkt_len;
				for (uint16_t i = 0; i < n; i++)
					rte_pktmbuf_free(burst[i]);
			} else {
				for (uint16_t i = 0; i < n; i++) {
					uint32_t q = fa->q0 +
						hash5_tuple(burst[i]) % fa->nq_own;
					bucket_add(b, q, burst[i], round,
						   fa->tx_port, st, 1);
				}
				bucket_flush_stale(b, round, fa->tx_port, st,
						   fa->q0, fa->nq_own, 1);
			}
			continue;
		}

		/* ---- lookup mode: src/dst IPv4 -> provider node ----
		 * src LPM has priority, dst LPM is the fallback; the table
		 * is fixed at startup, so every burst reads the same
		 * immutable LPMs */
		for (uint16_t i = 0; i < n; i++) {
			uint32_t sip, dip, pi;

			if (pkt_ip4_addrs(burst[i], &sip, &dip) != 0 ||
			    fwd_table_lookup(sip, dip, &pi) != 0) {
				st->tbl_miss++;
				rte_pktmbuf_free(burst[i]);
				continue;
			}
			st->tbl_hits++;
			if (sip < 0x80000000u)
				st->cls_src_lo++;
			else
				st->cls_src_hi++;

			uint32_t q = fa->qbase[pi] +
				     hash5_tuple(burst[i]) % fa->nqown[pi];
			bucket_add(b, q, burst[i], round, fa->tx_port, st, 1);
		}

		bucket_flush_stale(b, round, fa->tx_port, st, 0, g_nb_q, 1);
	}

	/* teardown: flush any still-gathered buckets */
	bucket_flush_all(b, fa->tx_port, st, g_nb_q, 1);
	return 0;
}
