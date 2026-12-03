/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Queue Index authors
 *
 * Interactive black-box test tool for lib/queue_index.
 *
 * The data plane runs from boot, the shell drives the library:
 *
 *   start / stop        start or stop the sampling lcore
 *   sample              force one sampling pass while the monitor is stopped
 *   set drain <mpps>    drain rate, 0 = unlimited
 *   set rate <mpps>     synthetic enqueue rate
 *   show rings          published state of every registered ring
 *   show ring <name>    published state of one ring
 *   show warn           rings currently in WARN or CRITICAL
 *   show monitor        monitor health counters
 *   show stats          data plane counters and real ring occupancy
 *   quit / exit
 *
 * Data sources:
 *   default    N synthetic rings fed by a producer lcore
 *   --nic      one ring per NIC RX queue
 *
 * Shell answers go to stdout, data plane events go to stderr so that they
 * interleave with the library warning logs emitted by the RTE_LOG macro.
 */

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cmdline.h>
#include <cmdline_parse.h>
#include <cmdline_parse_num.h>
#include <cmdline_parse_string.h>
#include <cmdline_socket.h>

#include <rte_atomic.h>
#include <rte_cycles.h>
#include <rte_eal.h>
#include <rte_ethdev.h>
#include <rte_launch.h>
#include <rte_lcore.h>
#include <rte_log.h>
#include <rte_mbuf.h>
#include <rte_memory.h>
#include <rte_mempool.h>
#include <rte_pause.h>
#include <rte_ring.h>
#include <rte_queue_index.h>

#define MAX_RINGS 16
#define BURST 32
#define DEFAULT_RING_SIZE 4096
#define DEFAULT_RATE_MPPS 30
#define DEFAULT_RX_DESC 1024
#define MBUF_CACHE 256
#define MBUF_OVERHEAD 8192
#define MIN_MBUF_COUNT 16384
#define MAX_WARN_LIST 16
#define SHELL_PROMPT "queue_index> "

/*
 * Full/recovered events are logged at most once per ring per second and the
 * full condition is left only after the ring drained below this percentage of
 * its capacity, so a ring hovering at the capacity mark cannot flood the
 * console with transitions.
 */
#define LOG_GAP_NS (1000000000ULL)
#define LOG_RECOVER_PCT 50

struct dp_ring {
	char name[RTE_RING_NAMESIZE];
	struct rte_ring *ring;
	RTE_ATOMIC(uint64_t) enq;    /* objects successfully enqueued */
	RTE_ATOMIC(uint64_t) drop;   /* objects rejected because full */
	RTE_ATOMIC(uint64_t) deq;    /* objects dequeued by the drain lcore */
	RTE_ATOMIC(uint64_t) nombuf; /* failed mbuf allocations */
	RTE_ATOMIC(uint32_t) full;   /* 1 while enqueue failures continue */
	uint64_t last_log_ns;        /* written by the single producer lcore */
};

struct rx_arg {
	uint32_t idx;
	uint16_t port_id;
	uint16_t qid;
};

struct grp_arg {
	uint16_t group;
};

static struct dp_ring dp_rings[MAX_RINGS];
static struct rx_arg rx_args[MAX_RINGS];
static struct grp_arg grp_args[MAX_RINGS];
static uint16_t dp_nrings;
static uint16_t dp_groups;   /* adaptive groups of rings */
static unsigned int group_prod_lcore[MAX_RINGS];
static unsigned int group_drain_lcore[MAX_RINGS];
static unsigned int dp_rx_lcore[MAX_RINGS];
static bool dp_nic;
static uint16_t dp_port_id;
static uint64_t dp_hz;
static uint64_t dp_boot_ns;
static RTE_ATOMIC(uint32_t) dp_stop;
static RTE_ATOMIC(uint32_t) dp_pause;   /* 1 while the data plane is paused */
static RTE_ATOMIC(uint64_t) dp_drain_pps;
static RTE_ATOMIC(uint64_t) dp_prod_pps;
static RTE_ATOMIC(uint32_t) dp_log_on;
static RTE_ATOMIC(uint32_t) dp_events;   /* 1 only while the monitor runs */
static struct rte_mempool *dp_pool;
static unsigned int dp_worker[RTE_MAX_LCORE];
static uint32_t dp_nworker;
static struct cmdline *dp_shell;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Data plane event log, kept on stderr to interleave with library logs. */
static void
evlog(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "[%8.3f] ", (double)(now_ns() - dp_boot_ns) / 1e9);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static const char *
state_str(uint32_t state)
{
	switch (state) {
	case RTE_QI_UNKNOWN:
		return "UNKNOWN";
	case RTE_QI_OK:
		return "OK";
	case RTE_QI_WARN:
		return "WARN";
	case RTE_QI_CRITICAL:
		return "CRITICAL";
	default:
		return "INVALID";
	}
}

static void
reasons_str(uint32_t reasons, char *buf, size_t len)
{
	if (reasons == 0) {
		snprintf(buf, len, "none");
		return;
	}

	snprintf(buf, len, "%s%s%s",
		 (reasons & RTE_QI_REASON_LEVEL) ? "LEVEL " : "",
		 (reasons & RTE_QI_REASON_TREND) ? "TREND " : "",
		 (reasons & RTE_QI_REASON_FULL) ? "FULL" : "");
}

static int
ring_find(const char *name)
{
	uint16_t i;

	for (i = 0; i < dp_nrings; i++) {
		if (strncmp(dp_rings[i].name, name, RTE_RING_NAMESIZE) == 0)
			return (int)i;
	}

	return -1;
}

/*
 * Rings are split into dp_groups contiguous blocks; ring i belongs to group
 * i * G / N. Every group is served by its own producer and drain lcore, so
 * the per-ring pacing interval does not depend on the number of groups.
 */
static uint16_t
ring_group(uint16_t idx)
{
	return (uint16_t)((uint32_t)idx * dp_groups / dp_nrings);
}

static void
group_range(uint16_t group, uint16_t *first, uint16_t *count)
{
	uint16_t i, n = 0;

	*first = 0;
	for (i = 0; i < dp_nrings; i++) {
		if (ring_group(i) != group)
			continue;
		if (n == 0)
			*first = i;
		n++;
	}
	*count = n;
}

/*
 * Log one full/recovered event for a ring, unless logs are switched off or the
 * ring already reported one during the last LOG_GAP_NS.
 */
static void
ring_log(struct dp_ring *r, const char *what)
{
	uint64_t now;

	if (rte_atomic_load_explicit(&dp_log_on,
				     rte_memory_order_relaxed) == 0)
		return;

	/*
	 * Full/recovered events only make sense next to the library state
	 * transitions, and the data plane keeps running before the monitor is
	 * started: stay silent until then.
	 */
	if (rte_atomic_load_explicit(&dp_events,
				     rte_memory_order_relaxed) == 0)
		return;

	now = now_ns();
	if (now - r->last_log_ns < LOG_GAP_NS)
		return;
	r->last_log_ns = now;

	evlog("ring=%s %s: real %u/%u, dropped %" PRIu64, r->name, what,
	      rte_ring_count(r->ring), rte_ring_get_capacity(r->ring),
	      rte_atomic_load_explicit(&r->drop, rte_memory_order_relaxed));
}

/*
 * Account one enqueue attempt and report the transition into and out of the
 * full condition. The full event is the data plane "ring is full" log that
 * must arrive after the library warning log.
 */
static void
ring_account(struct dp_ring *r, unsigned int ok, unsigned int total)
{
	uint32_t capacity, count;

	rte_atomic_fetch_add_explicit(&r->enq, (uint64_t)ok,
				      rte_memory_order_relaxed);

	if (ok < total) {
		rte_atomic_fetch_add_explicit(&r->drop,
					      (uint64_t)(total - ok),
					      rte_memory_order_relaxed);
		if (rte_atomic_exchange_explicit(&r->full, 1u,
						 rte_memory_order_relaxed) == 0)
			ring_log(r, "FULL");
		return;
	}

	if (rte_atomic_load_explicit(&r->full,
				     rte_memory_order_relaxed) == 0)
		return;

	/*
	 * Leave the full condition only once the ring drained well below the
	 * capacity mark, otherwise a ring hovering at capacity would toggle
	 * this event on every burst.
	 */
	capacity = rte_ring_get_capacity(r->ring);
	count = rte_ring_count(r->ring);
	if ((uint64_t)count * 100 > (uint64_t)capacity * LOG_RECOVER_PCT)
		return;

	rte_atomic_store_explicit(&r->full, 0, rte_memory_order_relaxed);
	ring_log(r, "recovered");
}

/* ------------------------------------------------------------------ */
/* Data plane lcores                                                   */
/* ------------------------------------------------------------------ */

static int
synth_producer(void *arg)
{
	struct rte_mbuf *mbufs[BURST];
	uint64_t next[MAX_RINGS] = { 0 };
	uint64_t interval[MAX_RINGS] = { 0 };
	uint64_t cached_pps = 0;
	struct grp_arg *ga = arg;
	uint16_t i;

	while (rte_atomic_load_explicit(&dp_stop,
					rte_memory_order_acquire) == 0) {
		uint64_t pps = rte_atomic_load_explicit(&dp_prod_pps,
						       rte_memory_order_relaxed);
		uint64_t now = rte_rdtsc();
		bool idle = true;

		if (rte_atomic_load_explicit(&dp_pause,
					     rte_memory_order_relaxed) != 0) {
			rte_pause();
			continue;
		}

		if (pps != cached_pps) {
			cached_pps = pps;
			for (i = 0; i < dp_nrings; i++) {
				uint64_t per_ring = pps / dp_nrings;

				if (ring_group(i) != ga->group)
					continue;
				if (per_ring == 0) {
					interval[i] = 0;
				} else {
					interval[i] = (uint64_t)BURST *
						      dp_hz / per_ring;
				}
				next[i] = now;
			}
		}

		for (i = 0; i < dp_nrings; i++) {
			struct dp_ring *r = &dp_rings[i];
			unsigned int sent;

			if (ring_group(i) != ga->group)
				continue;
			if (interval[i] == 0 || now < next[i])
				continue;

			idle = false;

			if (rte_pktmbuf_alloc_bulk(dp_pool, mbufs,
						   BURST) != 0) {
				rte_atomic_fetch_add_explicit(&r->nombuf,
						(uint64_t)1,
						rte_memory_order_relaxed);
			} else {
				sent = rte_ring_enqueue_burst(r->ring,
							      (void **)mbufs,
							      BURST, NULL);
				if (sent < BURST)
					rte_pktmbuf_free_bulk(&mbufs[sent],
							      BURST - sent);
				ring_account(r, sent, BURST);
			}

			next[i] += interval[i];
			if (next[i] < now)
				next[i] = now + interval[i];
		}

		if (idle)
			rte_pause();
	}

	return 0;
}

static int
nic_rx(void *arg)
{
	struct rx_arg *a = arg;
	struct dp_ring *r = &dp_rings[a->idx];
	struct rte_mbuf *mbufs[BURST];

	while (rte_atomic_load_explicit(&dp_stop,
					rte_memory_order_acquire) == 0) {
		unsigned int n, sent;

		if (rte_atomic_load_explicit(&dp_pause,
					     rte_memory_order_relaxed) != 0) {
			rte_pause();
			continue;
		}

		n = rte_eth_rx_burst(a->port_id, a->qid, mbufs, BURST);
		if (n == 0) {
			rte_pause();
			continue;
		}

		sent = rte_ring_enqueue_burst(r->ring, (void **)mbufs, n,
					      NULL);
		if (sent < n)
			rte_pktmbuf_free_bulk(&mbufs[sent], n - sent);
		ring_account(r, sent, n);
	}

	return 0;
}

static int
dp_drain(void *arg)
{
	struct rte_mbuf *mbufs[BURST];
	uint64_t next[MAX_RINGS] = { 0 };
	uint64_t interval[MAX_RINGS] = { 0 };
	uint64_t cached_pps = 0;
	struct grp_arg *ga = arg;
	uint16_t i;

	while (rte_atomic_load_explicit(&dp_stop,
					rte_memory_order_acquire) == 0) {
		uint64_t pps = rte_atomic_load_explicit(&dp_drain_pps,
						       rte_memory_order_relaxed);
		uint64_t now = rte_rdtsc();
		bool idle = true;

		if (rte_atomic_load_explicit(&dp_pause,
					     rte_memory_order_relaxed) != 0) {
			rte_pause();
			continue;
		}

		/*
		 * The configured rate is the total across all rings, so each
		 * ring is paced at rate / N regardless of the group count.
		 */
		if (pps != cached_pps) {
			uint64_t per_ring = pps / dp_nrings;

			cached_pps = pps;
			for (i = 0; i < dp_nrings; i++) {
				if (ring_group(i) != ga->group)
					continue;
				if (per_ring == 0) {
					interval[i] = 0;
				} else {
					interval[i] = (uint64_t)BURST *
						      dp_hz / per_ring;
				}
				next[i] = now;
			}
		}

		for (i = 0; i < dp_nrings; i++) {
			struct dp_ring *r = &dp_rings[i];
			unsigned int n;

			if (ring_group(i) != ga->group)
				continue;
			if (interval[i] != 0 && now < next[i])
				continue;

			idle = false;

			n = rte_ring_dequeue_burst(r->ring, (void **)mbufs,
						   BURST, NULL);
			if (n != 0) {
				rte_pktmbuf_free_bulk(mbufs, n);
				rte_atomic_fetch_add_explicit(&r->deq,
							      (uint64_t)n,
							      rte_memory_order_relaxed);
			}

			if (interval[i] != 0) {
				next[i] += interval[i];
				if (next[i] < now)
					next[i] = now + interval[i];
			} else if (n == 0) {
				rte_pause();
			}
		}

		if (idle)
			rte_pause();
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* Shell                                                               */
/* ------------------------------------------------------------------ */

static void
print_ring_state(struct cmdline *cl, const struct rte_qi_ring_state *st)
{
	char reasons[64];
	char eta[24];
	char age[24];
	uint64_t now = now_ns();
	uint32_t real = 0;
	int idx;

	reasons_str(st->reasons, reasons, sizeof(reasons));

	if (st->eta_us == RTE_QI_ETA_INFINITE)
		snprintf(eta, sizeof(eta), "inf");
	else
		snprintf(eta, sizeof(eta), "%" PRIu64 "us", st->eta_us);

	if (st->ts_ns == 0)
		snprintf(age, sizeof(age), "never");
	else if (now > st->ts_ns)
		snprintf(age, sizeof(age), "%" PRIu64 "us",
			 (now - st->ts_ns) / 1000);
	else
		snprintf(age, sizeof(age), "now");

	idx = ring_find(st->name);
	if (idx >= 0)
		real = rte_ring_count(dp_rings[idx].ring);

	cmdline_printf(cl,
		       "  %-16s %-8s %5u %5u/%-5u %5u %8.2f %-10s %-12s "
		       "%6" PRIu64 " %s\n",
		       st->name, state_str(st->state), real, st->count_lo,
		       st->capacity, st->count_hi,
		       (double)st->net_pps / 1000000.0, eta, age,
		       st->alarm_count, reasons);
}

static void
print_all_states(struct cmdline *cl)
{
	struct rte_qi_ring_state st;
	uint32_t idx;
	int n = 0;

	cmdline_printf(cl,
		       "  %-16s %-8s %5s %5s/%-5s %5s %8s %-10s %-12s %6s %s\n",
		       "ring", "state", "real", "qi", "cap", "hi", "Mpps",
		       "eta", "age", "alarms", "reasons");

	for (idx = 0; idx < RTE_QI_MAX_RINGS; idx++) {
		if (rte_qi_state_get_by_idx(idx, &st) != 0)
			continue;
		print_ring_state(cl, &st);
		n++;
	}

	if (n == 0)
		cmdline_printf(cl, "  no ring registered\n");
}

/* start */
struct cmd_start_result {
	cmdline_fixed_string_t start;
};

static void
cmd_start_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	(void)parsed_result;
	(void)data;

	if (rte_qi_start() != 0) {
		cmdline_printf(cl, "start failed, see the library log\n");
		return;
	}

	rte_atomic_store_explicit(&dp_pause, 0, rte_memory_order_release);
	rte_atomic_store_explicit(&dp_events, 1, rte_memory_order_release);
	cmdline_printf(cl, "queue_index monitor started, data plane resumed\n");
}

cmdline_parse_token_string_t cmd_start_start =
	TOKEN_STRING_INITIALIZER(struct cmd_start_result, start, "start");
cmdline_parse_inst_t cmd_start = {
	.f = cmd_start_parsed,
	.data = NULL,
	.help_str = "start: start the monitor and resume the data plane",
	.tokens = {
		(void *)&cmd_start_start,
		NULL,
	},
};

/* stop */
struct cmd_stop_result {
	cmdline_fixed_string_t stop;
};

static void
cmd_stop_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	(void)parsed_result;
	(void)data;

	/* Freeze the data plane first so the last published state matches
	 * the ring contents the user is about to inspect. */
	rte_atomic_store_explicit(&dp_events, 0, rte_memory_order_release);
	rte_atomic_store_explicit(&dp_pause, 1, rte_memory_order_release);

	if (rte_qi_stop() != 0) {
		cmdline_printf(cl, "stop failed, see the library log\n");
		return;
	}

	cmdline_printf(cl, "queue_index monitor stopped, data plane paused\n");
}

cmdline_parse_token_string_t cmd_stop_stop =
	TOKEN_STRING_INITIALIZER(struct cmd_stop_result, stop, "stop");
cmdline_parse_inst_t cmd_stop = {
	.f = cmd_stop_parsed,
	.data = NULL,
	.help_str = "stop: stop the monitor and pause the data plane",
	.tokens = {
		(void *)&cmd_stop_stop,
		NULL,
	},
};

/* sample */
struct cmd_sample_result {
	cmdline_fixed_string_t sample;
};

static void
cmd_sample_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	struct rte_qi_monitor_status ms;
	int ret;

	(void)parsed_result;
	(void)data;

	memset(&ms, 0, sizeof(ms));
	if (rte_qi_monitor_status(&ms) != 0) {
		cmdline_printf(cl, "queue_index is not initialized\n");
		return;
	}
	if (ms.running) {
		cmdline_printf(cl, "stop the monitor first: the monitoring "
			       "lcore owns the sampling path\n");
		return;
	}

	ret = rte_qi_process_at(rte_rdtsc());
	if (ret < 0) {
		cmdline_printf(cl, "sampling failed (%d)\n", ret);
		return;
	}

	cmdline_printf(cl, "sampled %d ring(s), rates need two samples\n", ret);
	print_all_states(cl);
}

cmdline_parse_token_string_t cmd_sample_sample =
	TOKEN_STRING_INITIALIZER(struct cmd_sample_result, sample, "sample");
cmdline_parse_inst_t cmd_sample = {
	.f = cmd_sample_parsed,
	.data = NULL,
	.help_str = "sample: run one sampling pass while the monitor is stopped",
	.tokens = {
		(void *)&cmd_sample_sample,
		NULL,
	},
};

/* set drain <mpps> */
struct cmd_set_drain_result {
	cmdline_fixed_string_t set;
	cmdline_fixed_string_t what;
	uint32_t mpps;
};

static void
cmd_set_drain_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	struct cmd_set_drain_result *res = parsed_result;

	(void)data;

	rte_atomic_store_explicit(&dp_drain_pps,
				  (uint64_t)res->mpps * 1000000ULL,
				  rte_memory_order_relaxed);

	if (res->mpps == 0)
		cmdline_printf(cl, "drain rate: unlimited\n");
	else
		cmdline_printf(cl, "drain rate: %u Mpps\n", res->mpps);
}

cmdline_parse_token_string_t cmd_set_drain_set =
	TOKEN_STRING_INITIALIZER(struct cmd_set_drain_result, set, "set");
cmdline_parse_token_string_t cmd_set_drain_what =
	TOKEN_STRING_INITIALIZER(struct cmd_set_drain_result, what, "drain");
cmdline_parse_token_num_t cmd_set_drain_mpps =
	TOKEN_NUM_INITIALIZER(struct cmd_set_drain_result, mpps, RTE_UINT32);
cmdline_parse_inst_t cmd_set_drain = {
	.f = cmd_set_drain_parsed,
	.data = NULL,
	.help_str = "set drain <mpps>: drain rate, 0 = unlimited",
	.tokens = {
		(void *)&cmd_set_drain_set,
		(void *)&cmd_set_drain_what,
		(void *)&cmd_set_drain_mpps,
		NULL,
	},
};

/* set rate <mpps> */
struct cmd_set_rate_result {
	cmdline_fixed_string_t set;
	cmdline_fixed_string_t what;
	uint32_t mpps;
};

static void
cmd_set_rate_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	struct cmd_set_rate_result *res = parsed_result;

	(void)data;

	if (dp_nic) {
		cmdline_printf(cl, "the rate is set by the NIC in --nic mode\n");
		return;
	}
	if (res->mpps == 0 || res->mpps > 100) {
		cmdline_printf(cl, "rate must be in [1, 100] Mpps\n");
		return;
	}

	rte_atomic_store_explicit(&dp_prod_pps,
				  (uint64_t)res->mpps * 1000000ULL,
				  rte_memory_order_relaxed);
	cmdline_printf(cl, "enqueue rate: %u Mpps\n", res->mpps);
}

cmdline_parse_token_string_t cmd_set_rate_set =
	TOKEN_STRING_INITIALIZER(struct cmd_set_rate_result, set, "set");
cmdline_parse_token_string_t cmd_set_rate_what =
	TOKEN_STRING_INITIALIZER(struct cmd_set_rate_result, what, "rate");
cmdline_parse_token_num_t cmd_set_rate_mpps =
	TOKEN_NUM_INITIALIZER(struct cmd_set_rate_result, mpps, RTE_UINT32);
cmdline_parse_inst_t cmd_set_rate = {
	.f = cmd_set_rate_parsed,
	.data = NULL,
	.help_str = "set rate <mpps>: synthetic enqueue rate",
	.tokens = {
		(void *)&cmd_set_rate_set,
		(void *)&cmd_set_rate_what,
		(void *)&cmd_set_rate_mpps,
		NULL,
	},
};

/* set log <on|off> */
struct cmd_set_log_result {
	cmdline_fixed_string_t set;
	cmdline_fixed_string_t what;
	cmdline_fixed_string_t state;
};

static void
cmd_set_log_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	struct cmd_set_log_result *res = parsed_result;
	bool on = strcmp(res->state, "on") == 0;
	int ret;

	(void)data;

	rte_atomic_store_explicit(&dp_log_on, on ? 1u : 0u,
				  rte_memory_order_relaxed);

	/* Silence or restore the library transition logs as well. */
	ret = rte_log_set_level_regexp("queue_index",
				       on ? RTE_LOG_INFO : 0);
	if (ret < 0) {
		cmdline_printf(cl, "changing the library log level failed (%d)\n",
			       ret);
		return;
	}

	cmdline_printf(cl, "logs %s\n", on ? "on" : "off");
}

cmdline_parse_token_string_t cmd_set_log_set =
	TOKEN_STRING_INITIALIZER(struct cmd_set_log_result, set, "set");
cmdline_parse_token_string_t cmd_set_log_what =
	TOKEN_STRING_INITIALIZER(struct cmd_set_log_result, what, "log");
cmdline_parse_token_string_t cmd_set_log_state =
	TOKEN_STRING_INITIALIZER(struct cmd_set_log_result, state, "on#off");
cmdline_parse_inst_t cmd_set_log = {
	.f = cmd_set_log_parsed,
	.data = NULL,
	.help_str = "set log on|off: enable or disable event and library logs",
	.tokens = {
		(void *)&cmd_set_log_set,
		(void *)&cmd_set_log_what,
		(void *)&cmd_set_log_state,
		NULL,
	},
};

/* show rings */
struct cmd_show_rings_result {
	cmdline_fixed_string_t show;
	cmdline_fixed_string_t rings;
};

static void
cmd_show_rings_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	(void)parsed_result;
	(void)data;

	print_all_states(cl);
}

cmdline_parse_token_string_t cmd_show_rings_show =
	TOKEN_STRING_INITIALIZER(struct cmd_show_rings_result, show, "show");
cmdline_parse_token_string_t cmd_show_rings_rings =
	TOKEN_STRING_INITIALIZER(struct cmd_show_rings_result, rings, "rings");
cmdline_parse_inst_t cmd_show_rings = {
	.f = cmd_show_rings_parsed,
	.data = NULL,
	.help_str = "show rings: state of every registered ring",
	.tokens = {
		(void *)&cmd_show_rings_show,
		(void *)&cmd_show_rings_rings,
		NULL,
	},
};

/* show ring <name> */
struct cmd_show_ring_result {
	cmdline_fixed_string_t show;
	cmdline_fixed_string_t ring;
	cmdline_fixed_string_t name;
};

static void
cmd_show_ring_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	struct cmd_show_ring_result *res = parsed_result;
	struct rte_qi_ring_state st;

	(void)data;

	if (rte_qi_state_get(res->name, &st) != 0) {
		cmdline_printf(cl, "ring %s is not registered\n", res->name);
		return;
	}

	print_ring_state(cl, &st);
}

cmdline_parse_token_string_t cmd_show_ring_show =
	TOKEN_STRING_INITIALIZER(struct cmd_show_ring_result, show, "show");
cmdline_parse_token_string_t cmd_show_ring_ring =
	TOKEN_STRING_INITIALIZER(struct cmd_show_ring_result, ring, "ring");
cmdline_parse_token_string_t cmd_show_ring_name =
	TOKEN_STRING_INITIALIZER(struct cmd_show_ring_result, name, NULL);
cmdline_parse_inst_t cmd_show_ring = {
	.f = cmd_show_ring_parsed,
	.data = NULL,
	.help_str = "show ring <name>: state of one ring",
	.tokens = {
		(void *)&cmd_show_ring_show,
		(void *)&cmd_show_ring_ring,
		(void *)&cmd_show_ring_name,
		NULL,
	},
};

/* show warn */
struct cmd_show_warn_result {
	cmdline_fixed_string_t show;
	cmdline_fixed_string_t warn;
};

static void
cmd_show_warn_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	struct rte_qi_ring_state arr[MAX_WARN_LIST];
	int n, i;

	(void)parsed_result;
	(void)data;

	n = rte_qi_state_list_warn(arr, MAX_WARN_LIST);
	if (n < 0) {
		cmdline_printf(cl, "query failed (%d)\n", n);
		return;
	}
	if (n == 0) {
		cmdline_printf(cl, "  no ring in WARN or CRITICAL\n");
		return;
	}

	for (i = 0; i < n; i++)
		print_ring_state(cl, &arr[i]);
}

cmdline_parse_token_string_t cmd_show_warn_show =
	TOKEN_STRING_INITIALIZER(struct cmd_show_warn_result, show, "show");
cmdline_parse_token_string_t cmd_show_warn_warn =
	TOKEN_STRING_INITIALIZER(struct cmd_show_warn_result, warn, "warn");
cmdline_parse_inst_t cmd_show_warn = {
	.f = cmd_show_warn_parsed,
	.data = NULL,
	.help_str = "show warn: rings currently in WARN or CRITICAL",
	.tokens = {
		(void *)&cmd_show_warn_show,
		(void *)&cmd_show_warn_warn,
		NULL,
	},
};

/* show monitor */
struct cmd_show_monitor_result {
	cmdline_fixed_string_t show;
	cmdline_fixed_string_t monitor;
};

static void
cmd_show_monitor_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	struct rte_qi_monitor_status ms;

	(void)parsed_result;
	(void)data;

	memset(&ms, 0, sizeof(ms));
	if (rte_qi_monitor_status(&ms) != 0) {
		cmdline_printf(cl, "queue_index is not initialized\n");
		return;
	}

	if (ms.lcore == UINT32_MAX)
		cmdline_printf(cl, "  lcore      : none\n");
	else
		cmdline_printf(cl, "  lcore      : %u\n", ms.lcore);
	cmdline_printf(cl, "  running    : %s\n", ms.running ? "yes" : "no");
	cmdline_printf(cl, "  registered : %u ring(s)\n", ms.registered);
	cmdline_printf(cl, "  ticks      : %" PRIu64 "\n", ms.ticks);
	cmdline_printf(cl, "  missed     : %" PRIu64 "\n", ms.missed_ticks);
	cmdline_printf(cl, "  late       : %" PRIu64 "\n", ms.late_ticks);
	cmdline_printf(cl, "  sample err : %" PRIu64 "\n", ms.sample_errors);
	cmdline_printf(cl, "  generation : %" PRIu64 "\n", ms.generation);
	if (ms.last_tick_ns > dp_boot_ns)
		cmdline_printf(cl, "  last tick  : %" PRIu64 " ms after boot\n",
			       (ms.last_tick_ns - dp_boot_ns) / 1000000ULL);
	else
		cmdline_printf(cl, "  last tick  : never\n");
}

cmdline_parse_token_string_t cmd_show_monitor_show =
	TOKEN_STRING_INITIALIZER(struct cmd_show_monitor_result, show, "show");
cmdline_parse_token_string_t cmd_show_monitor_monitor =
	TOKEN_STRING_INITIALIZER(struct cmd_show_monitor_result, monitor,
				 "monitor");
cmdline_parse_inst_t cmd_show_monitor = {
	.f = cmd_show_monitor_parsed,
	.data = NULL,
	.help_str = "show monitor: monitor health counters",
	.tokens = {
		(void *)&cmd_show_monitor_show,
		(void *)&cmd_show_monitor_monitor,
		NULL,
	},
};

/* show stats */
struct cmd_show_stats_result {
	cmdline_fixed_string_t show;
	cmdline_fixed_string_t stats;
};

static void
cmd_show_stats_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	uint32_t i, nombuf = 0;

	(void)parsed_result;
	(void)data;

	if (!dp_nic) {
		uint64_t prod = rte_atomic_load_explicit(&dp_prod_pps,
							 rte_memory_order_relaxed);
		uint64_t drain = rte_atomic_load_explicit(&dp_drain_pps,
							  rte_memory_order_relaxed);

		cmdline_printf(cl,
			       "  config: %u ring(s), %u group(s), "
			       "enqueue %.2f Mpps/ring, ",
			       (unsigned int)dp_nrings, (unsigned int)dp_groups,
			       (double)prod / dp_nrings / 1000000.0);
		if (drain == 0)
			cmdline_printf(cl, "drain unlimited\n");
		else
			cmdline_printf(cl, "drain %.2f Mpps/ring\n",
				       (double)drain / dp_nrings / 1000000.0);
	}

	cmdline_printf(cl, "  %-16s %12s %12s %12s %10s %5s\n",
		       "ring", "enqueued", "dropped", "dequeued", "real",
		       "full");
	for (i = 0; i < dp_nrings; i++) {
		struct dp_ring *r = &dp_rings[i];

		nombuf += (uint32_t)rte_atomic_load_explicit(&r->nombuf,
							rte_memory_order_relaxed);
		cmdline_printf(cl,
			       "  %-16s %12" PRIu64 " %12" PRIu64 " %12"
			       PRIu64 " %10u %5s\n",
			       r->name,
			       rte_atomic_load_explicit(&r->enq,
							rte_memory_order_relaxed),
			       rte_atomic_load_explicit(&r->drop,
							rte_memory_order_relaxed),
			       rte_atomic_load_explicit(&r->deq,
							rte_memory_order_relaxed),
			       rte_ring_count(r->ring),
			       rte_atomic_load_explicit(&r->full,
						rte_memory_order_relaxed) ?
			       "yes" : "no");
	}

	cmdline_printf(cl, "  mbuf allocation failures: %u\n", nombuf);

	if (dp_nic) {
		struct rte_eth_stats ps;

		memset(&ps, 0, sizeof(ps));
		if (rte_eth_stats_get(dp_port_id, &ps) == 0)
			cmdline_printf(cl,
				       "  port %u: ipackets %" PRIu64
				       " imissed %" PRIu64 " ierrors %" PRIu64
				       "\n",
				       (unsigned int)dp_port_id, ps.ipackets,
				       ps.imissed, ps.ierrors);
	}
}

cmdline_parse_token_string_t cmd_show_stats_show =
	TOKEN_STRING_INITIALIZER(struct cmd_show_stats_result, show, "show");
cmdline_parse_token_string_t cmd_show_stats_stats =
	TOKEN_STRING_INITIALIZER(struct cmd_show_stats_result, stats, "stats");
cmdline_parse_inst_t cmd_show_stats = {
	.f = cmd_show_stats_parsed,
	.data = NULL,
	.help_str = "show stats: data plane counters",
	.tokens = {
		(void *)&cmd_show_stats_show,
		(void *)&cmd_show_stats_stats,
		NULL,
	},
};

/* help */
struct cmd_help_result {
	cmdline_fixed_string_t help;
};

static void
cmd_help_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	(void)parsed_result;
	(void)data;

	cmdline_printf(cl,
		       "Library control:\n"
		       "  start                 start monitoring, resume traffic\n"
		       "  stop                  stop monitoring, pause traffic\n"
		       "  sample                one sampling pass, monitor stopped\n"
		       "Queries:\n"
		       "  show rings            state of every registered ring\n"
		       "  show ring <name>      state of one ring\n"
		       "  show warn             rings in WARN or CRITICAL\n"
		       "  show monitor          ticks, missed, generation\n"
		       "  show stats            data plane counters\n"
		       "Data plane:\n"
		       "  set drain <mpps>      drain rate, 0 = unlimited\n"
		       "  set rate <mpps>       synthetic enqueue rate\n"
		       "  set log on|off        event and library logs\n"
		       "Other:\n"
		       "  help                  this text\n"
		       "  quit / exit           leave\n"
		       "FULL/recovered events are logged only while monitoring is on\n");
}

cmdline_parse_token_string_t cmd_help_help =
	TOKEN_STRING_INITIALIZER(struct cmd_help_result, help, "help");
cmdline_parse_inst_t cmd_help = {
	.f = cmd_help_parsed,
	.data = NULL,
	.help_str = "help: show the command list",
	.tokens = {
		(void *)&cmd_help_help,
		NULL,
	},
};

/* quit */
struct cmd_quit_result {
	cmdline_fixed_string_t quit;
};

static void
cmd_quit_parsed(void *parsed_result, struct cmdline *cl, void *data)
{
	(void)parsed_result;
	(void)data;

	cmdline_quit(cl);
}

cmdline_parse_token_string_t cmd_quit_quit =
	TOKEN_STRING_INITIALIZER(struct cmd_quit_result, quit, "quit#exit");
cmdline_parse_inst_t cmd_quit = {
	.f = cmd_quit_parsed,
	.data = NULL,
	.help_str = "quit: leave the shell",
	.tokens = {
		(void *)&cmd_quit_quit,
		NULL,
	},
};

static cmdline_parse_ctx_t main_ctx[] = {
	(cmdline_parse_inst_t *)&cmd_start,
	(cmdline_parse_inst_t *)&cmd_stop,
	(cmdline_parse_inst_t *)&cmd_sample,
	(cmdline_parse_inst_t *)&cmd_set_drain,
	(cmdline_parse_inst_t *)&cmd_set_rate,
	(cmdline_parse_inst_t *)&cmd_set_log,
	(cmdline_parse_inst_t *)&cmd_show_rings,
	(cmdline_parse_inst_t *)&cmd_show_ring,
	(cmdline_parse_inst_t *)&cmd_show_warn,
	(cmdline_parse_inst_t *)&cmd_show_monitor,
	(cmdline_parse_inst_t *)&cmd_show_stats,
	(cmdline_parse_inst_t *)&cmd_help,
	(cmdline_parse_inst_t *)&cmd_quit,
	NULL,
};

/* ------------------------------------------------------------------ */
/* Setup                                                               */
/* ------------------------------------------------------------------ */

static void
usage(const char *prog)
{
	printf("Usage: %s [EAL options] -- [options]\n", prog);
	printf("Data source:\n");
	printf("  --nic             take over a port, one ring per RX queue\n");
	printf("  --port=N          NIC port id, default 0\n");
	printf("  --rxq=N           NIC RX queues and rings, default 1\n");
	printf("  --rings=N         synthetic rings, default 1\n");
	printf("  --ring-size=N     ring size, power of two, default %u\n",
	       (unsigned int)DEFAULT_RING_SIZE);
	printf("  --rate=N          synthetic enqueue rate in Mpps, default %u\n",
	       (unsigned int)DEFAULT_RATE_MPPS);
	printf("  --drain-mpps=N    initial drain rate, 0 = unlimited\n");
	printf("  --no-log          start with event and library logs disabled\n");
	printf("  --qi=KVARGS       extra queue_index parameters, for example\n");
	printf("                    \"predictor=ewma,interval_us=20\"\n");
	printf("Worker lcores are grouped adaptively: the first worker runs the\n");
	printf("monitor, the remaining ones become producer/drain pairs for\n");
	printf("contiguous ring blocks (one RX lcore per queue with --nic).\n");
	printf("Then type 'help' in the shell.\n");
}

static void
banner(unsigned int mon_lcore, uint32_t ring_size)
{
	uint16_t g;

	printf("\n");
	printf("=====================================================\n");
	printf(" Queue Index black-box test tool\n");
	printf("=====================================================\n");
	printf(" data source : %s\n", dp_nic ? "NIC" : "synthetic");
	if (dp_nic)
		printf(" port        : %u, %u ring(s) named qi_rxq_<n>\n",
		       (unsigned int)dp_port_id, (unsigned int)dp_nrings);
	else
		printf(" rings       : %u ring(s) named qi_ring_<n>, "
		       "size %u\n", (unsigned int)dp_nrings, ring_size);
	printf(" groups      : %u (adaptive, contiguous ring blocks)\n",
	       (unsigned int)dp_groups);
	for (g = 0; g < dp_groups; g++) {
		uint16_t first, count;

		group_range(g, &first, &count);
		if (dp_nic)
			printf("   group %-2u  : rings %u-%u   drain lcore %u\n",
			       (unsigned int)g, (unsigned int)first,
			       (unsigned int)(first + count - 1),
			       group_drain_lcore[g]);
		else
			printf("   group %-2u  : rings %u-%u   producer lcore %u"
			       "   drain lcore %u\n", (unsigned int)g,
			       (unsigned int)first,
			       (unsigned int)(first + count - 1),
			       group_prod_lcore[g],
			       group_drain_lcore[g]);
	}
	if (dp_nic) {
		printf(" rx lcores   :");
		for (g = 0; g < dp_nrings; g++)
			printf(" %u", dp_rx_lcore[g]);
		printf("\n");
	}
	printf(" monitor     : lcore %u, started with 'start'\n", mon_lcore);
	printf(" control     : lcore %u (main, runs this shell)\n",
	       (unsigned int)rte_get_main_lcore());
	printf(" logs        : %s (set log on|off)\n",
	       rte_atomic_load_explicit(&dp_log_on,
					rte_memory_order_relaxed) ?
	       "on" : "off");
	printf("-----------------------------------------------------\n");
	printf(" Suggested flow:\n");
	printf("   start\n");
	printf("   set drain 2          (create pressure)\n");
	printf("   show rings           (watch WARN before the full log)\n");
	printf("   show warn\n");
	printf("   set drain 0          (recover)\n");
	printf(" type 'help' for the full command list\n");
	printf("=====================================================\n");
}

static int
dp_pool_create(uint32_t nb_mbufs)
{
	dp_pool = rte_pktmbuf_pool_create("qi_mbuf_pool", nb_mbufs,
					  MBUF_CACHE, 0,
					  RTE_MBUF_DEFAULT_BUF_SIZE,
					  SOCKET_ID_ANY);
	if (dp_pool == NULL)
		return -1;

	return 0;
}

static int
dp_rings_create(const char *prefix, uint16_t n, uint32_t ring_size)
{
	uint16_t i;

	for (i = 0; i < n; i++) {
		snprintf(dp_rings[i].name, RTE_RING_NAMESIZE, "%s%u", prefix,
			 (unsigned int)i);
		dp_rings[i].ring = rte_ring_create(dp_rings[i].name, ring_size,
						   SOCKET_ID_ANY,
						   RING_F_SP_ENQ |
						   RING_F_SC_DEQ);
		if (dp_rings[i].ring == NULL)
			return -1;
	}

	dp_nrings = n;

	return 0;
}

static int
nic_port_setup(uint16_t port_id, uint16_t nb_rxq)
{
	struct rte_eth_dev_info dev_info;
	struct rte_eth_conf port_conf;
	uint16_t nb_rx_desc = DEFAULT_RX_DESC;
	uint16_t q;

	memset(&dev_info, 0, sizeof(dev_info));
	memset(&port_conf, 0, sizeof(port_conf));

	if (rte_eth_dev_info_get(port_id, &dev_info) != 0) {
		fprintf(stderr, "cannot get info of port %u\n",
			(unsigned int)port_id);
		return -1;
	}
	if (nb_rxq > dev_info.max_rx_queues) {
		fprintf(stderr, "port %u supports %u RX queues, %u requested\n",
			(unsigned int)port_id,
			(unsigned int)dev_info.max_rx_queues,
			(unsigned int)nb_rxq);
		return -1;
	}

	if (rte_eth_dev_configure(port_id, nb_rxq, 0, &port_conf) != 0) {
		fprintf(stderr, "cannot configure port %u\n",
			(unsigned int)port_id);
		return -1;
	}

	if (rte_eth_dev_adjust_nb_rx_tx_desc(port_id, &nb_rx_desc, NULL) != 0) {
		fprintf(stderr, "cannot adjust RX descriptors on port %u\n",
			(unsigned int)port_id);
		return -1;
	}

	for (q = 0; q < nb_rxq; q++) {
		if (rte_eth_rx_queue_setup(port_id, q, nb_rx_desc,
					   rte_eth_dev_socket_id(port_id),
					   NULL, dp_pool) != 0) {
			fprintf(stderr, "cannot setup RX queue %u of port %u\n",
				(unsigned int)q, (unsigned int)port_id);
			return -1;
		}
	}

	if (rte_eth_dev_start(port_id) != 0) {
		fprintf(stderr, "cannot start port %u\n",
			(unsigned int)port_id);
		return -1;
	}

	rte_eth_promiscuous_enable(port_id);

	return 0;
}

static void
signal_handler(int signum)
{
	if (signum == SIGINT || signum == SIGTERM) {
		printf("\n\nSignal %d received, preparing to exit...\n", signum);
		if (dp_shell != NULL)
			cmdline_quit(dp_shell);
	}
}

int
main(int argc, char **argv)
{
	uint32_t ring_size = DEFAULT_RING_SIZE;
	uint32_t rate_mpps = DEFAULT_RATE_MPPS;
	uint32_t drain_mpps = 0;
	uint16_t port_id = 0;
	uint16_t nr = 1;
	bool nic_mode = false;
	bool log_on = true;
	const char *extra = "";
	unsigned int mon_lcore, lcore_id;
	unsigned int avail[RTE_MAX_LCORE];
	uint32_t navail = 0, nb_mbufs, k;
	char kvargs[768];
	int ret, i;
	uint16_t q, g;

	ret = rte_eal_init(argc, argv);
	if (ret < 0)
		rte_exit(EXIT_FAILURE, "EAL initialization failed\n");

	argc -= ret;
	argv += ret;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--") == 0)
			continue;
		if (strcmp(argv[i], "--nic") == 0) {
			nic_mode = true;
		} else if (strncmp(argv[i], "--port=", 7) == 0) {
			port_id = (uint16_t)strtoul(argv[i] + 7, NULL, 10);
		} else if (strncmp(argv[i], "--rxq=", 6) == 0) {
			nr = (uint16_t)strtoul(argv[i] + 6, NULL, 10);
		} else if (strncmp(argv[i], "--rings=", 8) == 0) {
			nr = (uint16_t)strtoul(argv[i] + 8, NULL, 10);
		} else if (strncmp(argv[i], "--ring-size=", 12) == 0) {
			ring_size = (uint32_t)strtoul(argv[i] + 12, NULL, 10);
		} else if (strncmp(argv[i], "--rate=", 7) == 0) {
			rate_mpps = (uint32_t)strtoul(argv[i] + 7, NULL, 10);
		} else if (strncmp(argv[i], "--drain-mpps=", 13) == 0) {
			drain_mpps = (uint32_t)strtoul(argv[i] + 13, NULL, 10);
		} else if (strcmp(argv[i], "--no-log") == 0) {
			log_on = false;
		} else if (strncmp(argv[i], "--qi=", 5) == 0) {
			extra = argv[i] + 5;
		} else if (strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			rte_exit(EXIT_FAILURE, "unknown argument: %s\n",
				 argv[i]);
		}
	}

	if (ring_size < 64 || ring_size > (1u << 24))
		rte_exit(EXIT_FAILURE,
			 "ring size must be in [64, 16777216]\n");

	if ((ring_size & (ring_size - 1)) != 0) {
		uint32_t rounded = 64;

		while (rounded < ring_size)
			rounded <<= 1;
		printf("ring size %u rounded up to %u\n", ring_size, rounded);
		ring_size = rounded;
	}

	if (nr < 1 || nr > MAX_RINGS)
		rte_exit(EXIT_FAILURE, "rings/rxq must be in [1, %d]\n",
			 MAX_RINGS);

	if (rate_mpps < 1 || rate_mpps > 100)
		rte_exit(EXIT_FAILURE, "rate must be in [1, 100] Mpps\n");

	dp_hz = rte_get_tsc_hz();
	if (dp_hz == 0)
		rte_exit(EXIT_FAILURE, "invalid TSC frequency\n");
	dp_boot_ns = now_ns();
	dp_nic = nic_mode;
	dp_port_id = port_id;

	if (nic_mode && port_id >= rte_eth_dev_count_avail())
		rte_exit(EXIT_FAILURE, "port %u is not available (%u ports)\n",
			 (unsigned int)port_id,
			 (unsigned int)rte_eth_dev_count_avail());

	/*
	 * Hand the enabled worker lcores out automatically: the first one runs
	 * the monitor, the rest are split evenly between producers and drains
	 * (synthetic) or between RX queues and drains (NIC).
	 */
	RTE_LCORE_FOREACH_WORKER(lcore_id)
		avail[navail++] = lcore_id;

	if (navail < 1)
		rte_exit(EXIT_FAILURE, "need at least one worker lcore\n");
	mon_lcore = avail[0];

	if (nic_mode) {
		if (navail < (uint32_t)nr + 2)
			rte_exit(EXIT_FAILURE,
				 "need main + monitor + %u RX + 1 drain lcores\n",
				 (unsigned int)nr);

		for (q = 0; q < nr; q++)
			dp_rx_lcore[q] = avail[1 + q];

		dp_groups = (uint16_t)(navail - 1 - nr);
		if (dp_groups > nr)
			dp_groups = nr;
		for (g = 0; g < dp_groups; g++)
			group_drain_lcore[g] = avail[1 + nr + g];
	} else {
		if (navail < 3)
			rte_exit(EXIT_FAILURE,
				 "need at least 4 lcores (main + monitor + "
				 "producer + drain), use -l 0-3\n");

		dp_groups = (uint16_t)((navail - 1) / 2);
		if (dp_groups > nr)
			dp_groups = nr;
		for (g = 0; g < dp_groups; g++) {
			group_prod_lcore[g] = avail[1 + g];
			group_drain_lcore[g] = avail[1 + dp_groups + g];
		}
	}

	for (g = 0; g < dp_groups; g++)
		grp_args[g].group = g;

	nb_mbufs = (uint32_t)((uint64_t)ring_size * nr) + MBUF_OVERHEAD;
	if (nb_mbufs < MIN_MBUF_COUNT)
		nb_mbufs = MIN_MBUF_COUNT;

	if (dp_pool_create(nb_mbufs) != 0)
		rte_exit(EXIT_FAILURE,
			 "cannot create mbuf pool (%u mbufs)\n", nb_mbufs);

	if (dp_rings_create(nic_mode ? "qi_rxq_" : "qi_ring_", nr,
			    ring_size) != 0)
		rte_exit(EXIT_FAILURE, "cannot create rings\n");

	if (nic_mode && nic_port_setup(port_id, nr) != 0)
		rte_exit(EXIT_FAILURE, "cannot setup port %u\n",
			 (unsigned int)port_id);

	snprintf(kvargs, sizeof(kvargs),
		 "lcore=%u,sched=spin,interval_us=10,log=1,log_rate=1000%s%s",
		 mon_lcore, extra[0] != '\0' ? "," : "", extra);

	if (rte_qi_init(kvargs) != 0)
		rte_exit(EXIT_FAILURE,
			 "queue_index init failed (args: %s)\n", kvargs);

	for (q = 0; q < nr; q++) {
		if (rte_qi_ring_register(dp_rings[q].name, NULL) != 0)
			rte_exit(EXIT_FAILURE, "cannot register ring %s\n",
				 dp_rings[q].name);
	}

	rte_atomic_store_explicit(&dp_stop, 0, rte_memory_order_relaxed);
	rte_atomic_store_explicit(&dp_pause, 0, rte_memory_order_relaxed);
	rte_atomic_store_explicit(&dp_events, 0, rte_memory_order_relaxed);
	rte_atomic_store_explicit(&dp_log_on, log_on ? 1u : 0u,
				  rte_memory_order_relaxed);
	if (!log_on)
		rte_log_set_level_regexp("queue_index", 0);
	rte_atomic_store_explicit(&dp_drain_pps,
				  (uint64_t)drain_mpps * 1000000ULL,
				  rte_memory_order_relaxed);
	rte_atomic_store_explicit(&dp_prod_pps,
				  (uint64_t)rate_mpps * 1000000ULL,
				  rte_memory_order_relaxed);

	if (nic_mode) {
		for (q = 0; q < nr; q++) {
			rx_args[q].idx = (uint32_t)q;
			rx_args[q].port_id = port_id;
			rx_args[q].qid = q;

			if (rte_eal_remote_launch(nic_rx, &rx_args[q],
						  dp_rx_lcore[q]) != 0)
				rte_exit(EXIT_FAILURE,
					 "cannot start RX lcore %u\n",
					 dp_rx_lcore[q]);
			dp_worker[dp_nworker++] = dp_rx_lcore[q];
		}
	} else {
		for (g = 0; g < dp_groups; g++) {
			if (rte_eal_remote_launch(synth_producer,
						  &grp_args[g],
						  group_prod_lcore[g]) != 0)
				rte_exit(EXIT_FAILURE,
					 "cannot start producer lcore %u\n",
					 group_prod_lcore[g]);
			dp_worker[dp_nworker++] = group_prod_lcore[g];
		}
	}

	for (g = 0; g < dp_groups; g++) {
		if (rte_eal_remote_launch(dp_drain, &grp_args[g],
					  group_drain_lcore[g]) != 0)
			rte_exit(EXIT_FAILURE, "cannot start drain lcore %u\n",
				 group_drain_lcore[g]);
		dp_worker[dp_nworker++] = group_drain_lcore[g];
	}

	signal(SIGINT, signal_handler);
	signal(SIGTERM, signal_handler);

	banner(mon_lcore, ring_size);

	dp_shell = cmdline_stdin_new(main_ctx, SHELL_PROMPT);
	if (dp_shell == NULL)
		rte_exit(EXIT_FAILURE, "cannot create the cmdline instance\n");

	cmdline_interact(dp_shell);
	cmdline_stdin_exit(dp_shell);
	dp_shell = NULL;

	printf("stopping...\n");

	rte_qi_stop();
	for (q = 0; q < nr; q++)
		rte_qi_ring_unregister(dp_rings[q].name);
	rte_qi_fini();

	rte_atomic_store_explicit(&dp_stop, 1, rte_memory_order_release);
	for (k = 0; k < dp_nworker; k++)
		rte_eal_wait_lcore(dp_worker[k]);

	if (nic_mode) {
		rte_eth_dev_stop(port_id);
		rte_eth_dev_close(port_id);
	}

	for (q = 0; q < nr; q++)
		rte_ring_free(dp_rings[q].ring);
	rte_mempool_free(dp_pool);
	rte_eal_cleanup();

	return 0;
}
