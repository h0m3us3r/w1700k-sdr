/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef W1700K_SDR_EXPORT_H
#define W1700K_SDR_EXPORT_H

#include <linux/types.h>
#include "w1700k_sdr.h"
#include "export-paths.h"

struct page;
struct net_device;
struct task_struct;

/* What the export needs of the stream ring header. */
struct sdr_dma_stream_header_view {
	const u64 *completed;
	const __u32 *ctrl;
	u32 slots, slices, slice_bytes, header_bytes;
};

/* One port the export sends by, and what it has sent. */
struct sdr_export_path {
	struct net_device *dev;
	struct w1700k_sdr_stream_export cfg;	/* its addresses, ports and MAC */
	u16 queue;			/* its port's transmit queue */
	u16 port_next;
	u64 sent, bytes, busy, dropped;	/* bytes: on the wire */
};

/*
 * The stream ring's slices sent as UDP datagrams straight from their pages
 * (struct w1700k_sdr_stream_export), by one port or, with a plan
 * (struct w1700k_sdr_export_plan), two. A kernel thread follows the completion
 * count the pump publishes; the pump itself does no network work.
 */
struct sdr_export {
	struct sdr_export_path path[W1700K_SDR_EXPORT_PATHS];
	struct sdr_path_rate rate[W1700K_SDR_EXPORT_PATHS];	/* with two paths */
	u32 paths;			/* 0: no export; 2 by a plan */
	u16 flags;			/* path 0's W1700K_SDR_EXPORT_* */
	u32 drain_ms;
	struct task_struct *task;
	struct page **pages;		/* the ring's, header first */
	u32 header_pages, slice_pages, slices, slice_bytes;
	u32 safe;			/* lag beyond which a slice may be rewritten */
	const __u32 *ctrl;
	const u64 *completed;
	u64 next;			/* next completion to send */
	u16 ip_id;
	u64 drain_until, started_ns;
	bool stopping, done;
	int result;
	u64 sent, busy, unsent, skipped, last_ns;
	u32 max_lag, inflight_max;
};

/* A plan as EXPORT_PLAN takes it: 0 or -EINVAL. */
int sdr_export_plan_check(const struct w1700k_sdr_export_plan *plan);

/* Validate the configuration (and the plan, NULL for none), hold the network
 * devices and start the thread at the current completion. 0 with x->paths == 0
 * when cfg->ifindex is 0 and there is no plan.
 */
int sdr_export_open(struct sdr_export *x, const struct w1700k_sdr_stream_export *cfg,
		    const struct w1700k_sdr_export_plan *plan, struct page **pages,
		    const struct sdr_dma_stream_header_view *h);

/*
 * Pumping ended at `end` completions: let the thread send the rest for up to
 * drain_ms, stop it, wait (at most 2 s) until the devices have released
 * every datagram, drop the devices and report the export_* fields.
 */
void sdr_export_finish(struct sdr_export *x, u64 end, struct w1700k_sdr_stream_rx *out, const bool *leaving);

/* Datagrams still held by a network device; their destructor is in this
 * module and their pages belong to the ring.
 */
int sdr_export_inflight(void);

#endif
