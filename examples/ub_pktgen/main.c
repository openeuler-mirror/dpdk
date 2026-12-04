/* SPDX-License-Identifier: BSD-3-Clause
 * ub_pktgen — packet source sent over UB ring, in one of two modes:
 *   1. pktgen (default): generate random eth+ipv4+udp frames.
 *   2. forward: with one or more `-a <pci>` bound to real NICs, RX from
 *      every probed NIC and forward the frames into the ub mesh.
 *
 * The forwarding mode is fixed at startup; the default is plain 5-tuple hash:
 *   - hash (default): each packet's 5-tuple is hashed into one of the
 *     forwarder's exclusively owned ub TX queues and sent, no lookup.
 *   - lookup: enabled by --table=<file>. Each packet's source and destination
 *     IPv4 are looked up in two LPM tables (src rules first, dst rules as
 *     fallback) to pick the target provider node; the forwarder then hashes
 *     the flow into one of its exclusively owned ub TX queues on that node,
 *     and the ub_ring mesh delivers it cross-node.
 *     Every forwarder owns a non-empty queue block on EVERY provider, so the
 *     number of forwarders is capped by the smallest provider's ub queue
 *     count (logged at startup). Lookups that miss are dropped.
 *     The rule set is fixed at startup; there is no runtime reload.
 *
 * Role: user (client) side, sending to providers running demo2/server.c.
 * The first (main) lcore is the control core: it never forwards, it only
 * runs the interactive command line. Remaining lcores are workers:
 *   --f flush lcores + 1 collect lcore + N forwarders.
 *
 * Run: ./ub_pktgen --no-huge -l 1-5 [--minlen=64] [--maxlen=1500] \
 *          [--burst=32] [--providers=master] [--region=region1] \
 *          [--prefix=ubring] [--hash=rss|xor|crc|jhash] [--f=N] \
 *          [-a 0000:xx:xx.x]... [--table=<file>]
 *      lcore layout: first lcore = control (command line), then --f flush
 *      lcores, then 1 collect lcore, all remaining lcores are senders
 *      (pktgen mode) or forwarders (forward mode).
 *      minlen  = min total frame length in bytes (default 64)
 *      maxlen  = max total frame length in bytes (default 1500)
 *      burst   = TX burst size (<= 32)
 *      the single user node is always this host's hostname (validated)
 *      -a <pci> enables forward mode (RX real NIC -> ub mesh); repeat it
 *      to forward several NICs at once (each -a probes one device)
 *      --table=<file> enables LPM lookup forwarding at startup; without it,
 *      frames are forwarded by 5-tuple hash and no table is consulted
 *      --hash  = intra-block flow hash: rss (default) | xor | crc | jhash
 *
 * Interactive commands: start / stop / stats / qstats / clear / quit / help
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdint.h>
#include <unistd.h>

#include <rte_eal.h>
#include <rte_launch.h>
#include <rte_cycles.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_ethdev.h>
#include <rte_ether.h>

#include <cmdline_rdline.h>
#include <cmdline_parse.h>
#include <cmdline_socket.h>
#include <cmdline.h>

#include "ub_pktgen.h"
#include "fwd_table.h"
#include "commands.h"

static void on_sigint(int sig)
{
	(void)sig;
	/* stop the workers; the cmdline loop exits via "quit" (or Ctrl-D) */
	g_tx_on = 0;
	g_running = 0;
}

/* parse "--opt=N" and strip it from argv BEFORE rte_eal_init, so EAL's
 * getopt never sees it (would fail with "unrecognized option") */
static uint32_t
app_opt_uint(int *argc, char **argv, const char *opt, uint32_t def)
{
	size_t l = strlen(opt);
	for (int i = 1; i < *argc; i++) {
		if (strncmp(argv[i], opt, l) == 0 && argv[i][l] == '=') {
			char *end = NULL;
			unsigned long v = strtoul(argv[i] + l + 1, &end, 0);
			for (int j = i; j < *argc - 1; j++)
				argv[j] = argv[j + 1];
			(*argc)--;
			if (end && *end == '\0')
				return (uint32_t)v;
		}
	}
	return def;
}

/* parse "--opt=val" into out (sz bytes) and strip it from argv.
 * Returns 1 if found, 0 otherwise (out untouched). */
static int
app_opt_str(int *argc, char **argv, const char *opt, char *out, size_t sz)
{
	size_t l = strlen(opt);
	for (int i = 1; i < *argc; i++) {
		if (strncmp(argv[i], opt, l) == 0 && argv[i][l] == '=') {
			const char *v = argv[i] + l + 1;
			strncpy(out, v, sz - 1);
			out[sz - 1] = '\0';
			for (int j = i; j < *argc - 1; j++)
				argv[j] = argv[j + 1];
			(*argc)--;
			return 1;
		}
	}
	return 0;
}

/* split a "a|b|c" node list into nodes[][], set *n to the count */
static void
parse_nodes(char *in, char nodes[][UB_PKTGEN_NAME_MAX], uint32_t *n)
{
	char *tok;

	*n = 0;
	for (tok = strtok(in, "|"); tok && *n < UB_RING_MAX_NODES;
	     tok = strtok(NULL, "|")) {
		strncpy(nodes[*n], tok, UB_PKTGEN_NAME_MAX - 1);
		nodes[*n][UB_PKTGEN_NAME_MAX - 1] = '\0';
		(*n)++;
	}
}

int
main(int argc, char **argv)
{
	/* defaults */
	strncpy(g_cfg.region, "region1", sizeof(g_cfg.region) - 1);
	strncpy(g_cfg.prefix, "ubring", sizeof(g_cfg.prefix) - 1);
	strncpy(g_cfg.providers[0], "master", UB_PKTGEN_NAME_MAX - 1);
	g_cfg.nb_providers = 1;
	{
		char self[UB_PKTGEN_NAME_MAX];
		if (gethostname(self, sizeof(self)) == 0) {
			strncpy(g_cfg.users[0], self, UB_PKTGEN_NAME_MAX - 1);
			g_cfg.users[0][UB_PKTGEN_NAME_MAX - 1] = '\0';
		} else {
			strncpy(g_cfg.users[0], "worker1", UB_PKTGEN_NAME_MAX - 1);
		}
	}
	g_cfg.nb_users = 1;
	g_cfg.min_frame = UB_PKTGEN_MIN_FRAME;
	g_cfg.max_frame = UB_PKTGEN_MAX_FRAME;
	g_cfg.burst = UB_PKTGEN_MAX_BURST;
	g_cfg.hash = UB_PKTGEN_HASH_RSS;
	g_cfg.nb_flush = 1;

	/* forward table path: only a configured table switches forwarding from
	 * the default 5-tuple hash to LPM lookup mode */
	char table_file[512] = "";

	/* parse app options (before EAL) */
	g_cfg.min_frame = app_opt_uint(&argc, argv, "--minlen",
				       g_cfg.min_frame);
	g_cfg.max_frame = app_opt_uint(&argc, argv, "--maxlen",
				       g_cfg.max_frame);
	g_cfg.burst = app_opt_uint(&argc, argv, "--burst", g_cfg.burst);
	g_cfg.nb_flush = app_opt_uint(&argc, argv, "--f", g_cfg.nb_flush);
	{
		char ht[16];
		if (app_opt_str(&argc, argv, "--hash", ht, sizeof(ht))) {
			if (strcmp(ht, "rss") == 0)
				g_cfg.hash = UB_PKTGEN_HASH_RSS;
			else if (strcmp(ht, "xor") == 0)
				g_cfg.hash = UB_PKTGEN_HASH_XOR;
			else if (strcmp(ht, "crc") == 0)
				g_cfg.hash = UB_PKTGEN_HASH_CRC;
			else if (strcmp(ht, "jhash") == 0)
				g_cfg.hash = UB_PKTGEN_HASH_JHASH;
			else {
				fprintf(stderr, "bad --hash (rss|xor|crc|jhash)\n");
				return 1;
			}
		}
	}
	app_opt_str(&argc, argv, "--region", g_cfg.region, sizeof(g_cfg.region));
	app_opt_str(&argc, argv, "--prefix", g_cfg.prefix, sizeof(g_cfg.prefix));
	app_opt_str(&argc, argv, "--table", table_file, sizeof(table_file));

	char tmp[2048];
	if (app_opt_str(&argc, argv, "--providers", tmp, sizeof(tmp)))
		parse_nodes(tmp, g_cfg.providers, &g_cfg.nb_providers);
	if (app_opt_str(&argc, argv, "--users", tmp, sizeof(tmp)))
		parse_nodes(tmp, g_cfg.users, &g_cfg.nb_users);

	/* validate */
	{
		char self[UB_PKTGEN_NAME_MAX];
		if (gethostname(self, sizeof(self)) != 0) {
			fprintf(stderr, "gethostname() failed\n");
			return 1;
		}
		if (g_cfg.nb_users != 1 || strcmp(g_cfg.users[0], self) != 0) {
			fprintf(stderr,
				"user node must be this host's hostname exactly once "
				"(nb_users=%u, users[0]='%s', host='%s')\n",
				g_cfg.nb_users, g_cfg.users[0], self);
			return 1;
		}
	}
	if (g_cfg.burst < 1 || g_cfg.burst > UB_PKTGEN_MAX_BURST) {
		fprintf(stderr, "bad --burst (1..%u)\n", UB_PKTGEN_MAX_BURST);
		return 1;
	}
	if (g_cfg.nb_flush < 1) {
		fprintf(stderr, "bad --f (>= 1)\n");
		return 1;
	}
	if (g_cfg.min_frame < UB_PKTGEN_HDR_LEN + 1 ||
	    g_cfg.max_frame < g_cfg.min_frame ||
	    g_cfg.max_frame > RTE_MBUF_DEFAULT_BUF_SIZE - RTE_PKTMBUF_HEADROOM) {
		fprintf(stderr, "bad --minlen/--maxlen (frame %u..%u)\n",
			UB_PKTGEN_HDR_LEN + 1,
			RTE_MBUF_DEFAULT_BUF_SIZE - RTE_PKTMBUF_HEADROOM);
		return 1;
	}

	int ret = rte_eal_init(argc, argv);
	if (ret < 0) {
		fprintf(stderr, "EAL init failed\n");
		return 1;
	}
	signal(SIGINT, on_sigint);
	signal(SIGTERM, on_sigint);

	/* worker lcore list: everything except the main (control) lcore */
	unsigned int ml = rte_get_main_lcore();
	unsigned int lc[RTE_MAX_LCORE];
	unsigned int nl = 0;
	for (unsigned int l = 0; l < RTE_MAX_LCORE; l++)
		if (rte_lcore_is_enabled(l) && l != ml)
			lc[nl++] = l;
	/* first --f lcores = flush, next one = collect, all the rest are
	 * senders (pktgen mode) / forwarders (forward mode) */
	g_cfg.nb_senders = nl - g_cfg.nb_flush - 1;

	if (ub_pktgen_init() < 0)
		return 1;

	/* Each ub TX queue has exactly one allocating sender (the per-queue
	 * data rings are MP/SC). In pktgen mode senders are capped at the
	 * queue count; in forward mode the forwarder count is additionally
	 * capped by the smallest provider's queue count (see below), so every
	 * forwarder owns a non-empty queue block on every provider. */
	if (g_nb_fwd_ports == 0 && g_cfg.nb_senders > g_nb_q) {
		printf("ub_pktgen: %u senders > %u ub TX queues, using %u "
		       "(one sender per queue)\n",
		       g_cfg.nb_senders, g_nb_q, g_nb_q);
		g_cfg.nb_senders = g_nb_q;
	}
	if (g_cfg.nb_senders == 0) {
		fprintf(stderr, "no ub TX queue to send on\n");
		ub_pktgen_cleanup();
		return 1;
	}
	if (nl < g_cfg.nb_flush + 2) {
		fprintf(stderr,
			"need >= %u worker lcores (%u flush + collect + "
			">= 1 sender), have %u\n",
			g_cfg.nb_flush + 2, g_cfg.nb_flush, nl);
		ub_pktgen_cleanup();
		return 1;
	}

	/* lookup-forward table: init before workers; the LPM is built once
	 * (below) and stays immutable for the whole run */
	if (fwd_table_init() != 0) {
		fprintf(stderr, "fwd_table init failed\n");
		ub_pktgen_cleanup();
		return 1;
	}

	/* detect physical NICs probed by EAL (one or more -a <pci>): forward
	 * mode forwards real NIC RX -> ub port TX instead of generating packets.
	 * Every probed port other than the ub_ring one is forwarded. */
	g_nb_fwd_ports = 0;
	for (uint16_t p = 0; p < rte_eth_dev_count_avail(); p++) {
		if ((int)p == g_port_id)
			continue;
		if (g_nb_fwd_ports == RTE_MAX_ETHPORTS) {
			fprintf(stderr, "too many physical ports (max %d)\n",
				RTE_MAX_ETHPORTS);
			ub_pktgen_cleanup();
			return 1;
		}
		g_fwd_ports[g_nb_fwd_ports++] = p;
	}

	/* lookup forwarding is opt-in at startup: --table=<file> plus at least
	 * one -a <pci>. Otherwise the app runs hash forwarding and the 'table'
	 * command stays unavailable. */
	if (table_file[0] && g_nb_fwd_ports == 0) {
		printf("ub_pktgen: --table ignored (no physical NIC, "
		       "running in pktgen mode)\n");
		table_file[0] = '\0';
	}
	g_lookup_mode = (g_nb_fwd_ports > 0 && table_file[0] != '\0');
	if (g_lookup_mode && fwd_table_load_file(table_file) != 0) {
		fprintf(stderr, "failed to load forward table '%s'\n", table_file);
		fwd_table_deinit();
		ub_pktgen_cleanup();
		return 1;
	}

	struct rte_mempool *mp = NULL;
	/* per-provider ub TX queue count (forward mode); the smallest one caps
	 * the forwarder count so that every forwarder owns a non-empty queue
	 * block on every provider (no relay needed). */
	uint32_t min_q[UB_RING_MAX_NODES] = {0};

	if (g_lookup_mode) {
		/* collect providers (endpoint indexes) from the mesh. A peer is
		 * a provider iff a queue mapping resolves on it. Done before the
		 * NIC RX queues are sized because the queue counts also cap the
		 * forwarder count. Hash mode needs none of this. */
		uint32_t txq_probe, rxq_probe, qmin = UINT32_MAX;

		g_prov_cnt = 0;
		for (uint32_t n = 0; n < rte_ub_ring_get_nb_nodes(g_ub); n++) {
			uint32_t my_idx = 0;
			uint32_t total = 0;
			char hn[64];

			if (rte_ub_ring_get_node_index(g_ub, &my_idx) == 0 &&
			    n == my_idx)
				continue;            /* skip the user itself */
			if (rte_ub_ring_get_queue_mapping(g_ub, n, 0,
							  &txq_probe,
							  &rxq_probe) != 0)
				continue;
			/* count this provider's queues via the mapping API */
			for (uint32_t sq = 0;
			     rte_ub_ring_get_queue_mapping(g_ub, n, sq,
							   &txq_probe,
							   &rxq_probe) == 0;
			     sq++)
				total = sq + 1;
			rte_ub_ring_get_node_name(g_ub, n, hn, sizeof(hn));
			uint32_t p = g_prov_cnt++;
			min_q[p] = total;
			g_prov_idx[p] = n;
			if (total < qmin)
				qmin = total;
			printf("  provider %u: node '%s', %u ub queue(s)\n",
			       n, hn, total);
		}
		if (g_prov_cnt == 0) {
			fprintf(stderr, "no provider endpoints found\n");
			fwd_table_deinit();
			ub_pktgen_cleanup();
			return 1;
		}

		/* every forwarder must own >= 1 queue on every provider, so the
		 * usable forwarder count is capped by the smallest provider */
		if (g_cfg.nb_senders > qmin) {
			printf("ub_pktgen: smallest provider exposes %u ub queue(s) "
			       "< %u forwarders, using %u forwarder(s) "
			       "(one queue block per forwarder per provider)\n",
			       qmin, g_cfg.nb_senders, qmin);
			g_cfg.nb_senders = qmin;
		}
	}

	if (g_nb_fwd_ports > 0) {
		/* forward mode: configure every physical NIC's RX side */
		uint32_t nrxq_total = 0;
		uint32_t base, rem;

		if (g_cfg.nb_senders < g_nb_fwd_ports) {
			fprintf(stderr, "need >= 1 forwarder lcore per physical "
				"port (%u ports, %u senders)\n",
				g_nb_fwd_ports, g_cfg.nb_senders);
			ub_pktgen_cleanup();
			return 1;
		}
		/* split the forwarder lcores over the ports (even, remainder to
		 * the lower port ids), then clamp by each NIC's queue limit */
		base = g_cfg.nb_senders / g_nb_fwd_ports;
		rem = g_cfg.nb_senders % g_nb_fwd_ports;
		for (uint32_t p = 0; p < g_nb_fwd_ports; p++) {
			struct rte_eth_dev_info di;
			uint32_t nrxq = base + (p < rem);

			memset(&di, 0, sizeof(di));
			/* clamp by the NIC's RX queue limit; when the device
			 * info cannot be obtained, ignore that limit */
			if (rte_eth_dev_info_get(g_fwd_ports[p], &di) == 0 &&
			    nrxq > (uint32_t)di.max_rx_queues)
				nrxq = di.max_rx_queues;
			if (nrxq == 0)
				nrxq = 1;
			g_nb_rxq_port[p] = nrxq;
			nrxq_total += nrxq;
		}
		/* rx_pkts_q[] is sized UB_RING_MAX_QUEUES; the flat queue index
		 * across all ports must fit */
		if (nrxq_total > UB_RING_MAX_QUEUES) {
			fprintf(stderr, "too many hardware RX queues (%u > %u)\n",
				nrxq_total, UB_RING_MAX_QUEUES);
			ub_pktgen_cleanup();
			return 1;
		}
		g_nb_rxq = nrxq_total;
		if (nrxq_total < g_cfg.nb_senders) {
			printf("ub_pktgen: %u forwarders but only %u RX queues, "
			       "using %u (one forwarder per queue)\n",
			       g_cfg.nb_senders, nrxq_total, nrxq_total);
			g_cfg.nb_senders = nrxq_total;
		}

		/* Forward mode: every forwarder lcore allocates (RX refill) and
		 * frees mbufs on this single shared pool. cache_size=0 would push
		 * every mbuf alloc/free straight to the MP/MC ring (one CAS per
		 * mbuf, all lcores contending on one ring). A per-lcore cache
		 * (RTE_MEMPOOL_CACHE_MAX_SIZE) keeps each lcore's mbuf alloc/free
		 * in its own local cache and only touches the ring on cache
		 * refill/flush. The extra cache_size * nrxq headroom covers the
		 * mbufs each lcore's cache can hoard before overflowing. */
		mp = rte_pktmbuf_pool_create("ub_pktgen_rx",
			nrxq_total * (UB_PKTGEN_NB_RX_DESC + RTE_MEMPOOL_CACHE_MAX_SIZE +
				UB_PKTGEN_MAX_BURST),
			RTE_MEMPOOL_CACHE_MAX_SIZE, 0,
			RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
		if (!mp) {
			fprintf(stderr, "rx mempool create failed\n");
			ub_pktgen_cleanup();
			return 1;
		}
		for (uint32_t p = 0; p < g_nb_fwd_ports; p++) {
			int pid = g_fwd_ports[p];
			uint32_t nrxq = g_nb_rxq_port[p];
			struct rte_eth_conf fconf = {
				.rxmode = { .max_lro_pkt_size = RTE_ETHER_MAX_LEN },
			};

			if (nrxq > 1) {
				/* spread traffic over RX queues so every forwarder
				 * of this port feeds */
				fconf.rxmode.mq_mode = RTE_ETH_MQ_RX_RSS;
				fconf.rx_adv_conf.rss_conf.rss_hf =
					RTE_ETH_RSS_IP | RTE_ETH_RSS_UDP | RTE_ETH_RSS_TCP;
			}
			if (rte_eth_dev_configure(pid, (uint16_t)nrxq, 0, &fconf) < 0) {
				fprintf(stderr, "port %d configure failed\n", pid);
				ub_pktgen_cleanup();
				return 1;
			}
			for (uint32_t q = 0; q < nrxq; q++) {
				if (rte_eth_rx_queue_setup(pid, q,
						UB_PKTGEN_NB_RX_DESC,
						rte_eth_dev_socket_id(pid),
						NULL, mp) < 0) {
					fprintf(stderr, "port %d rx queue %u setup failed\n",
						pid, q);
					ub_pktgen_cleanup();
					return 1;
				}
			}
			rte_eth_promiscuous_enable(pid);
			if (rte_eth_dev_start(pid) < 0) {
				fprintf(stderr, "port %d start failed\n", pid);
				ub_pktgen_cleanup();
				return 1;
			}
		}
		printf("\n===== ub_pktgen forward (%u phys port(s) -> ub port %d, "
		       "%u rxq total, %u forwarders) =====\n",
		       g_nb_fwd_ports, g_port_id, nrxq_total, g_cfg.nb_senders);
		for (uint32_t p = 0; p < g_nb_fwd_ports; p++)
			printf("  phys port %d: %u rxq\n", g_fwd_ports[p],
			       g_nb_rxq_port[p]);
	} else {
		printf("\n===== ub_pktgen (%u queues, %u flush, %u senders, frame %u-%uB, "
		       "providers=%u, users=%u) =====\n",
		       g_nb_q, g_cfg.nb_flush, g_cfg.nb_senders, g_cfg.min_frame, g_cfg.max_frame,
		       g_cfg.nb_providers, g_cfg.nb_users);

		/* tx mempool: each sender holds `burst` mbufs for the whole run.
		 * cache_size=0 so senders' one-shot allocations don't strand
		 * objects. */
		mp = rte_pktmbuf_pool_create("ub_pktgen_tx",
			g_cfg.nb_senders * g_cfg.burst, 0, 0,
			RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
		if (!mp) {
			fprintf(stderr, "tx mempool create failed\n");
			ub_pktgen_cleanup();
			return 1;
		}
	}
	printf("commands: start / stop / stats / qstats / clear / quit / help\n\n");

	/* launch workers: --f flush lcores on lc[0..f-1], collect on lc[f],
	 * TX lcores on lc[f+1..] */
	static struct flush_arg farg[RTE_MAX_LCORE];
	uint32_t fbase = g_nb_q / g_cfg.nb_flush;
	uint32_t frem = g_nb_q % g_cfg.nb_flush;
	for (uint32_t i = 0; i < g_cfg.nb_flush; i++) {
		farg[i].q0 = (i < g_nb_q) ? i * fbase + RTE_MIN(i, frem) : 0;
		farg[i].nq_own = (i < g_nb_q) ? fbase + (i < frem) : 0;
		ub_pktgen_set_lcore_role(lc[i], "flush");
		rte_eal_remote_launch(flush_worker, &farg[i], lc[i]);
	}
	ub_pktgen_set_lcore_role(lc[g_cfg.nb_flush], "collect");
	rte_eal_remote_launch(collect_worker, NULL, lc[g_cfg.nb_flush]);

	if (g_nb_fwd_ports > 0) {
		uint32_t lcore0 = g_cfg.nb_flush + 1;   /* first forwarder lcore slot */
		uint32_t s = 0;
		uint32_t rx_idx = 0;

		g_nb_fwd_workers = g_cfg.nb_senders;

		/* ---- default (hash) queue split ----
		 * Two-level split of the ub TX queues: level 1 divides the queues
		 * evenly over the physical ports, level 2 divides a port's share
		 * evenly over that port's forwarders. Every forwarder owns one
		 * contiguous global queue block [q0, q0+nq_own) and hashes each
		 * packet's 5-tuple into it. Splitting globally by forwarder index
		 * instead gives every remainder queue to the lower-numbered ports,
		 * so the first ports own more queues and a block can cross a
		 * provider boundary. Forwarders are numbered in port order: all RX
		 * queues of port 0 first. */
		uint32_t qsplit = g_nb_q / g_nb_fwd_ports;
		uint32_t qrem = g_nb_q % g_nb_fwd_ports;
		uint32_t port_q0 = 0;   /* first ub queue of the current port */

		for (uint32_t p = 0; p < g_nb_fwd_ports; p++) {
			uint32_t port_nq = qsplit + (p < qrem);
			uint32_t f = g_nb_rxq_port[p];
			uint32_t tbase = port_nq / f;
			uint32_t trem = port_nq % f;

			for (uint32_t q = 0; q < f; q++, s++, rx_idx++) {
				struct forwarder_arg *fa = &g_fwd_args[s];

				fa->rx_port = g_fwd_ports[p];
				fa->rx_q = (uint16_t)q;
				fa->rx_idx = rx_idx;
				fa->tx_port = g_port_id;
				fa->q0 = port_q0 + q * tbase + RTE_MIN(q, trem);
				fa->nq_own = tbase + (q < trem);
				ub_pktgen_set_lcore_role(lc[lcore0 + s],
							 "forwarder");
				rte_eal_remote_launch(forwarder, fa,
						      lc[lcore0 + s]);
			}
			port_q0 += port_nq;
		}

		/* ---- lookup-mode queue split ----
		 * Every forwarder owns a contiguous queue block on every provider
		 * node: qbase[pi]..qbase[pi]+nqown[pi]-1. The LPM table resolves
		 * packets to a provider node; the forwarder hashes flows inside its
		 * own block there — preserving ub_ring's one-sender-per-queue
		 * contract. nqown[pi] is always >= 1 because the forwarder count
		 * was capped by the smallest provider's queue count above. */
		if (g_lookup_mode) {
			for (uint32_t p = 0; p < g_prov_cnt; p++) {
				uint32_t pi = g_prov_idx[p];
				uint32_t per_fwd = min_q[p] / g_nb_fwd_workers;
				uint32_t per_rem = min_q[p] % g_nb_fwd_workers;
				uint32_t gq = 0;   /* provider-local sub-queue cursor */

				for (uint32_t f = 0; f < g_nb_fwd_workers; f++) {
					uint32_t own = per_fwd + (f < per_rem);
					uint32_t txq, rxq;

					/* qbase[] is a GLOBAL ub queue id: translate
					 * the provider-local sub-queue cursor through
					 * the mapping API */
					if (rte_ub_ring_get_queue_mapping(g_ub, pi, gq,
									  &txq, &rxq) != 0) {
						fprintf(stderr, "queue mapping failed "
							"(provider %u, sub-queue %u)\n",
							pi, gq);
						ub_pktgen_cleanup();
						return 1;
					}
					g_fwd_args[f].qbase[pi] = txq;
					g_fwd_args[f].nqown[pi] = own;
					gq += own;
				}
			}
		}

		printf("\n===== ub_pktgen forward mode =====\n");
		printf("  %u forwarder(s), forwarding by %s\n", g_nb_fwd_workers,
		       g_lookup_mode ? "LPM lookup" : "5-tuple hash");
	} else {
		struct sender_arg sa[RTE_MAX_LCORE];
		/* contiguous even split of the ub TX queues: each queue has
		 * exactly one sender (per-queue data rings are MP/SC), so a
		 * sender hashes each packet only within its own block */
		uint32_t tbase = g_nb_q / g_cfg.nb_senders;
		uint32_t trem = g_nb_q % g_cfg.nb_senders;
		for (uint32_t s = 0; s < g_cfg.nb_senders; s++) {
			sa[s].port_id = g_port_id;
			sa[s].mp = mp;
			sa[s].q0 = s * tbase + RTE_MIN(s, trem);
			sa[s].nq_own = tbase + (s < trem);
			ub_pktgen_set_lcore_role(lc[g_cfg.nb_flush + 1 + s], "sender");
			rte_eal_remote_launch(sender, &sa[s], lc[g_cfg.nb_flush + 1 + s]);
		}
	}

	/* interactive command line on the control lcore */
	struct cmdline *cl = cmdline_stdin_new(main_ctx, "ub_pktgen> ");
	if (!cl) {
		fprintf(stderr, "cannot create cmdline\n");
		g_running = 0;
	} else {
		cmdline_interact(cl);
		cmdline_stdin_exit(cl);
	}

	/* quit: join TX lcores (senders or forwarders), then flush + collect */
	g_tx_on = 0;
	g_running = 0;
	for (uint32_t s = 0; s < g_cfg.nb_senders; s++)
		rte_eal_wait_lcore(lc[g_cfg.nb_flush + 1 + s]);
	for (uint32_t i = 0; i < g_cfg.nb_flush; i++)
		rte_eal_wait_lcore(lc[i]);              /* flush */
	rte_eal_wait_lcore(lc[g_cfg.nb_flush]);     /* collect */

	ub_pktgen_dump_util();

	/* final flush + collect (single-threaded teardown, rings are SPSC) */
	rte_ub_ring_flush_tx_all(g_ub);
	rte_ub_ring_collect(g_ub);

	rte_mempool_free(mp);
	fwd_table_deinit();
	ub_pktgen_cleanup();
	rte_eal_cleanup();
	return 0;
}
