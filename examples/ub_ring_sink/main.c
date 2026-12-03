/* SPDX-License-Identifier: BSD-3-Clause
 * ub_ring_sink — provider-side sink over ub_ring: provide RX queues, count
 * the received packets and drop (free) every mbuf. Optionally enable
 * consume mode (consume on|off / consume rate <mpps>) to cap each worker's
 * drain rate and back-pressure the user instead of dropping at full speed.
 *
 * Counterpart of examples/ub_pktgen (user role). The ethdev port is
 * RX-only. Every RX worker owns one queue; a drain lcore returns the freed
 * buffers to the user's request ring. Statistics are printed on demand
 * from the command line (stats / qstats), so the console stays quiet while
 * RX runs.
 *
 * Run: ./dpdk-ub_ring_sink --no-huge -l 1-7 --nq=4 [--providers=master]
 *      [--users=worker1] [--region=region1] [--prefix=ubring]
 *      [--socket=0] [--numa=0] [--shared=0] [--share-level=super]
 *      [--burst=32] [--wait=0]
 *      lcore layout: first lcore = control (command line), then 1 drain
 *      lcore, then --nq RX workers (one queue each), then 1 queue_index
 *      monitor lcore.
 *      wait = max seconds to wait for the user endpoint at startup
 *      (0 = wait forever, the default); the process never exits just
 *      because the user has not been started yet.
 *      providers must list this host's hostname exactly once; users must
 *      list exactly one user node (ub_ring supports a single user).
 *      shared      = % of this provider's chunks in the shared slice
 *      share-level = node|super (default super)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <inttypes.h>

#include <rte_eal.h>
#include <rte_launch.h>
#include <rte_cycles.h>
#include <rte_errno.h>
#include <rte_ethdev.h>
#include <rte_queue_index.h>

#include <cmdline_rdline.h>
#include <cmdline_parse.h>
#include <cmdline_socket.h>
#include <cmdline.h>

#include "ub_ring_sink.h"
#include "commands.h"

static void
on_sigint(int sig)
{
	(void)sig;
	/* stop the workers; the cmdline loop exits via "quit" (or Ctrl-D) */
	g_rx_on = 0;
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

/* split an "a|b|c" node list into nodes[][], set *n to the count */
static void
parse_nodes(char *in, char nodes[][UB_SINK_NAME_MAX], uint32_t *n)
{
	char *tok;

	*n = 0;
	for (tok = strtok(in, "|"); tok && *n < UB_RING_MAX_NODES;
	     tok = strtok(NULL, "|")) {
		strncpy(nodes[*n], tok, UB_SINK_NAME_MAX - 1);
		nodes[*n][UB_SINK_NAME_MAX - 1] = '\0';
		(*n)++;
	}
}

/* join names into a comma-separated string for the startup banner */
static void
join_names(char *buf, size_t sz, char nodes[][UB_SINK_NAME_MAX], uint32_t n)
{
	buf[0] = '\0';
	for (uint32_t i = 0; i < n; i++) {
		if (i)
			strncat(buf, ",", sz - strlen(buf) - 1);
		strncat(buf, nodes[i], sz - strlen(buf) - 1);
	}
}

int
main(int argc, char **argv)
{
	/* defaults */
	strncpy(g_cfg.region, "region1", sizeof(g_cfg.region) - 1);
	strncpy(g_cfg.prefix, "ubring", sizeof(g_cfg.prefix) - 1);
	{
		char self[UB_SINK_NAME_MAX];

		if (gethostname(self, sizeof(self)) == 0) {
			strncpy(g_cfg.providers[0], self,
				UB_SINK_NAME_MAX - 1);
		} else {
			strncpy(g_cfg.providers[0], "master",
				UB_SINK_NAME_MAX - 1);
		}
	}
	g_cfg.nb_providers = 1;
	strncpy(g_cfg.users[0], "worker1", UB_SINK_NAME_MAX - 1);
	g_cfg.nb_users = 1;
	g_cfg.nb_queues = 4;
	g_cfg.burst = UB_SINK_MAX_BURST;
	g_cfg.socket_id = 0;
	g_cfg.numa_id = 0;
	g_cfg.shared_ratio = 0;
	g_cfg.share_level = RTE_UB_RING_SHARE_LEVEL_SUPER_NODE;

	/* parse app options (before EAL) */
	g_cfg.nb_queues = app_opt_uint(&argc, argv, "--nq", g_cfg.nb_queues);
	g_cfg.burst = app_opt_uint(&argc, argv, "--burst", g_cfg.burst);
	g_cfg.socket_id = app_opt_uint(&argc, argv, "--socket", g_cfg.socket_id);
	g_cfg.numa_id = app_opt_uint(&argc, argv, "--numa", g_cfg.numa_id);
	g_cfg.shared_ratio = app_opt_uint(&argc, argv, "--shared",
					  g_cfg.shared_ratio);
	uint32_t wait_secs = app_opt_uint(&argc, argv, "--wait", 0);
	{
		char sl[16];

		if (app_opt_str(&argc, argv, "--share-level", sl, sizeof(sl))) {
			if (strcmp(sl, "super") == 0)
				g_cfg.share_level =
					RTE_UB_RING_SHARE_LEVEL_SUPER_NODE;
			else if (strcmp(sl, "node") == 0)
				g_cfg.share_level = RTE_UB_RING_SHARE_LEVEL_NODE;
			else {
				fprintf(stderr,
					"bad --share-level '%s' (node|super)\n",
					sl);
				return 1;
			}
		}
	}
	app_opt_str(&argc, argv, "--region", g_cfg.region, sizeof(g_cfg.region));
	app_opt_str(&argc, argv, "--prefix", g_cfg.prefix, sizeof(g_cfg.prefix));

	char tmp[2048];
	if (app_opt_str(&argc, argv, "--providers", tmp, sizeof(tmp)))
		parse_nodes(tmp, g_cfg.providers, &g_cfg.nb_providers);
	if (app_opt_str(&argc, argv, "--users", tmp, sizeof(tmp)))
		parse_nodes(tmp, g_cfg.users, &g_cfg.nb_users);

	/* validate */
	if (g_cfg.nb_queues < 1 || g_cfg.nb_queues > UB_RING_MAX_QUEUES) {
		fprintf(stderr, "bad --nq (1..%u)\n", UB_RING_MAX_QUEUES);
		return 1;
	}
	if (g_cfg.burst < 1 || g_cfg.burst > UB_SINK_MAX_BURST) {
		fprintf(stderr, "bad --burst (1..%u)\n", UB_SINK_MAX_BURST);
		return 1;
	}
	if (g_cfg.shared_ratio > 100) {
		fprintf(stderr, "bad --shared (0..100)\n");
		return 1;
	}
	if (g_cfg.nb_users != 1) {
		fprintf(stderr, "ub_ring supports exactly one user endpoint "
			"(nb_users=%u)\n", g_cfg.nb_users);
		return 1;
	}
	{
		char self[UB_SINK_NAME_MAX];
		uint32_t hits = 0;

		if (gethostname(self, sizeof(self)) != 0) {
			fprintf(stderr, "gethostname() failed\n");
			return 1;
		}
		for (uint32_t i = 0; i < g_cfg.nb_providers; i++)
			if (strcmp(g_cfg.providers[i], self) == 0)
				hits++;
		if (hits != 1) {
			fprintf(stderr, "provider node must list this host's "
				"hostname exactly once (host='%s', hits=%u, "
				"nb_providers=%u)\n", self, hits,
				g_cfg.nb_providers);
			return 1;
		}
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
	if (g_cfg.nb_queues + 2 > nl) {
		fprintf(stderr, "need %u worker lcores (%u RX workers + 1 "
			"drain + 1 monitor), have %u\n", g_cfg.nb_queues + 2,
			g_cfg.nb_queues, nl);
		rte_eal_cleanup();
		return 1;
	}

	char pns[512] = "", uns[512] = "";

	join_names(pns, sizeof pns, g_cfg.providers, g_cfg.nb_providers);
	join_names(uns, sizeof uns, g_cfg.users, g_cfg.nb_users);
	printf("\n===== ub_ring_sink (provider, %u rx queues + 1 drain + 1 monitor, "
	       "region=%s prefix=%s socket=%u numa=%u shared=%u%% "
	       "share-level=%s, providers=[%s] users=[%s]) =====\n",
	       g_cfg.nb_queues, g_cfg.region, g_cfg.prefix, g_cfg.socket_id,
	       g_cfg.numa_id, g_cfg.shared_ratio,
	       g_cfg.share_level == RTE_UB_RING_SHARE_LEVEL_NODE ?
	       "node" : "super", pns, uns);

	/* The user endpoint may be started after the sink (the usual manual
	 * bring-up order). rte_ub_ring_provider_init() blocks while the peer
	 * handshake is pending, but returns immediately on stale shared
	 * memory or a generation mismatch, so keep retrying instead of
	 * exiting on the first failure. --wait=<sec> caps the total wait
	 * (0 = wait forever). */
	time_t wait_beg = time(NULL);

	for (;;) {
		if (!g_running) {
			printf("\nquit while waiting for the user endpoint\n");
			rte_eal_cleanup();
			return 0;
		}
		if (ub_sink_init() == 0)
			break;
		if (wait_secs && time(NULL) - wait_beg >= (time_t)wait_secs) {
			fprintf(stderr, "user endpoint not ready after %u s, "
				"giving up\n", wait_secs);
			rte_eal_cleanup();
			return 1;
		}
		fprintf(stderr, "waiting for the user endpoint (%ld s elapsed) "
			"— retrying in %u s, Ctrl+C to quit\n",
			(long)(time(NULL) - wait_beg), UB_SINK_RETRY_S);
		sleep(UB_SINK_RETRY_S);
	}

	/* drain on lc[0]; one RX worker per queue on lc[1..nb_queues];
	 * queue_index monitor on lc[nb_queues+1] */
	int dpid = g_port_id;
	int qi_ok = 0;

	rte_eal_remote_launch(drain_worker, &dpid, lc[0]);
	for (uint32_t q = 0; q < g_cfg.nb_queues; q++)
		rte_eal_remote_launch(rx_worker, (void *)(uintptr_t)q, lc[1 + q]);

	/* Sample this provider's own rx rings (local shm, no remote read)
	 * and publish pressure state for the "qi" command. The monitor is
	 * auxiliary: on any failure log it and keep receiving. */
	{
		char qi_args[64];

		snprintf(qi_args, sizeof(qi_args), "lcore=%u",
			 lc[g_cfg.nb_queues + 1]);
		if (rte_qi_init(qi_args) != 0) {
			fprintf(stderr, "queue_index init failed (errno=%d), "
				"monitoring disabled\n", rte_errno);
		} else if (rte_qi_ub_ring_register(g_ub, NULL) != 0 ||
			   rte_qi_start() != 0) {
			fprintf(stderr, "queue_index register/start failed "
				"(errno=%d)\n", rte_errno);
			rte_qi_fini();
		} else {
			qi_ok = 1;
			printf("queue_index monitor on lcore %u (%u rx rings)\n",
			       lc[g_cfg.nb_queues + 1], g_cfg.nb_queues);
		}
	}

	printf("commands: start / stop / consume on|off / consume rate <mpps> / "
	       "stats / qstats / qi / clear / quit / help\n\n");

	/* interactive command line on the control lcore; without a TTY,
	 * fall back to receiving immediately until Ctrl+C */
	struct cmdline *cl = cmdline_stdin_new(main_ctx, "ub_ring_sink> ");

	if (!cl) {
		fprintf(stderr, "no cmdline (stdin not a TTY?): receiving in "
			"the background until Ctrl+C\n");
		g_rx_on = 1;
		while (g_running)
			rte_delay_us_sleep(100000);
	} else {
		cmdline_interact(cl);
		cmdline_stdin_exit(cl);
	}

	/* quit: stop the workers, then tear the port down */
	g_rx_on = 0;
	g_running = 0;
	for (uint32_t q = 0; q < g_cfg.nb_queues; q++)
		rte_eal_wait_lcore(lc[1 + q]);
	rte_eal_wait_lcore(lc[0]);

	uint64_t pkts, bytes;

	ub_sink_get_stats(&pkts, &bytes);
	printf("\nfinal: rx packets=%" PRIu64 " bytes=%" PRIu64
	       " dropped=%" PRIu64 "\n", pkts, bytes, pkts);

	if (qi_ok) {
		rte_qi_stop();
		rte_qi_fini();
	}

	ub_sink_cleanup();
	rte_eal_cleanup();
	return 0;
}
