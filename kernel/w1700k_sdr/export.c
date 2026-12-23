// SPDX-License-Identifier: GPL-2.0-only
/*
 * Stream export: each completed slice leaves as one UDP datagram whose payload
 * is the slice's own pages, so the only read of the samples after the device
 * wrote them is the MAC's DMA. A datagram is a 58-byte linear head (Ethernet,
 * IPv4, UDP, struct w1700k_sdr_export_header) plus one fragment per page of
 * the slice, each holding a page reference (but a few bytes past a page, which
 * ride in the fragment before them: SDR_EXPORT_TAIL_JOIN). The MAC computes the
 * UDP checksum.
 *
 * Sends use __dev_direct_xmit, bypassing the qdisc: a full device queue
 * refuses the datagram and the slice is offered again, so the device's
 * backpressure is the only flow control. For that to be lossless on the wire
 * the QDMA congestion drop (airoha_eth TXQ_CNGST_DROP_EN) must be off.
 *
 * By two ports (a plan, W1700K_SDR_EXPORT_PLAN) each datagram goes to the path
 * export-paths.c picks: of the ports that are up with their link and whose
 * queue is not full, the one that has used the least of its link's time, each
 * held to its share of its link. A port without its link is passed over:
 * __dev_direct_xmit frees what such a port is given, so it would take datagram
 * after datagram. [measured on a W1700K, two ports at 5 Gbit/s: 160 Msps raw
 * whole by both, the same number of datagrams by each; with one cable out the
 * other carried its link's share and the stream went on.]
 */
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/if_arp.h>
#include <linux/if_ether.h>
#include <linux/ip.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/skbuff.h>
#include <linux/timekeeping.h>
#include <linux/udp.h>
#include <net/checksum.h>
#include <net/ip.h>
#include <net/net_namespace.h>
#include "export.h"
#include "hw/mt7996/wfdma.h"

#define SDR_EXPORT_HEAD (ETH_HLEN + sizeof(struct iphdr) + sizeof(struct udphdr) + \
			 sizeof(struct w1700k_sdr_export_header))
/* A DSA port (IFF_NO_QUEUE) never stops its queue: it hands every packet to
 * the conduit's qdisc, which drops when full. Keeping at most this many
 * datagrams outstanding keeps that qdisc from filling.
 */
#define SDR_EXPORT_NOQUEUE_INFLIGHT 256
#define SDR_EXPORT_CLOSE_MS 2000
/* Slices of margin behind the device's write position. */
#define SDR_EXPORT_MARGIN 64
/* A short-completions export that fell too far behind resumes this close to the newest. */
#define SDR_EXPORT_RESUME 256
/* A slice's last bytes that are no more than this past a page ride in the fragment before
 * them, which then spans two pages (a slice's pages are one allocation, dma-ring.c; the page
 * they are in keeps a reference of its own until the datagram is freed). That is the radio's
 * 8-bit chunk of a split16 stream, a page of samples and its 4-byte trailer: as one fragment it
 * takes the MAC two transmit descriptors where it would take three, so the device's 1024 hold
 * half as many again of them and the export falls less far behind (README.md, "Split
 * streams", has the figures). No other completion is so long: a raw slice is two whole pages,
 * a packed one 7168 bytes. */
#define SDR_EXPORT_TAIL_JOIN 64u

/* Module-wide: the driver binds the one MT7996 primary interface. */
static atomic_t sdr_export_queued = ATOMIC_INIT(0);

int sdr_export_inflight(void)
{
	return atomic_read(&sdr_export_queued);
}

static void sdr_export_skb_free(struct sk_buff *skb)
{
	const struct skb_shared_info *s = skb_shinfo(skb);
	int i;

	/* The second page of a fragment that spans two (SDR_EXPORT_TAIL_JOIN); the fragments'
	 * own references go after this. */
	for (i = 0; i < s->nr_frags; i++)
		if (skb_frag_size(&s->frags[i]) > PAGE_SIZE)
			put_page(skb_frag_page(&s->frags[i]) + 1);
	atomic_dec(&sdr_export_queued);
}

static int sdr_export_thread(void *arg);

static int sdr_export_check_dev(const struct net_device *dev, u32 payload)
{
	if (dev->type != ARPHRD_ETHER || !netif_running(dev) ||
	    !(dev->features & NETIF_F_SG) ||
	    dev->mtu < payload + SDR_EXPORT_HEAD - ETH_HLEN)
		return -EINVAL;
	return 0;
}

int sdr_export_plan_check(const struct w1700k_sdr_export_plan *plan)
{
	const struct w1700k_sdr_stream_export *c = &plan->second;
	u32 p;

	if (!plan->paths)
		return 0;
	if (plan->paths != W1700K_SDR_EXPORT_PATHS || !c->ifindex || c->cpu || c->flags || c->drain_ms)
		return -EINVAL;
	for (p = 0; p < W1700K_SDR_EXPORT_PATHS; p++)
		if (plan->link_mbps[p] > W1700K_SDR_EXPORT_LINK_MAX)
			return -EINVAL;
	return 0;
}

/* What a path is given of its link: W1700K_SDR_EXPORT_LINK_PERCENT of the less of its port's
 * speed and what its far end takes (`mbps`, 0: the port's speed), in bytes/s; 0 where neither is
 * known (no rate of its own).
 */
static u64 sdr_export_link_rate(struct net_device *dev, u32 mbps)
{
	struct ethtool_link_ksettings link;

	rtnl_lock();
	if (!__ethtool_get_link_ksettings(dev, &link) && link.base.speed != SPEED_UNKNOWN &&
	    link.base.speed && (!mbps || link.base.speed < mbps))
		mbps = link.base.speed;
	rtnl_unlock();
	return (u64)mbps * (1000000 / 8) * W1700K_SDR_EXPORT_LINK_PERCENT / 100;
}

/* Hold path `p`'s device and check it, its addresses and its queue. */
static int sdr_export_path_open(struct sdr_export_path *p, const struct w1700k_sdr_stream_export *c,
				u16 queue, u32 slice_bytes)
{
	p->cfg = *c;
	p->queue = queue;
	if (!c->dst_ip || !c->dst_port || !is_valid_ether_addr(c->dst_mac))
		return -EINVAL;
	p->dev = dev_get_by_index(&init_net, c->ifindex);
	if (!p->dev)
		return -ENODEV;
	if (sdr_export_check_dev(p->dev, slice_bytes) || queue >= p->dev->real_num_tx_queues)
		return -EINVAL;
	return 0;
}

int sdr_export_open(struct sdr_export *x, const struct w1700k_sdr_stream_export *cfg,
		    const struct w1700k_sdr_export_plan *plan, struct page **pages,
		    const struct sdr_dma_stream_header_view *h)
{
	const u32 paths = plan && plan->paths ? plan->paths : 1;
	int ret = -EINVAL;
	u32 p;

	memset(x, 0, sizeof(*x));
	if (!cfg->ifindex)
		return paths > 1 ? -EINVAL : 0;
	if ((cfg->flags & ~W1700K_SDR_EXPORT_FLAGS) || !pages || !h->slices ||
	    !h->slice_bytes || h->slice_bytes % PAGE_SIZE ||
	    h->header_bytes % PAGE_SIZE ||
	    h->slices <= h->slots + SDR_EXPORT_MARGIN)
		return -EINVAL;
	if (cfg->cpu && (cfg->cpu > nr_cpu_ids || !cpu_online(cfg->cpu - 1)))
		return -EINVAL;
	if (paths > 1 && (sdr_export_plan_check(plan) || plan->second.ifindex == cfg->ifindex))
		return -EINVAL;
	for (p = 0; p < paths; p++) {
		ret = sdr_export_path_open(&x->path[p], p ? &plan->second : cfg,
					   paths > 1 ? plan->queue[p] : 0, h->slice_bytes);
		if (ret)
			goto fail;
		/* Without a plan the one port has no rate of its own, as it never had: a
		 * stream may take 97.5 % of its link (host/w1700k/controller.py LINK_FILL).
		 */
		if (paths > 1)
			x->rate[p].bytes_per_s = sdr_export_link_rate(x->path[p].dev, plan->link_mbps[p]);
	}
	x->paths = paths;
	x->flags = cfg->flags;
	x->drain_ms = cfg->drain_ms;
	x->pages = pages;
	x->header_pages = h->header_bytes >> PAGE_SHIFT;
	x->slice_pages = h->slice_bytes >> PAGE_SHIFT;
	x->slices = h->slices;
	x->slice_bytes = h->slice_bytes;
	/* The device writes up to `slots` slices ahead of `completed`. */
	x->safe = h->slices - h->slots - SDR_EXPORT_MARGIN;
	x->ctrl = h->ctrl;
	x->completed = h->completed;
	x->next = smp_load_acquire(x->completed);	/* pairs with the ring's release */
	x->started_ns = ktime_get_ns();
	x->task = kthread_create(sdr_export_thread, x, "sdr-export");
	if (IS_ERR(x->task)) {
		ret = PTR_ERR(x->task);
		x->task = NULL;
		goto fail;
	}
	get_task_struct(x->task);
	if (cfg->cpu)
		kthread_bind(x->task, cfg->cpu - 1);
	wake_up_process(x->task);
	return 0;
fail:
	for (p = 0; p < W1700K_SDR_EXPORT_PATHS; p++) {
		if (x->path[p].dev)
			dev_put(x->path[p].dev);
		x->path[p].dev = NULL;
	}
	x->paths = 0;
	return ret;
}

static bool sdr_export_full(const struct sdr_export_path *p)
{
	if (netif_xmit_frozen_or_stopped(netdev_get_tx_queue(p->dev, p->queue)))
		return true;
	return (p->dev->priv_flags & IFF_NO_QUEUE) &&
	       atomic_read(&sdr_export_queued) >= SDR_EXPORT_NOQUEUE_INFLIGHT;
}

/* A port takes a datagram now: it is up with its link, and its queue is not full. */
static bool sdr_export_usable(const struct sdr_export_path *p)
{
	return netif_running(p->dev) && netif_carrier_ok(p->dev) && !sdr_export_full(p);
}

/* The path the next datagram leaves by, NULL for none now. One path is the one port: none
 * while it cannot take one (without its link it would drop every datagram built for it, and
 * an export that waits for the link builds them for as long as the link is away). Of two, the
 * pick of those that can (export-paths.c); `floor` is for sdr_paths_used.
 */
static struct sdr_export_path *sdr_export_path_for(struct sdr_export *x, u64 now, u64 *floor)
{
	unsigned int usable = 0, p;
	int pick;

	if (x->paths == 1)
		return sdr_export_usable(&x->path[0]) ? &x->path[0] : NULL;
	for (p = 0; p < x->paths; p++)
		if (sdr_export_usable(&x->path[p]))
			usable |= 1U << p;
	pick = sdr_paths_pick(x->rate, x->paths, usable, now, floor);
	return pick < 0 ? NULL : &x->path[pick];
}

/* Attach the slice's bytes, one fragment and one page reference per page; a few bytes past a
 * page in that page's fragment, their page referenced too (SDR_EXPORT_TAIL_JOIN). */
static void sdr_export_attach(struct sk_buff *skb, struct page **pages, u32 len)
{
	u32 at = 0, n;
	int frag = 0;

	while (at < len) {
		n = min_t(u32, len - at, PAGE_SIZE);
		if (n == PAGE_SIZE && len - at > n && len - at - n <= SDR_EXPORT_TAIL_JOIN &&
		    pages[(at >> PAGE_SHIFT) + 1] == pages[at >> PAGE_SHIFT] + 1) {
			get_page(pages[(at >> PAGE_SHIFT) + 1]);	/* given back by sdr_export_skb_free */
			n = len - at;
		}
		get_page(pages[at >> PAGE_SHIFT]);
		skb_fill_page_desc(skb, frag++, pages[at >> PAGE_SHIFT], 0, n);
		at += n;
	}
	skb->len += len;
	skb->data_len += len;
	skb->truesize += len;
}

/* One datagram carrying completion `seq` (`len` bytes of its slice) by path `p`. */
static struct sk_buff *sdr_export_skb(struct sdr_export *x, struct sdr_export_path *p, u64 seq, u32 len)
{
	const struct w1700k_sdr_stream_export *c = &p->cfg;
	struct net_device *dev = p->dev;
	struct w1700k_sdr_export_header *h;
	unsigned int room = LL_RESERVED_SPACE(dev);
	struct sk_buff *skb;
	struct udphdr *uh;
	struct ethhdr *eth;
	struct iphdr *iph;
	u16 udp_len, ports;

	skb = alloc_skb(room + SDR_EXPORT_HEAD, GFP_KERNEL | __GFP_NOWARN);
	if (!skb)
		return NULL;
	skb_reserve(skb, room + SDR_EXPORT_HEAD - sizeof(*h));
	h = skb_put(skb, sizeof(*h));
	h->magic = cpu_to_le32(W1700K_SDR_EXPORT_MAGIC);
	h->offset = 0;
	h->slice_bytes = cpu_to_le16(len);
	h->seq = cpu_to_le64(seq);
	sdr_export_attach(skb, x->pages + x->header_pages +
			  (size_t)(seq % x->slices) * x->slice_pages, len);

	udp_len = sizeof(*uh) + sizeof(*h) + len;
	uh = skb_push(skb, sizeof(*uh));
	skb_reset_transport_header(skb);
	/* Cycling the source port spreads the flow over the receiver's queues. */
	ports = c->src_ports ? c->src_ports : 1;
	uh->source = htons(ntohs(c->src_port) + p->port_next++ % ports);
	uh->dest = c->dst_port;
	uh->len = htons(udp_len);
	uh->check = ~csum_tcpudp_magic(c->src_ip, c->dst_ip, udp_len, IPPROTO_UDP, 0);
	skb->ip_summed = CHECKSUM_PARTIAL;
	skb->csum_start = skb_transport_header(skb) - skb->head;
	skb->csum_offset = offsetof(struct udphdr, check);

	iph = skb_push(skb, sizeof(*iph));
	skb_reset_network_header(skb);
	*iph = (struct iphdr){
		.version = 4, .ihl = 5, .tot_len = htons(sizeof(*iph) + udp_len),
		.id = htons(x->ip_id++), .frag_off = htons(IP_DF), .ttl = 64,
		.protocol = IPPROTO_UDP, .saddr = c->src_ip, .daddr = c->dst_ip,
	};
	ip_send_check(iph);

	eth = skb_push(skb, ETH_HLEN);
	skb_reset_mac_header(skb);
	ether_addr_copy(eth->h_dest, c->dst_mac);
	ether_addr_copy(eth->h_source, dev->dev_addr);
	eth->h_proto = htons(ETH_P_IP);

	skb->dev = dev;
	skb->protocol = htons(ETH_P_IP);
	skb->destructor = sdr_export_skb_free;
	atomic_inc(&sdr_export_queued);
	return skb;
}

/* Send what the devices accept of the completions below `completed`. Never
 * blocks. Once the oldest unsent slice may be rewritten it passes over what it
 * has missed and goes on.
 */
static void sdr_export_pump(struct sdr_export *x, u64 completed)
{
	struct sdr_export_path *p;
	struct sk_buff *skb;
	u32 len, queued;
	u64 lag, now = 0, floor = 0;
	int ret;

	while (x->next < completed) {
		lag = completed - x->next;
		if (lag > x->safe) {
			/* Giving up would cost the rest of the stream. Beside senders
			 * that carry on, its short completions (seen: one stall of 0.8 s,
			 * and 62 % of every slice after it missing). By two ports, one
			 * whose link went. By one port, everything after a far end that
			 * stalled for longer than the ring holds, 1.7 s at 160 Msps (seen:
			 * a busy host, and nothing sent for the 33 s the stream ran on).
			 * Pass over what the device may be rewriting, count it, and go on
			 * from the newest.
			 */
			x->skipped += lag - SDR_EXPORT_RESUME;
			x->next = completed - SDR_EXPORT_RESUME;
			x->max_lag = max_t(u32, x->max_lag, x->safe);
			continue;
		}
		x->max_lag = max_t(u32, x->max_lag, lag);
		len = HW_GET(WFDMA_DESC_CTRL_SD_LEN0, READ_ONCE(x->ctrl[x->next % x->slices]));
		len = min(len, x->slice_bytes);
		if ((x->flags & W1700K_SDR_EXPORT_SHORT) && len >= x->slice_bytes) {
			x->next++;	/* a full slice: the mapping's reader sends it */
			continue;
		}
		/* An empty completion still goes out, as a bare header: a
		 * receiver then sees every sequence number and no false gap.
		 */
		if (x->paths > 1)
			now = ktime_get_ns();
		p = sdr_export_path_for(x, now, &floor);
		if (!p)
			return;
		skb = sdr_export_skb(x, p, x->next, len);
		if (!skb)
			return;
		ret = __dev_direct_xmit(skb, p->queue);
		if (ret != NETDEV_TX_OK) {
			/* Busy: still ours to free. Dropped (by two ports, one
			 * that lost its link meanwhile): already freed. Either way
			 * the slice is offered again.
			 */
			if (!dev_xmit_complete(ret))
				kfree_skb(skb);
			else
				p->dropped++;
			p->busy++;
			x->busy++;
			return;
		}
		if (x->paths > 1)
			sdr_paths_used(&x->rate[p - x->path], sizeof(struct w1700k_sdr_export_header) + len,
				       now, floor);
		queued = atomic_read(&sdr_export_queued);
		x->inflight_max = max(x->inflight_max, queued);
		p->sent++;
		p->bytes += sizeof(struct w1700k_sdr_export_header) + len + SDR_PATHS_WIRE;
		x->sent++;
		x->last_ns = ktime_get_ns();
		x->next++;
	}
}

/* Busy-polls the published completion count on its own CPU. */
static int sdr_export_thread(void *arg)
{
	struct sdr_export *x = arg;
	const bool polite = x->flags & W1700K_SDR_EXPORT_SHORT;
	u64 end, sent;

	while (!kthread_should_stop()) {
		/* Slices below `completed` have been synced for the CPU. */
		end = smp_load_acquire(x->completed);
		sent = x->sent;
		sdr_export_pump(x, end);
		if (smp_load_acquire(&x->stopping) &&	/* drain_until is set first */
		    (x->next >= end || ktime_get_ns() >= READ_ONCE(x->drain_until)))
			break;
		/* Sharing its CPUs with the senders: wait for work rather than poll. The wait is
		 * tens of microseconds, which needs the kernel's high-resolution timers
		 * (platform/linux/receiver.config): without them it was a tick or two, 4 to 8 ms,
		 * and on links nearly full (two of 2.5 GbE at 320 Msps) the export never made
		 * that up. [measured on a W1701K without them: 793 Mbit/s by each port of the
		 * 1440 it had to carry, two thirds of the stream lost.]
		 */
		if (polite && x->sent == sent)
			usleep_range(20, 50);
		else
			cond_resched();
	}
	end = smp_load_acquire(x->completed);	/* as above */
	x->unsent = end > x->next ? end - x->next : 0;
	smp_store_release(&x->done, true);	/* counters before done */
	while (!kthread_should_stop()) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (kthread_should_stop()) {
			__set_current_state(TASK_RUNNING);
			break;
		}
		schedule();
	}
	return 0;
}

/*
 * `leaving`: the device is being removed. The wait for the rest to be sent is made by the
 * stream's caller with the device held: a caller that is being killed, or a device that is
 * going, does not sit it out. The thread is told its time is up and has the second it always
 * had to say that it is done (with the link down it sends nothing however long it is given).
 */
void sdr_export_finish(struct sdr_export *x, u64 end, struct w1700k_sdr_stream_rx *out, const bool *leaving)
{
	unsigned int waited, p;
	bool cut = false;
	int result = 0;
	u64 took;

	if (!x->paths)
		return;
	WRITE_ONCE(x->drain_until, ktime_get_ns() + (u64)x->drain_ms * NSEC_PER_MSEC);
	smp_store_release(&x->stopping, true);	/* drain_until before stopping */
	for (waited = 0; waited < x->drain_ms + 1000; waited++) {
		if (smp_load_acquire(&x->done))	/* the thread's counters are final */
			break;
		if (!cut && (fatal_signal_pending(current) || READ_ONCE(*leaving))) {
			WRITE_ONCE(x->drain_until, ktime_get_ns());
			waited = x->drain_ms;
			cut = true;
		}
		usleep_range(1000, 2000);
	}
	kthread_stop_put(x->task);
	x->task = NULL;
	if (!x->done) {
		x->unsent = end > x->next ? end - x->next : 0;
		result = -ETIMEDOUT;
	}
	for (waited = 0; waited < SDR_EXPORT_CLOSE_MS && sdr_export_inflight(); waited++)
		usleep_range(1000, 2000);
	if (sdr_export_inflight() && !result)
		result = -ETIMEDOUT;	/* the device still holds datagrams */
	took = x->last_ns > x->started_ns ? x->last_ns - x->started_ns : 0;
	for (p = 0; p < x->paths; p++) {
		struct sdr_export_path *q = &x->path[p];

		if (x->paths > 1)
			pr_info("w1700k_sdr: export path %u by %s: %llu datagrams, %llu Mbit/s on the wire, of %llu its link is given; %llu refused by the port, %llu of them dropped\n",
				p, q->dev->name, q->sent, div64_u64(q->bytes * 8000, took + 1),
				div64_u64(x->rate[p].bytes_per_s * 8, 1000000), q->busy, q->dropped);
		dev_put(q->dev);
		q->dev = NULL;
	}
	x->paths = 0;
	out->export_result = result;
	out->export_slices = x->sent;
	out->export_busy = x->busy;
	out->export_unsent = x->unsent + x->skipped;
	out->export_last_ns = x->last_ns;
	out->export_max_lag = x->max_lag;
	out->export_inflight_max = x->inflight_max;
}
