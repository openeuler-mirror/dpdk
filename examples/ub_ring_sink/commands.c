/* SPDX-License-Identifier: BSD-3-Clause
 * ub_ring_sink — interactive command set (start / stop / consume on|off /
 * consume rate <mpps> / stats / qstats / clear / quit / help).
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include <rte_cycles.h>
#include <rte_queue_index.h>

#include <cmdline_rdline.h>
#include <cmdline_parse.h>
#include <cmdline_parse_string.h>
#include <cmdline.h>

#include "ub_ring_sink.h"
#include "commands.h"

/**********************************************************/
/* start — begin receiving from the ub ring */

struct cmd_start_result {
	cmdline_fixed_string_t start;
};

static void
cmd_start_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		 __rte_unused void *data)
{
	g_rx_on = 1;
	cmdline_printf(cl, "RX started\n");
}

cmdline_parse_token_string_t cmd_start_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_start_result, start, "start");

cmdline_parse_inst_t cmd_start = {
	.f = cmd_start_parsed,
	.data = NULL,
	.help_str = "start receiving (dropping) packets",
	.tokens = {
		(void *)&cmd_start_tok,
		NULL,
	},
};

/**********************************************************/
/* stop — halt receiving */

struct cmd_stop_result {
	cmdline_fixed_string_t stop;
};

static void
cmd_stop_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		__rte_unused void *data)
{
	g_rx_on = 0;
	cmdline_printf(cl, "RX stopped\n");
}

cmdline_parse_token_string_t cmd_stop_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_stop_result, stop, "stop");

cmdline_parse_inst_t cmd_stop = {
	.f = cmd_stop_parsed,
	.data = NULL,
	.help_str = "stop receiving packets",
	.tokens = {
		(void *)&cmd_stop_tok,
		NULL,
	},
};

/**********************************************************/
/* consume on|off — toggle rate-limited consumption */

struct cmd_consume_result {
	cmdline_fixed_string_t consume;
	cmdline_fixed_string_t state;
};

static void
cmd_consume_parsed(void *parsed_result, struct cmdline *cl,
		   __rte_unused void *data)
{
	struct cmd_consume_result *res = parsed_result;
	int on = strcmp(res->state, "on") == 0;

	g_consume_on = on;
	cmdline_printf(cl, "consume mode %s (rate=%.6f Mpps/queue)\n",
		       on ? "on" : "off", (double)g_consume_pps / 1e6);
}

cmdline_parse_token_string_t cmd_consume_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_consume_result, consume, "consume");
cmdline_parse_token_string_t cmd_consume_state =
	TOKEN_STRING_INITIALIZER(struct cmd_consume_result, state, "on#off");

cmdline_parse_inst_t cmd_consume = {
	.f = cmd_consume_parsed,
	.data = NULL,
	.help_str = "consume on|off: rate-limited consumption instead of "
		   "full-speed drop",
	.tokens = {
		(void *)&cmd_consume_tok,
		(void *)&cmd_consume_state,
		NULL,
	},
};

/**********************************************************/
/* consume rate <mpps> — set the per-queue consumption rate (float Mpps) */

struct cmd_consume_rate_result {
	cmdline_fixed_string_t consume;
	cmdline_fixed_string_t rate;
	cmdline_fixed_string_t mpps;   /* float text, parsed with strtod */
};

static void
cmd_consume_rate_parsed(void *parsed_result, struct cmdline *cl,
			__rte_unused void *data)
{
	struct cmd_consume_rate_result *res = parsed_result;
	double max = (double)UB_SINK_CONSUME_PPS_MAX / 1e6;
	char *end = NULL;
	double mpps = strtod(res->mpps, &end);

	/* !(mpps > 0) also rejects NaN; mpps > max rejects inf */
	if (end == res->mpps || *end != '\0' || !(mpps > 0.0) || mpps > max) {
		cmdline_printf(cl, "bad rate: need 0 < mpps <= %g (float)\n",
			       max);
		return;
	}
	uint64_t pps = (uint64_t)(mpps * 1e6 + 0.5);
	if (pps < 1) {
		cmdline_printf(cl, "rate too small (>= 0.000001 Mpps)\n");
		return;
	}
	g_consume_pps = pps;
	cmdline_printf(cl, "consume rate=%.6f Mpps/queue%s\n",
		       (double)pps / 1e6,
		       g_consume_on ? "" : " (consume mode is off)");
}

cmdline_parse_token_string_t cmd_consume_rate_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_consume_rate_result, consume,
				 "consume");
cmdline_parse_token_string_t cmd_consume_rate_kw =
	TOKEN_STRING_INITIALIZER(struct cmd_consume_rate_result, rate, "rate");
cmdline_parse_token_string_t cmd_consume_rate_mpps =
	TOKEN_STRING_INITIALIZER(struct cmd_consume_rate_result, mpps, NULL);

cmdline_parse_inst_t cmd_consume_rate = {
	.f = cmd_consume_rate_parsed,
	.data = NULL,
	.help_str = "consume rate <mpps>: per-queue consumption rate "
		   "(float Mpps)",
	.tokens = {
		(void *)&cmd_consume_rate_tok,
		(void *)&cmd_consume_rate_kw,
		(void *)&cmd_consume_rate_mpps,
		NULL,
	},
};

/**********************************************************/
/* stats — aggregate RX counters and rate since the last stats call */

/* per-interval rate state; shared with the clear command */
static uint64_t last_pkts;
static uint64_t last_bytes;
static uint64_t last_tsc;

struct cmd_stats_result {
	cmdline_fixed_string_t stats;
};

static void
cmd_stats_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		 __rte_unused void *data)
{
	uint64_t pkts, bytes;
	uint64_t now = rte_rdtsc();

	ub_sink_get_stats(&pkts, &bytes);

	double secs = last_tsc ? (double)(now - last_tsc) / rte_get_tsc_hz()
			       : 0.0;
	double mpps = secs > 0 ? (double)(pkts - last_pkts) / secs / 1e6 : 0.0;
	double gbps = secs > 0 ? (double)(bytes - last_bytes) * 8 / secs / 1e9
			       : 0.0;

	cmdline_printf(cl,
		"RX packets=%" PRIu64 " bytes=%" PRIu64 " dropped=%" PRIu64
		" state=%s queues=%u | since-last: %.2f Mpps, %.2f Gbps\n",
		pkts, bytes, pkts, g_rx_on ? "on" : "off", g_cfg.nb_queues,
		mpps, gbps);
	cmdline_printf(cl, "consume=%s rate=%.6f Mpps/queue\n",
		       g_consume_on ? "on" : "off",
		       (double)g_consume_pps / 1e6);

	last_pkts = pkts;
	last_bytes = bytes;
	last_tsc = now;
}

cmdline_parse_token_string_t cmd_stats_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_stats_result, stats, "stats");

cmdline_parse_inst_t cmd_stats = {
	.f = cmd_stats_parsed,
	.data = NULL,
	.help_str = "show RX packet/byte counters and rate",
	.tokens = {
		(void *)&cmd_stats_tok,
		NULL,
	},
};

/**********************************************************/
/* qstats — per-queue RX counters, busy% and ub port drops */

struct cmd_qstats_result {
	cmdline_fixed_string_t qstats;
};

static void
cmd_qstats_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		  __rte_unused void *data)
{
	ub_sink_dump_qstats();
}

cmdline_parse_token_string_t cmd_qstats_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_qstats_result, qstats, "qstats");

cmdline_parse_inst_t cmd_qstats = {
	.f = cmd_qstats_parsed,
	.data = NULL,
	.help_str = "show per-queue RX counters, busy% and ub port drops",
	.tokens = {
		(void *)&cmd_qstats_tok,
		NULL,
	},
};

/**********************************************************/
/* qi — queue_index rx ring pressure state */

struct cmd_qi_result {
	cmdline_fixed_string_t qi;
};

static const char *
qi_state_name(enum rte_qi_state s)
{
	switch (s) {
	case RTE_QI_OK:       return "OK";
	case RTE_QI_WARN:     return "WARN";
	case RTE_QI_CRITICAL: return "CRIT";
	default:              return "UNKNOWN";
	}
}

static void
cmd_qi_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
	      __rte_unused void *data)
{
	struct rte_qi_monitor_status ms;
	struct rte_qi_ring_state st;
	uint32_t idx;

	if (rte_qi_monitor_status(&ms) != 0) {
		cmdline_printf(cl, "queue_index not initialized\n");
		return;
	}

	cmdline_printf(cl,
		"queue_index: lcore=%u running=%u rings=%u ticks=%" PRIu64
		" sample_errors=%" PRIu64 "\n",
		ms.lcore, ms.running, ms.registered, ms.ticks,
		ms.sample_errors);
	cmdline_printf(cl,
		"  ring         state    occupancy    net_pps        eta   alarms\n");

	for (idx = 0; idx < RTE_QI_MAX_RINGS; idx++) {
		char eta[32];

		if (rte_qi_state_get_by_idx(idx, &st) != 0)
			continue;
		if (st.eta_us == RTE_QI_ETA_INFINITE)
			snprintf(eta, sizeof(eta), "inf");
		else
			snprintf(eta, sizeof(eta), "%" PRIu64 "us", st.eta_us);
		cmdline_printf(cl,
			"  %-12s %-7s %6u/%-6u %10" PRIu64 " %10s %8" PRIu64 "\n",
			st.name, qi_state_name(st.state), st.count_hi,
			st.capacity, st.net_pps, eta, st.alarm_count);
	}
}

cmdline_parse_token_string_t cmd_qi_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_qi_result, qi, "qi");

cmdline_parse_inst_t cmd_qi = {
	.f = cmd_qi_parsed,
	.data = NULL,
	.help_str = "show queue_index rx ring pressure state",
	.tokens = {
		(void *)&cmd_qi_tok,
		NULL,
	},
};

/**********************************************************/
/* clear — reset RX counters */

struct cmd_clear_result {
	cmdline_fixed_string_t clear;
};

static void
cmd_clear_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		 __rte_unused void *data)
{
	ub_sink_reset_counters();
	last_pkts = 0;
	last_bytes = 0;
	last_tsc = 0;
	cmdline_printf(cl, "counters cleared\n");
}

cmdline_parse_token_string_t cmd_clear_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_clear_result, clear, "clear");

cmdline_parse_inst_t cmd_clear = {
	.f = cmd_clear_parsed,
	.data = NULL,
	.help_str = "reset RX counters",
	.tokens = {
		(void *)&cmd_clear_tok,
		NULL,
	},
};

/**********************************************************/
/* quit — stop workers and exit */

struct cmd_quit_result {
	cmdline_fixed_string_t quit;
};

static void
cmd_quit_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		__rte_unused void *data)
{
	cmdline_printf(cl, "shutting down...\n");
	g_rx_on = 0;
	g_running = 0;
	cmdline_quit(cl);
}

cmdline_parse_token_string_t cmd_quit_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_quit_result, quit, "quit");

cmdline_parse_inst_t cmd_quit = {
	.f = cmd_quit_parsed,
	.data = NULL,
	.help_str = "exit the application",
	.tokens = {
		(void *)&cmd_quit_tok,
		NULL,
	},
};

/**********************************************************/
/* help — list commands */

struct cmd_help_result {
	cmdline_fixed_string_t help;
};

static void
cmd_help_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		__rte_unused void *data)
{
	cmdline_printf(cl,
		"ub_ring_sink commands:\n"
		"  start      start receiving (and dropping) packets\n"
		"  stop       stop receiving packets\n"
		"  consume on|off      rate-limited consumption vs full-speed drop\n"
		"  consume rate <mpps> set per-queue consumption rate (float Mpps)\n"
		"  stats      show aggregate RX counters and rate\n"
		"  qstats     show per-queue RX counters, busy%% and ub drops\n"
		"  qi         show queue_index rx ring pressure state\n"
		"  clear      reset RX counters\n"
		"  quit       exit the application\n"
		"  help       show this help\n");
}

cmdline_parse_token_string_t cmd_help_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_help_result, help, "help");

cmdline_parse_inst_t cmd_help = {
	.f = cmd_help_parsed,
	.data = NULL,
	.help_str = "show help",
	.tokens = {
		(void *)&cmd_help_tok,
		NULL,
	},
};

/**********************************************************/
/* context (NULL-terminated command table) */

cmdline_parse_ctx_t main_ctx[] = {
	(cmdline_parse_inst_t *)&cmd_start,
	(cmdline_parse_inst_t *)&cmd_stop,
	(cmdline_parse_inst_t *)&cmd_consume,
	(cmdline_parse_inst_t *)&cmd_consume_rate,
	(cmdline_parse_inst_t *)&cmd_stats,
	(cmdline_parse_inst_t *)&cmd_qstats,
	(cmdline_parse_inst_t *)&cmd_qi,
	(cmdline_parse_inst_t *)&cmd_clear,
	(cmdline_parse_inst_t *)&cmd_quit,
	(cmdline_parse_inst_t *)&cmd_help,
	NULL,
};
