/* SPDX-License-Identifier: BSD-3-Clause
 * ub_ring_sink — provider-side init, RX workers and the drain/printer lcore.
 */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>

#include <rte_eal.h>
#include <rte_cycles.h>
#include <rte_errno.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_ethdev.h>

#include <rte_ub_ring.h>
#include <rte_eth_ub_ring.h>

#include "ub_ring_sink.h"

#define UB_SINK_RX_POOL "ub_sink_rx"

/* ---- global state ---- */
struct ub_sink_cfg g_cfg;
volatile sig_atomic_t g_running = 1;
volatile sig_atomic_t g_rx_on = 0;
volatile sig_atomic_t g_consume_on = 0;
volatile uint64_t g_consume_pps = UB_SINK_CONSUME_PPS_DEF;
struct ub_sink_queue_stats g_qst[UB_RING_MAX_QUEUES];
struct rte_ub_ring_handle *g_ub;
int g_port_id = -1;

static struct rte_mempool *g_rx_mp;

/* qstats rate baseline ("since last qstats"), shared with clear */
static uint64_t g_qr_prev[UB_RING_MAX_QUEUES];
static uint64_t g_qr_prev_tsc;

/* ---- ub_ring (provider role) init + ethdev attach/start ---- */
int
ub_sink_init(void)
{
	const char *pn[UB_RING_MAX_NODES];
	const char *un[UB_RING_MAX_NODES];

	for (uint32_t i = 0; i < g_cfg.nb_providers; i++)
		pn[i] = g_cfg.providers[i];
	for (uint32_t i = 0; i < g_cfg.nb_users; i++)
		un[i] = g_cfg.users[i];

	/* Provider cfg: common geometry + this provider's shm/chunk fields.
	 * rx_ring_count = nb_queues (this provider's receive queues, one
	 * worker each). request/response rings are full-mesh slots in every
	 * shm, so their depths are required even though the provider only
	 * writes the user's request rings. */
	struct rte_ub_ring_provider_cfg pc;
	memset(&pc, 0, sizeof pc);
	pc.provider_nodes = pn;
	pc.nb_providers = g_cfg.nb_providers;
	pc.user_nodes = un;
	pc.nb_users = g_cfg.nb_users;
	pc.region = g_cfg.region;
	pc.shm_prefix = g_cfg.prefix;
	pc.rx_ring_count = g_cfg.nb_queues;
	pc.rx_ring_depth = UB_SINK_RX_RING_DEPTH;
	pc.req_ring_esize = 8;   /* packed {pi, offset} return elements */
	pc.req_ring_depth = 1024;
	pc.resp_ring_esize = 8;
	pc.resp_ring_depth = 1024;
	pc.socket_id = g_cfg.socket_id;
	pc.numa_id = g_cfg.numa_id;
	/* user rx mbuf size = sizeof(rte_mbuf) + priv + data room; ub_pktgen
	 * creates its TX pool with data_room = RTE_MBUF_DEFAULT_BUF_SIZE and
	 * priv_size = 0. ub_dsm adds its chunk header/alignment internally. */
	pc.chunk_elt_size = (uint32_t)sizeof(struct rte_mbuf) +
		RTE_MBUF_DEFAULT_BUF_SIZE;
	pc.nb_chunks = UB_SINK_NB_CHUNKS;
	pc.data_shared_ratio = g_cfg.shared_ratio;
	pc.data_share_level = g_cfg.share_level;

	g_ub = rte_ub_ring_provider_init(&pc);
	if (!g_ub) {
		fprintf(stderr, "rte_ub_ring_provider_init FAILED: "
			"rte_errno=%d (%s) — is the user node up?\n",
			rte_errno, rte_strerror(rte_errno));
		return -1;
	}

	g_port_id = rte_eth_ub_ring_attach("ub_ring_sink_eth", g_ub);
	if (g_port_id < 0) {
		fprintf(stderr, "rte_eth_ub_ring_attach FAILED: "
			"rte_errno=%d (%s)\n", rte_errno, rte_strerror(rte_errno));
		goto err_ub;
	}

	struct rte_eth_conf conf = {
		.rxmode = { .max_lro_pkt_size = RTE_ETHER_MAX_LEN },
	};
	/* provider side is RX-only: no TX queues. */
	if (rte_eth_dev_configure(g_port_id, (uint16_t)g_cfg.nb_queues, 0,
				  &conf) < 0) {
		fprintf(stderr, "rte_eth_dev_configure FAILED: "
			"rte_errno=%d (%s)\n", rte_errno, rte_strerror(rte_errno));
		goto err_port;
	}

	/* RX copy path for buffers owned by a remote provider. The pool
	 * geometry must match the advertised chunk_elt_size:
	 * sizeof(rte_mbuf) + priv_size + data_room_size. */
	int sid = rte_eth_dev_socket_id(g_port_id);
	if (sid < 0)
		sid = (int)rte_socket_id();
	uint32_t nb_mbufs = g_cfg.nb_queues * 2048;
	if (nb_mbufs < 4096)
		nb_mbufs = 4096;
	g_rx_mp = rte_pktmbuf_pool_create(UB_SINK_RX_POOL, nb_mbufs, 256, 0,
					  RTE_MBUF_DEFAULT_BUF_SIZE, sid);
	if (!g_rx_mp) {
		fprintf(stderr, "rx mempool creation FAILED: "
			"rte_errno=%d (%s)\n", rte_errno, rte_strerror(rte_errno));
		goto err_port;
	}

	for (uint32_t q = 0; q < g_cfg.nb_queues; q++) {
		if (rte_eth_rx_queue_setup(g_port_id, (uint16_t)q,
					   UB_SINK_NB_RX_DESC, (int)sid, NULL,
					   g_rx_mp) < 0) {
			fprintf(stderr, "rx_queue_setup(%u) FAILED: "
				"rte_errno=%d (%s)\n", q, rte_errno,
				rte_strerror(rte_errno));
			goto err_mp;
		}
	}

	if (rte_eth_dev_start(g_port_id) < 0) {
		fprintf(stderr, "rte_eth_dev_start FAILED: "
			"rte_errno=%d (%s)\n", rte_errno, rte_strerror(rte_errno));
		goto err_mp;
	}

	return 0;

err_mp:
	rte_mempool_free(g_rx_mp);
	g_rx_mp = NULL;
err_port:
	rte_eth_dev_close(g_port_id);
	g_port_id = -1;
err_ub:
	rte_ub_ring_fini(g_ub);
	g_ub = NULL;
	return -1;
}

void
ub_sink_cleanup(void)
{
	if (g_port_id >= 0) {
		rte_eth_dev_stop(g_port_id);
		rte_eth_dev_close(g_port_id);
		g_port_id = -1;
	}
	if (g_rx_mp) {
		rte_mempool_free(g_rx_mp);
		g_rx_mp = NULL;
	}
	if (g_ub) {
		rte_ub_ring_fini(g_ub);
		g_ub = NULL;
	}
}

/* ---- statistics ---- */

static void
raw_totals(uint64_t *pkts, uint64_t *bytes)
{
	uint64_t p = 0, b = 0;

	for (uint32_t q = 0; q < g_cfg.nb_queues; q++) {
		p += g_qst[q].rx_pkts;
		b += g_qst[q].rx_bytes;
	}
	*pkts = p;
	*bytes = b;
}

void
ub_sink_get_stats(uint64_t *pkts, uint64_t *bytes)
{
	raw_totals(pkts, bytes);
}

void
ub_sink_reset_counters(void)
{
	memset(g_qst, 0, sizeof(g_qst));
	memset(g_qr_prev, 0, sizeof(g_qr_prev));
	g_qr_prev_tsc = 0;
}

void
ub_sink_dump_qstats(void)
{
	uint64_t total = 0, now = rte_rdtsc();
	double secs = g_qr_prev_tsc ?
		(double)(now - g_qr_prev_tsc) / rte_get_tsc_hz() : 0.0;
	uint32_t nbq = g_cfg.nb_queues;

	for (uint32_t q = 0; q < nbq; q++)
		total += g_qst[q].rx_pkts;

	printf("\nPer-queue RX (%u queues):\n", nbq);
	printf("  queue        pkts        bytes    share      Mpps   busy%%\n");
	for (uint32_t q = 0; q < nbq; q++) {
		struct ub_sink_queue_stats *st = &g_qst[q];
		double pct = total ? 100.0 * (double)st->rx_pkts / (double)total
				   : 0.0;
		double mpps = secs > 0.0 ?
			(double)(st->rx_pkts - g_qr_prev[q]) / secs / 1e6 : 0.0;
		double busy = st->loop_total ?
			100.0 * (double)st->loop_work / (double)st->loop_total
			: 0.0;

		printf("  %5u %11" PRIu64 " %12" PRIu64 "  (%5.2f%%) %9.2f %6.2f\n",
		       q, st->rx_pkts, st->rx_bytes, pct, mpps, busy);
		g_qr_prev[q] = st->rx_pkts;
	}
	g_qr_prev_tsc = now;
	printf("  total %11" PRIu64 "\n", total);

	/* ub port counters: imissed / rx_nombuf show ring or mempool starve */
	struct rte_eth_stats es;
	if (rte_eth_stats_get(g_port_id, &es) == 0)
		printf("\nub port %d: ipackets=%" PRIu64 " ibytes=%" PRIu64
		       " imissed=%" PRIu64 " rx_nombuf=%" PRIu64
		       " ierrors=%" PRIu64 "\n",
		       g_port_id, es.ipackets, es.ibytes, es.imissed,
		       es.rx_nombuf, es.ierrors);

	struct rte_mempool *mp = rte_mempool_lookup(UB_SINK_RX_POOL);
	if (mp)
		printf("mempool %s: avail=%u in_use=%u size=%u\n",
		       UB_SINK_RX_POOL, rte_mempool_avail_count(mp),
		       rte_mempool_in_use_count(mp), mp->size);
}

/* ---- workers ---- */

/* One RX worker per provider queue: poll, account, free (drop) every
 * mbuf. The freed buffers land in the PMD's dummy pool caches; the drain
 * lcore returns their overflow to the user's request ring.
 *
 * In consume mode (g_consume_on) a per-queue token bucket caps the pull
 * rate to g_consume_pps, so the ring drains slowly and back-pressures the
 * user instead of being emptied at full speed. Packets are still freed. */
int
rx_worker(void *arg)
{
	uint32_t qid = (uint32_t)(uintptr_t)arg;
	struct ub_sink_queue_stats *st;
	struct rte_mbuf *pkts[UB_SINK_MAX_BURST];
	uint64_t hz = rte_get_tsc_hz();
	uint64_t tokens = 0;   /* whole packets we may still pull */
	uint64_t frac = 0;     /* sub-token credit (cycle*pps units, < hz) */
	uint64_t last = rte_rdtsc();

	if (qid >= g_cfg.nb_queues)
		return 0;
	st = &g_qst[qid];

	while (g_running) {
		st->loop_total++;
		/* stopped: do not pull from the ring, just idle */
		if (!g_rx_on) {
			rte_delay_us_sleep(1000);
			last = rte_rdtsc();  /* no credit accrues while idle */
			continue;
		}

		int consume = g_consume_on;
		uint16_t want = (uint16_t)g_cfg.burst;

		if (consume) {
			uint64_t rate = g_consume_pps;
			uint64_t now = rte_rdtsc();
			uint64_t dt = now - last;

			last = now;
			/* clamp elapsed to 1s so a long pause cannot overflow
			 * dt * rate; the bucket cap below bounds any catch-up */
			if (dt > hz)
				dt = hz;
			frac += dt * rate;
			tokens += frac / hz;
			frac %= hz;

			/* cap credit at ~1ms (>= one burst) so an idle worker
			 * cannot hoard a large burst, yet short sleeps between
			 * polls never lose tokens */
			uint64_t cap = rate / 1000;
			if (cap < UB_SINK_MAX_BURST)
				cap = UB_SINK_MAX_BURST;
			if (tokens > cap)
				tokens = cap;

			if (tokens == 0) {
				rte_delay_us_sleep(100);
				continue;
			}
			if (tokens < want)
				want = (uint16_t)tokens;
		}

		uint16_t n = rte_eth_rx_burst(g_port_id, (uint16_t)qid, pkts,
					      want);
		if (n == 0)
			continue;

		if (consume)
			tokens -= n;

		st->loop_work++;
		uint64_t bytes = 0;

		for (uint16_t i = 0; i < n; i++) {
			bytes += pkts[i]->pkt_len;
			rte_pktmbuf_free(pkts[i]);   /* drop */
		}
		st->rx_pkts += n;
		st->rx_bytes += bytes;
	}

	return 0;
}

/* Drain lcore: keeps freed buffers flowing back to the user's request ring.
 * Statistics are printed on demand from the command line (stats / qstats). */
int
drain_worker(void *arg)
{
	int pid = *(int *)arg;

	while (g_running)
		rte_eth_ub_ring_drain(pid);

	return 0;
}
