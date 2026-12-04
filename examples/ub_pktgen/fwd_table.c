/* SPDX-License-Identifier: BSD-3-Clause
 * ub_pktgen — IPv4 LPM forward table implementation (lookup mode).
 *
 * Mapping semantics (agreed design):
 *   template rule  = [src|dst] <ip>[/depth] -> node <hostname|index>
 *                    (no keyword = dst, backward compatible)
 *   table value    = provider node index (uint32 next_hop in rte_lpm)
 *   lookup order   = src LPM first, dst LPM fallback
 *   queue choice   = NOT in the table: each forwarder hashes the flow into
 *                    its own exclusively owned queue block on that node.
 *
 * The table is built once at startup (before the workers launch) and is
 * never mutated afterwards, so the data path reads it without any locking.
 * There is no runtime hot reload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <arpa/inet.h>

#include <rte_lpm.h>
#include <rte_errno.h>

#include <rte_ub_ring.h>

#include "ub_pktgen.h"
#include "fwd_table.h"

struct fwd_table g_fwd_tbl;

#define FWD_TBL_NAME     "ub_pktgen_fwd_lpm"
#define FWD_TBL_MAX_RULES 256u
#define FWD_TBL_MAX_DEPTH RTE_LPM_MAX_DEPTH

/* One entry as parsed from the template (scratch, startup only). */
struct fwd_rule {
	uint32_t ip;         /* host-order rule network address */
	uint8_t  depth;      /* 1..32 */
	uint8_t  is_src;     /* 1 = src LPM, 0 = dst LPM */
	uint32_t pi;         /* provider node index */
};

/* ---- parsing ---- */

/* "a.b.c.d[/depth]" -> ip (host order), depth; returns 0 on success */
static int
parse_prefix(const char *in, uint32_t *ip, uint8_t *depth)
{
	char buf[64];
	char *slash;
	struct in_addr a;
	uint8_t d = 32;

	snprintf(buf, sizeof(buf), "%s", in);
	slash = strchr(buf, '/');
	if (slash) {
		char *end = NULL;
		unsigned long v = strtoul(slash + 1, &end, 10);

		if (!end || *end != '\0' || v == 0 || v > FWD_TBL_MAX_DEPTH)
			return -1;
		d = (uint8_t)v;
		*slash = '\0';
	}
	if (inet_pton(AF_INET, buf, &a) != 1)
		return -1;
	*ip = (uint32_t)ntohl(a.s_addr);
	*depth = d;
	return 0;
}

/* resolve "name" or "123" to a provider node index; -1 if not a provider */
static int
resolve_node(const char *name)
{
	/* numeric index: refers to the endpoint list; must be a provider
	 * (any endpoint that is not this user process). */
	char *end = NULL;
	unsigned long v = strtoul(name, &end, 10);

	if (end && *end == '\0' && *name != '\0' &&
	    v < rte_ub_ring_get_nb_nodes(g_ub)) {
		uint32_t idx = (uint32_t)v;
		char hn[64];

		if (rte_ub_ring_get_node_name(g_ub, idx, hn, sizeof(hn)) != 0)
			return -1;
		/* the user endpoint itself is never a valid target */
		uint32_t my_idx = 0;
		if (rte_ub_ring_get_node_index(g_ub, &my_idx) == 0 &&
		    idx == my_idx)
			return -1;
		return (int)idx;
	}

	/* hostname */
	uint32_t idx = 0;
	if (rte_ub_ring_get_peer_index(g_ub, name, &idx) != 0)
		return -1;
	return (int)idx;
}

/* ---- public API ---- */

int
fwd_table_init(void)
{
	g_fwd_tbl.src_lpm = NULL;
	g_fwd_tbl.dst_lpm = NULL;
	return 0;
}

void
fwd_table_deinit(void)
{
	if (g_fwd_tbl.src_lpm) {
		rte_lpm_free(g_fwd_tbl.src_lpm);
		g_fwd_tbl.src_lpm = NULL;
	}
	if (g_fwd_tbl.dst_lpm) {
		rte_lpm_free(g_fwd_tbl.dst_lpm);
		g_fwd_tbl.dst_lpm = NULL;
	}
}

int
fwd_table_load_file(const char *path)
{
	FILE *f = fopen(path, "r");
	char line[512];
	uint32_t lineno = 0;

	/* parse into a scratch rule list; only build the LPM on full success */
	struct fwd_rule rules[FWD_TBL_MAX_RULES];
	uint32_t nb_rules = 0;

	if (!f) {
		fprintf(stderr, "fwd_table: cannot open '%s'\n", path);
		return -1;
	}

	while (fgets(line, sizeof(line), f)) {
		lineno++;
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;
		if (*p == '#' || *p == '\0')
			continue;

		/* strip trailing newline/space */
		size_t len = strlen(p);
		while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r' ||
				   p[len - 1] == ' ' || p[len - 1] == '\t'))
			p[--len] = '\0';
		if (len == 0)
			continue;

		/* "[src|dst] <ip[/depth]> -> node <name|index>";
		 * no field keyword = dst (backward compatible) */
		uint8_t is_src = 0;
		char *rest = p;
		char kw[64];
		if (sscanf(p, "%63s", kw) == 1 &&
		    (strcmp(kw, "src") == 0 || strcmp(kw, "dst") == 0)) {
			is_src = (kw[0] == 's');
			rest = p + strlen(kw);
			while (*rest && isspace((unsigned char)*rest))
				rest++;
		}
		char arrow[8], node_kw[16], node[64];
		char prefix[64];
		if (sscanf(rest, "%63s %7s %15s %63s",
			   prefix, arrow, node_kw, node) != 4 ||
		    strcmp(node_kw, "node") != 0) {
			fprintf(stderr, "fwd_table: %s:%u bad syntax "
				"(expected '[src|dst] <ip[/depth]> -> node "
				"<name>'): %s\n", path, lineno, p);
			fclose(f);
			return -1;
		}
		if (strcmp(arrow, "->") != 0) {
			fprintf(stderr, "fwd_table: %s:%u expected '->': %s\n",
				path, lineno, p);
			fclose(f);
			return -1;
		}

		uint32_t ip;
		uint8_t depth;
		if (parse_prefix(prefix, &ip, &depth) != 0) {
			fprintf(stderr, "fwd_table: %s:%u bad prefix '%s'\n",
				path, lineno, prefix);
			fclose(f);
			return -1;
		}

		int pi = resolve_node(node);
		if (pi < 0) {
			fprintf(stderr, "fwd_table: %s:%u unknown node '%s' "
				"(not a provider)\n", path, lineno, node);
			fclose(f);
			return -1;
		}

		if (nb_rules >= FWD_TBL_MAX_RULES) {
			fprintf(stderr, "fwd_table: %s:%u too many rules "
				"(max %u)\n", path, lineno, FWD_TBL_MAX_RULES);
			fclose(f);
			return -1;
		}
		rules[nb_rules].ip = ip;
		rules[nb_rules].depth = depth;
		rules[nb_rules].is_src = is_src;
		rules[nb_rules].pi = (uint32_t)pi;
		nb_rules++;
	}
	fclose(f);

	/* empty file: keep the empty table (every lookup misses) */
	if (nb_rules == 0) {
		printf("fwd_table: loaded 0 rule(s) from %s (empty table)\n",
		       path);
		return 0;
	}

	/* build one LPM per field that has rules; on any failure free all
	 * and leave the table empty */
	struct rte_lpm_config cfg = {
		.max_rules = FWD_TBL_MAX_RULES,
		.number_tbl8s = 256,     /* /1../8 rules need tbl8s; ample here */
		.flags = 0,
	};
	struct rte_lpm *lpms[2] = { NULL, NULL }; /* [0]=src, [1]=dst */
	uint32_t nb[2] = { 0, 0 };

	/* is_src: 1=src, 0=dst; but lpms/nb are indexed [0]=src, [1]=dst,
	 * so the array index is !is_src (using is_src directly inverted the
	 * two tables and made src rules match on destination). */
	for (uint32_t i = 0; i < nb_rules; i++)
		nb[!rules[i].is_src]++;
	for (int f = 0; f < 2; f++) {
		if (nb[f] == 0)
			continue;
		lpms[f] = rte_lpm_create(f ? FWD_TBL_NAME "_dst" :
					     FWD_TBL_NAME "_src",
					 rte_socket_id(), &cfg);
		if (!lpms[f]) {
			fprintf(stderr, "fwd_table: %s lpm create failed "
				"(rte_errno=%d %s)\n", f ? "dst" : "src",
				rte_errno, rte_strerror(rte_errno));
			goto fail;
		}
	}
	for (uint32_t i = 0; i < nb_rules; i++) {
		const struct fwd_rule *r = &rules[i];

		if (rte_lpm_add(lpms[!r->is_src], r->ip, r->depth, r->pi) != 0) {
			fprintf(stderr, "fwd_table: %s lpm add %u.%u.%u.%u/%u "
				"failed (rte_errno=%d %s)\n",
				r->is_src ? "src" : "dst",
				(r->ip >> 24) & 0xff, (r->ip >> 16) & 0xff,
				(r->ip >> 8) & 0xff, r->ip & 0xff,
				r->depth, rte_errno, rte_strerror(rte_errno));
			goto fail;
		}
	}

	g_fwd_tbl.src_lpm = lpms[0];
	g_fwd_tbl.dst_lpm = lpms[1];
	printf("fwd_table: loaded %u rule(s) from %s (%u src, %u dst)\n",
	       nb_rules, path, nb[0], nb[1]);

	return 0;

fail:
	for (int f = 0; f < 2; f++)
		if (lpms[f])
			rte_lpm_free(lpms[f]);
	return -1;
}