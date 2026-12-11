HINIC3 poll mode driver
=====================

This is a demo. As the DPDK framework lacks a mechanism for querying 
PMD private load parameters, documentation must be released alongside 
the open-source code to inform users of the supported private load parameters and their usage.

Driver options
^^^^^^^^^^^^^^

- ``rx_empty_threshold`` parameter [int]
Set the threshold for consecutive empty receive polls. When the number of 
empty polls reaches this value within a short interval, the driver will 
skip the current receive cycle to reduce CPU overhead.
- ``tx_free_loop`` parameter [int]
Set the maximum number of retry attempts for reclaiming TX descriptors.
If the required space is not available after this many attempts, the driver
will stop transmitting the current batch to avoid CPU starvation.
- ``tx_pending_limit`` parameter [int]
Set the threshold for the number of coalesced packets in the Tx queue, unit is packets.
Note: The configured value must be a multiple of 8.
- ``tx_coalescing_time`` parameter [int]
Set the threshold for the number of coalesced time in the Tx queue, unit is us.
Note: The configured value must be a multiple of 5.
- ``rx_cqe_coalesce_num`` parameter [int]
Set the threshold for the number of coalesced packets in the Rx queue, unit is packets.
Note: The configured value must be a multiple of 8.
- ``rx_cqe_timer_loop`` parameter [int]
Set the threshold for the number of coalesced time in the Rx queue, unit is us.
Note: The configured value must be a multiple of 5.
- ``rx_cqe_compact_en`` parameter [int]
Set to 0 to disable RX CQE and packet coalescing delivery. This feature is enabled by default.
- ``rx_sw_rss`` parameter [int]
Set to non-zero to enable software RSS dispatch: packets are received from hardware
first, then hashed and spread into target queues by software. The hardware receive path
is chosen by ``rx_cqe_compact_en`` (compact cqe or separate cqe). Disabled by default.
- ``sw_rss_flush_us`` parameter [int]
Set the threshold for the number of coalesced time in the SW RSS cache, unit is us.
Default value is 10us. Note: The configured value must be a multiple of 5.
- ``rx_dma_align`` parameter [int]
Set the RX DMA address alignment or direct offset.
0: disable (no alignment/offset).
64, 128, 256, 512: align the DMA start address to the specified byte boundary (alignment mode).
1..15: shift the DMA start address forward by exactly this many bytes (direct offset mode), useful for PCIe burst experiments on x86.
Note: In offset mode, queue setup reserves N bytes of data room (N = offset value); in alignment mode, it reserves (N-1) bytes.
Both normal and vector rearm paths apply the chosen offset. The sp560 compact CQE handling keys off rx_dma_align being non-zero for consistency.
- ``rss_hash_engine`` parameter [int]
Set the RSS hash calculation engine type.
Note: Value 0 selects XOR-based hash, value 1 selects Toeplitz hash.
