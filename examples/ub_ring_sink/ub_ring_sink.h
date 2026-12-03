/* SPDX-License-Identifier: BSD-3-Clause
 * ub_ring_sink — provider-side sink over ub_ring.
 *
 * Provides ub_ring RX queues (provider role) and attaches the ub_ring
 * ethdev PMD, so a user-side generator (e.g. examples/ub_pktgen) can send
 * into it. One worker per RX queue polls rte_eth_rx_burst(), counts the
 * batch, and immediately frees (drops) every mbuf. A dedicated drain lcore
 * returns the freed buffers to the user's request ring. Statistics are
 * only printed on demand (stats / qstats), like testpmd.
 *
 * Consume mode (consume on|off, consume rate <mpps>) optionally caps each
 * worker's drain rate with a token bucket instead of draining at full
 * speed, so the RX rings fill up and back-pressure the user. The rate is a
 * float Mpps value per queue. Packets are still freed/returned, just at
 * the configured rate.
 *
 * Role: provider — the counterpart of ub_pktgen (user). The ethdev port is
 * RX-only: no TX queues.
 *
 * Run: ./dpdk-ub_ring_sink --no-huge -l 1-7 --nq=4 [--providers=master]
 *      [--users=worker1] [--region=region1] [--prefix=ubring]
 *      [--socket=0] [--numa=0] [--shared=0] [--share-level=super]
 *      [--burst=32] [--wait=0]
 *      lcore layout: first lcore = control (command line), then 1 drain
 *      lcore, then --nq RX workers (one queue each), then 1 queue_index
 *      monitor lcore.
 *      wait = max seconds to wait for the user endpoint at startup
 *      (0 = wait forever, the default).
 *      providers must list this host's hostname exactly once (this process
 *      is that provider endpoint); users must list exactly one user node.
 *      shared        = % of this provider's chunks in the shared slice
 *      share-level   = node|super (default super), same meaning as ub_ring
 *
 * Commands: start / stop / consume on|off / consume rate <mpps> / stats /
 *           qstats / qi / clear / quit / help
 */

#ifndef _UB_RING_SINK_H_
#define _UB_RING_SINK_H_

#include <stdint.h>
#include <signal.h>

#include <rte_common.h>
#include <rte_ethdev.h>
#include <rte_ub_ring.h>

#define UB_SINK_MAX_BURST   32
#define UB_SINK_NAME_MAX    64

/* retry period while waiting for the user endpoint at startup */
#define UB_SINK_RETRY_S     5

/* RX descriptors per ub queue (memcpy path for remote-provider buffers) */
#define UB_SINK_NB_RX_DESC  1024

/* Provider chunk geometry. chunk_elt_size must equal the user's TX mbuf
 * size (sizeof(rte_mbuf) + RTE_MBUF_DEFAULT_BUF_SIZE); the PMD validates
 * the RX mempool against it at rx_queue_setup(). */
#define UB_SINK_NB_CHUNKS     (8UL * 1024 * 1024)
/* RX ring depth must stay well below nb_chunks / nb_queues: the user
 * allocates a chunk before enqueuing and only reclaims it when a send fails
 * on a FULL ring, so if nq * depth >= nb_chunks the rings never fill and the
 * chunk pool exhausts first ("no free buffer" while rings are still empty).
 * 256K/queue keeps nq * depth << nb_chunks so ring-full back-pressure
 * throttles the sender while chunks are still available. */
#define UB_SINK_RX_RING_DEPTH (256UL * 1024)

/* Consume mode: instead of draining each RX ring at full speed (count +
 * immediate drop), a worker pulls packets at a capped rate (token bucket),
 * so the ring fills up and back-pressures the user. Rate is per queue, set
 * from the cmdline in float Mpps and stored internally as integer pps. */
#define UB_SINK_CONSUME_PPS_DEF 100000      /* 0.1 Mpps per queue default */
#define UB_SINK_CONSUME_PPS_MAX 100000000   /* 100 Mpps per queue cap */

/* Application configuration (populated from the command line before EAL). */
struct ub_sink_cfg {
	uint32_t nb_providers;
	char     providers[UB_RING_MAX_NODES][UB_SINK_NAME_MAX];
	uint32_t nb_users;
	char     users[UB_RING_MAX_NODES][UB_SINK_NAME_MAX];
	char     region[UB_SINK_NAME_MAX];
	char     prefix[UB_SINK_NAME_MAX];
	uint32_t nb_queues;      /* provider RX queues == RX worker lcores */
	uint32_t burst;          /* RX burst size (<= UB_SINK_MAX_BURST) */
	uint32_t socket_id;      /* ubsmem socket id for this node's shm */
	uint32_t numa_id;        /* ubsmem numa id for this node's shm */
	uint32_t shared_ratio;   /* % of chunks in the shared slice (0..100) */
	uint32_t share_level;    /* enum rte_ub_ring_share_level */
};

/* Per-queue statistics. Each RX worker writes only its own slot through
 * plain increments; the slot is cache-line aligned to avoid false sharing.
 * Readers (stats / qstats / the drain printer) sum across slots. */
struct ub_sink_queue_stats {
	uint64_t rx_pkts;       /* packets received on this queue */
	uint64_t rx_bytes;      /* sum of pkt_len on this queue */
	uint64_t loop_total;    /* outer-loop iterations */
	uint64_t loop_work;     /* iterations that received packets */
} __rte_cache_aligned;

extern struct ub_sink_cfg g_cfg;
extern volatile sig_atomic_t g_running; /* whole-app exit flag */
extern volatile sig_atomic_t g_rx_on;   /* RX on/off, set by the cmdline */
extern volatile sig_atomic_t g_consume_on;  /* consume (rate-limit) mode */
extern volatile uint64_t g_consume_pps;     /* target pps/queue (from Mpps) */
extern struct ub_sink_queue_stats g_qst[UB_RING_MAX_QUEUES];
extern struct rte_ub_ring_handle *g_ub;
extern int g_port_id;                   /* ub_ring ethdev port id */

/* provider init (ub_ring provider + ethdev attach/configure/start) */
int  ub_sink_init(void);
void ub_sink_cleanup(void);

/* aggregate RX counters across all queues (live snapshot) */
void ub_sink_get_stats(uint64_t *pkts, uint64_t *bytes);
void ub_sink_reset_counters(void);
void ub_sink_dump_qstats(void);

/* worker entry points (launched on non-main lcores) */
int rx_worker(void *arg);       /* arg = queue id as (void *)(uintptr_t) */
int drain_worker(void *arg);    /* arg = pointer to the ethdev port id */

#endif /* _UB_RING_SINK_H_ */
