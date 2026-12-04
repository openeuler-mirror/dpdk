/* SPDX-License-Identifier: BSD-3-Clause
 * ub_pktgen — random eth+ipv4+udp packet generator over UB ring (user role).
 * Shared state and function declarations used across main.c / pktgen.c /
 * commands.c.
 */

#ifndef _UB_PKTGEN_H_
#define _UB_PKTGEN_H_

#include <stdint.h>
#include <signal.h>

#include <rte_common.h>
#include <rte_ethdev.h>
#include <rte_ub_ring.h>

#define UB_PKTGEN_MAX_BURST   32
#define UB_PKTGEN_NAME_MAX    64

/* fixed header overhead of the generated frame: eth(14) + ipv4(20) + udp(8) */
#define UB_PKTGEN_HDR_LEN     42

/* default random frame length bounds (Ethernet min frame .. MTU) */
#define UB_PKTGEN_MIN_FRAME   64
#define UB_PKTGEN_MAX_FRAME   1500

/* RX descriptor count per physical-NIC RX queue (forward mode) */
#define UB_PKTGEN_NB_RX_DESC  1024

/* forward-mode 5-tuple hash algorithms (--hash=) */
enum ub_pktgen_hash {
	UB_PKTGEN_HASH_RSS = 0,   /* default: DPDK rte_softrss() Toeplitz hash */
	UB_PKTGEN_HASH_XOR,       /* fold the 5-tuple fields with XOR */
	UB_PKTGEN_HASH_CRC,       /* DPDK rte_hash_crc() (CRC32c, HW-accelerated) */
	UB_PKTGEN_HASH_JHASH,     /* DPDK rte_jhash() (Jenkins lookup3) */
};

/* Application configuration (populated from CLI before rte_eal_init). */
struct ub_pktgen_cfg {
	uint32_t nb_providers;
	char     providers[UB_RING_MAX_NODES][UB_PKTGEN_NAME_MAX];
	uint32_t nb_users;
	char     users[UB_RING_MAX_NODES][UB_PKTGEN_NAME_MAX];
	char     region[UB_PKTGEN_NAME_MAX];
	char     prefix[UB_PKTGEN_NAME_MAX];
	uint32_t nb_flush;      /* flush lcores; each owns a disjoint queue block */
	uint32_t nb_senders;    /* TX lcores (senders or forwarders) */
	uint32_t min_frame;     /* min total frame length (bytes) */
	uint32_t max_frame;     /* max total frame length (bytes) */
	uint32_t burst;         /* TX burst size (<= UB_PKTGEN_MAX_BURST) */
	uint32_t hash;          /* 5-tuple hash alg (enum ub_pktgen_hash) */
};

/* Argument passed to each flush lcore: owns queues [q0, q0+nq_own).
 * Each queue is owned by exactly one flush lcore (shm tx_ring is SP/SC). */
struct flush_arg {
	uint32_t q0;            /* first owned queue */
	uint32_t nq_own;        /* number of owned queues (0 = idle) */
};

/* Argument passed to each sender lcore: owns ub TX queues [q0, q0+nq_own).
 * Each ub TX queue has exactly one allocating sender (per-queue data rings
 * are MP/SC), so the sender hashes each packet's 4-tuple only within its
 * own block. */
struct sender_arg {
	int port_id;
	struct rte_mempool *mp;
	uint32_t q0;            /* first owned ub TX queue */
	uint32_t nq_own;        /* number of owned ub TX queues */
};

/* Argument passed to each forwarder lcore (physical NIC RX -> ub port TX).
 * Queue assignment depends on the forwarding mode, which is fixed at startup:
 *
 * Hash mode (default): the forwarder owns the contiguous GLOBAL ub queue
 * block [q0, q0+nq_own) and hashes each packet's 5-tuple into it. Blocks are
 * split per physical port first, then per forwarder of that port, so no two
 * forwarders share a queue (per-queue data rings are MP/SC).
 *
 * Lookup mode (--table=<file>): the forwarder owns a contiguous queue block
 * on EVERY provider node: qbase[pi]..qbase[pi]+nqown[pi]-1. The LPM table
 * resolves a packet's destination IPv4 to a provider node index pi; the
 * forwarder then hashes the flow into its own block on that node. nqown[pi]
 * is always >= 1 because the forwarder count is capped by the smallest
 * provider's queue count at startup. This keeps the ub_ring "exactly one
 * allocating sender per queue" contract.
 *
 * Several physical ports may be forwarded at once: each forwarder polls one
 * (port, queue) pair, identified for statistics by the flat index rx_idx. */
struct forwarder_arg {
	int      rx_port;   /* physical NIC port id */
	uint16_t rx_q;      /* physical NIC RX queue */
	uint32_t rx_idx;    /* flat RX queue index across all forward ports */
	int      tx_port;   /* ub_ring ethdev port id */
	uint32_t q0;        /* hash mode: first owned global ub TX queue */
	uint32_t nq_own;    /* hash mode: number of owned ub TX queues */
	uint32_t qbase[UB_RING_MAX_NODES]; /* lookup mode: first owned ub queue per provider */
	uint32_t nqown[UB_RING_MAX_NODES]; /* lookup mode: owned queue count per provider */
};

/* Per-lcore statistics. Each worker lcore only writes its own slot through
 * plain (non-atomic) increments, so there is no cross-lcore cache-line
 * contention; the slot is cache-line aligned to avoid false sharing.
 * Readers (stats / qstats / teardown dump) sum across all lcores. */
struct ub_pktgen_lcore_stats {
	uint64_t loop_total;    /* outer-loop iterations */
	uint64_t loop_work;     /* iterations that did effective work */
	uint64_t tx_pkts;       /* packets TX'd by this lcore */
	uint64_t tx_bytes;      /* bytes TX'd by this lcore */
	uint64_t tx_pkts_q[UB_RING_MAX_QUEUES]; /* per-ub-TX-queue packets */
	uint64_t tx_drop_q[UB_RING_MAX_QUEUES]; /* per-ub-TX-queue TX drops */
	uint64_t rx_pkts;       /* packets RX'd from hardware by this lcore */
	uint64_t rx_pkts_q[UB_RING_MAX_QUEUES]; /* per-hardware-RX-queue packets */
	uint64_t rx_burst_sizes[UB_PKTGEN_MAX_BURST + 1]; /* RX burst size histogram */
	uint64_t tbl_hits;      /* forwarder: LPM lookup hits */
	uint64_t tbl_miss;      /* forwarder: LPM lookup misses (dropped) */
	uint64_t cls_src_lo;    /* forwarder: hit packets with src < 128.0.0.0 */
	uint64_t cls_src_hi;    /* forwarder: hit packets with src >= 128.0.0.0 */
	char role[20];
} __rte_cache_aligned;

extern struct ub_pktgen_cfg g_cfg;

/* Per-lcore statistics slots (one per worker lcore); each worker writes only
 * its own slot, readers aggregate across all lcores. */
extern struct ub_pktgen_lcore_stats g_ls[RTE_MAX_LCORE];

extern volatile sig_atomic_t g_running; /* whole-app exit flag */
extern volatile sig_atomic_t g_tx_on;   /* TX on/off, set by cmdline */

extern struct rte_ub_ring_handle *g_ub;
extern int g_port_id;                   /* ub_ring ethdev port id */
extern int g_lookup_mode;               /* 1 = LPM lookup forwarding
					 * (fixed at startup by --table=<file>) */
extern int g_fwd_ports[RTE_MAX_ETHPORTS];        /* physical NIC ports */
extern uint32_t g_nb_fwd_ports;                  /* 0 = pktgen mode */
extern uint32_t g_nb_rxq_port[RTE_MAX_ETHPORTS]; /* RX queues per NIC port */
extern uint32_t g_nb_q;                 /* total TX/RX queues */
extern uint32_t g_nb_rxq;               /* hardware RX queues (0 = pktgen) */

/* forwarder assignment, in launch order (also drives the qstats RX->TX map) */
extern struct forwarder_arg g_fwd_args[RTE_MAX_LCORE];

/* lookup-forward: provider node indexes and per-forwarder queue blocks */
extern uint32_t g_prov_cnt;                      /* number of provider nodes */
extern uint32_t g_prov_idx[UB_RING_MAX_NODES];   /* provider endpoint indexes */
extern uint32_t g_nb_fwd_workers;                /* forwarder lcore count */

/* fwd_table (lookup-forward LPM mapping) */
int  fwd_table_init(void);
void fwd_table_deinit(void);
int  fwd_table_load_file(const char *path);

/* ub_ring (user role) init + ethdev attach/start */
int  ub_pktgen_init(void);
void ub_pktgen_cleanup(void);

/* worker entry points (launched on non-main lcores) */
int flush_worker(void *arg);
int collect_worker(void *arg);
int sender(void *arg);
int forwarder(void *arg);

/* per-lcore busy-loop accounting (work loops / total loops). Each worker
 * lcore increments its own slot; ub_pktgen_dump_util() prints them all. */
void ub_pktgen_set_lcore_role(unsigned int lcore, const char *role);
void ub_pktgen_dump_util(void);
void ub_pktgen_dump_qstats(void);
void ub_pktgen_reset_counters(void);

/* Aggregate TX counters across all lcores (live snapshot for the stats
 * command; reads aligned uint64_t, so it is safe while workers run). */
void ub_pktgen_get_tx_stats(uint64_t *pkts, uint64_t *bytes);
uint64_t ub_pktgen_get_rx_pkts(void);

#endif /* _UB_PKTGEN_H_ */
