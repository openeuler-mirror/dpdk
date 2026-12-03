/* SPDX-License-Identifier: BSD-3-Clause
 * ub_pktgen — IPv4 LPM forward table (lookup forwarding mode).
 *
 * The table is loaded ONCE at startup from --table=<file>, before any
 * forwarder lcore is launched, and is immutable for the whole run. There
 * is no runtime reload: both the forwarding mode (hash vs lookup) and the
 * rule set are fixed at startup.
 *
 * Mapping: source or destination IPv4 prefix -> provider node index (the
 * rte_lpm next_hop). The rule file feeds two LPMs: src rules and dst rules
 * (a rule without the src/dst keyword is a dst rule). Lookup tries the src
 * LPM first and falls back to the dst LPM, so known heavy senders can
 * override the destination-based default split. The queue on that node is
 * NOT in the table: each forwarder hashes the flow into its own exclusively
 * owned queue block on that node.
 */

#ifndef _FWD_TABLE_H_
#define _FWD_TABLE_H_

#include <stdint.h>

#include <rte_common.h>
#include <rte_errno.h>
#include <rte_lpm.h>

/* Global table state. Built once at startup on the control lcore before
 * the workers launch; read-only afterwards, so the data path needs no
 * locking or snapshot machinery. */
struct fwd_table {
	struct rte_lpm *src_lpm; /* NULL = no src rule */
	struct rte_lpm *dst_lpm; /* NULL = no dst rule; both NULL = all miss */
};

extern struct fwd_table g_fwd_tbl;

/* Initialise the empty table (both LPMs NULL). */
int  fwd_table_init(void);
void fwd_table_deinit(void);

/* Parse a rule file and build the LPMs. Called once at startup; returns 0
 * on success, -1 on error (message printed to stderr). */
int  fwd_table_load_file(const char *path);

/* Hot-path lookup: source/destination IPv4 (host order) -> provider node
 * index. The src LPM has priority; the dst LPM is the fallback. A zero
 * address skips that field. Returns 0 and sets *pi on hit; -ENOENT on
 * miss. */
static inline int
fwd_table_lookup(uint32_t sip_host, uint32_t dip_host, uint32_t *pi)
{
	uint32_t hop;

	if (g_fwd_tbl.src_lpm && sip_host != 0 &&
	    rte_lpm_lookup(g_fwd_tbl.src_lpm, sip_host, &hop) == 0) {
		*pi = hop;
		return 0;
	}
	if (g_fwd_tbl.dst_lpm && dip_host != 0 &&
	    rte_lpm_lookup(g_fwd_tbl.dst_lpm, dip_host, &hop) == 0) {
		*pi = hop;
		return 0;
	}
	return -ENOENT;
}

#endif /* _FWD_TABLE_H_ */