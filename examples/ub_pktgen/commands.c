/* SPDX-License-Identifier: BSD-3-Clause
 * ub_pktgen — interactive command set (start / stop / stats / quit / help).
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>

#include <rte_cycles.h>

#include <cmdline_rdline.h>
#include <cmdline_parse.h>
#include <cmdline_parse_string.h>
#include <cmdline.h>

#include "ub_pktgen.h"
#include "commands.h"

/**********************************************************/
/* start — begin packet transmission */

struct cmd_start_result {
	cmdline_fixed_string_t start;
};

static void
cmd_start_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		 __rte_unused void *data)
{
	g_tx_on = 1;
	cmdline_printf(cl, "TX started\n");
}

cmdline_parse_token_string_t cmd_start_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_start_result, start, "start");

cmdline_parse_inst_t cmd_start = {
	.f = cmd_start_parsed,
	.data = NULL,
	.help_str = "start packet transmission",
	.tokens = {
		(void *)&cmd_start_tok,
		NULL,
	},
};

/**********************************************************/
/* stop — halt packet transmission */

struct cmd_stop_result {
	cmdline_fixed_string_t stop;
};

static void
cmd_stop_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		__rte_unused void *data)
{
	g_tx_on = 0;
	cmdline_printf(cl, "TX stopped\n");
}

cmdline_parse_token_string_t cmd_stop_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_stop_result, stop, "stop");

cmdline_parse_inst_t cmd_stop = {
	.f = cmd_stop_parsed,
	.data = NULL,
	.help_str = "stop packet transmission",
	.tokens = {
		(void *)&cmd_stop_tok,
		NULL,
	},
};

/**********************************************************/
/* stats — query TX counters and per-interval rate */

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
	uint64_t pkts, bytes, rxp;
	ub_pktgen_get_tx_stats(&pkts, &bytes);
	rxp = ub_pktgen_get_rx_pkts();
	uint64_t now = rte_rdtsc();

	double secs = last_tsc ? (double)(now - last_tsc) / rte_get_tsc_hz() : 0.0;
	double mpps = secs > 0 ? (double)(pkts - last_pkts) / secs / 1e6 : 0.0;
	double mbps = secs > 0 ? (double)(bytes - last_bytes) / secs * 8 / 1e6
			      : 0.0;

	cmdline_printf(cl,
		"RX packets=%" PRIu64 " TX packets=%" PRIu64 " bytes=%" PRIu64
		" state=%s %s=%u queues=%u | since-last: %.2f Mpps, %.2f Mbps\n",
		rxp, pkts, bytes, g_tx_on ? "on" : "off",
		g_nb_fwd_ports > 0 ? "forwarders" : "senders",
		g_cfg.nb_senders, g_nb_q, mpps, mbps);

	ub_pktgen_dump_util();

	last_pkts = pkts;
	last_bytes = bytes;
	last_tsc = now;
}

cmdline_parse_token_string_t cmd_stats_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_stats_result, stats, "stats");

cmdline_parse_inst_t cmd_stats = {
	.f = cmd_stats_parsed,
	.data = NULL,
	.help_str = "show TX packet/byte counters and rate",
	.tokens = {
		(void *)&cmd_stats_tok,
		NULL,
	},
};

/**********************************************************/
/* qstats — show per-queue TX packet counts (hash distribution) */

struct cmd_qstats_result {
	cmdline_fixed_string_t qstats;
};

static void
cmd_qstats_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		  __rte_unused void *data)
{
	ub_pktgen_dump_qstats();
}

cmdline_parse_token_string_t cmd_qstats_tok =
	TOKEN_STRING_INITIALIZER(struct cmd_qstats_result, qstats, "qstats");

cmdline_parse_inst_t cmd_qstats = {
	.f = cmd_qstats_parsed,
	.data = NULL,
	.help_str = "show hardware-RX and ub-TX per-queue packet counts and RX rates",
	.tokens = {
		(void *)&cmd_qstats_tok,
		NULL,
	},
};

/**********************************************************/
/* clear — reset TX and per-lcore utilization counters */

struct cmd_clear_result {
	cmdline_fixed_string_t clear;
};

static void
cmd_clear_parsed(__rte_unused void *parsed_result, struct cmdline *cl,
		 __rte_unused void *data)
{
	ub_pktgen_reset_counters();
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
	.help_str = "reset TX and per-lcore utilization counters",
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
	g_tx_on = 0;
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
		"ub_pktgen commands:\n"
		"  start      start packet transmission\n"
		"  stop       stop packet transmission\n"
		"  stats      show RX/TX counters and rate\n"
		"  qstats     show hardware-RX and ub-TX per-queue packet counts and RX rates\n"
		"  clear      reset TX and per-lcore utilization counters\n"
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
	(cmdline_parse_inst_t *)&cmd_stats,
	(cmdline_parse_inst_t *)&cmd_qstats,
	(cmdline_parse_inst_t *)&cmd_clear,
	(cmdline_parse_inst_t *)&cmd_quit,
	(cmdline_parse_inst_t *)&cmd_help,
	NULL,
};
