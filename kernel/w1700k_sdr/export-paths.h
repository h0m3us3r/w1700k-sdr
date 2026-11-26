/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Which path the export's next datagram leaves by, when it has two
 * (W1700K_SDR_EXPORT_PLAN). Arithmetic only, built into the module and into the
 * host test (tests/export-paths-test.c), as pump.c is.
 *
 * A path counts what it has carried as time at its link's rate (used_ns), and
 * a datagram goes to the usable path that has used the least. Paths of equal
 * links take turns; a link of twice the rate takes twice the datagrams. A path
 * that stood still (its link down, its queue full) goes on from at most
 * SDR_PATHS_EVEN_NS behind the other: it does not make up the time later as a
 * burst. A path with a rate of its own (bytes_per_s) takes no more than that,
 * running at most SDR_PATHS_BURST_NS ahead of it.
 */
#ifndef W1700K_SDR_EXPORT_PATHS_H
#define W1700K_SDR_EXPORT_PATHS_H
#ifdef __KERNEL__
#include <linux/types.h>
#endif

#define SDR_PATHS_BURST_NS 200000ULL		/* what a path may run ahead of its link's rate */
#define SDR_PATHS_EVEN_NS 1000000ULL		/* of its link's time, the most a path falls behind another */
#define SDR_PATHS_UNKNOWN (10000ULL * 125000)	/* bytes/s of a path with no rate, where paths are compared */
/* A datagram on the wire beyond its UDP payload: UDP (8), IPv4 (20), Ethernet (14), FCS (4),
 * preamble (8) and the inter-frame gap (12). */
#define SDR_PATHS_WIRE 66U

struct sdr_path_rate {
	u64 bytes_per_s;	/* its link's rate; 0: none of its own */
	u64 due_ns;		/* when its next datagram may leave at that rate */
	u64 used_ns;		/* what it has carried, as time at that rate */
};

/*
 * The path the next datagram leaves by, of `paths`: of those set in `usable`
 * (port up with its link, queue not full) whose link has room `now`, the one
 * that has used the least. -1: none. *floor: where a path's count goes on from
 * at the least (sdr_paths_used).
 */
int sdr_paths_pick(const struct sdr_path_rate *rates, unsigned int paths, unsigned int usable,
		   u64 now, u64 *floor);

/* A datagram of `payload` UDP payload bytes left by the path at `now`. */
void sdr_paths_used(struct sdr_path_rate *rate, u32 payload, u64 now, u64 floor);
#endif
