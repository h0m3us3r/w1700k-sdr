// SPDX-License-Identifier: GPL-2.0-only
/*
 * export-paths.c as the export thread runs it, on a simulated clock: a stream
 * offers a datagram every `period` ns (0: always one ready, more than the links
 * carry), it leaves by the path the pick names, and the clock moves on a
 * microsecond whenever no path takes it. Equal links take turns, unequal ones
 * share by their rates, a capped path never carries more than its cap, a path
 * without its link carries nothing, and one that comes back does not take the
 * stream for itself until it has made up the time it stood still.
 */
#include "harness.h"
#include "export-paths.c"

#define US 1000ULL
#define MS 1000000ULL
#define PAYLOAD (16U + 8192U)		/* a raw slice and its export header */
#define WIRE (PAYLOAD + SDR_PATHS_WIRE)
#define LOG_MAX 200000U

static struct sdr_path_rate rate[2];
static u64 t, next_ready, datagrams[2], bytes[2];
static unsigned int usable;
static struct { u64 t; int path; } sent_log[LOG_MAX];
static unsigned int logged;

static u64 rate_of(u32 mbps)
{
	return (u64)mbps * 125000 * 97 / 100;	/* as export.c: W1700K_SDR_EXPORT_LINK_PERCENT */
}

static void reset(u32 mbps0, u32 mbps1)
{
	memset(rate, 0, sizeof(rate));
	rate[0].bytes_per_s = mbps0 ? rate_of(mbps0) : 0;
	rate[1].bytes_per_s = mbps1 ? rate_of(mbps1) : 0;
	t = next_ready = 1000 * MS;
	memset(datagrams, 0, sizeof(datagrams));
	memset(bytes, 0, sizeof(bytes));
	usable = 3;
	logged = 0;
}

static void count(int p)
{
	datagrams[p]++;
	bytes[p] += WIRE;
	if (logged < LOG_MAX)
		sent_log[logged++] = (typeof(sent_log[0])){ t, p };
}

/* The stream runs until `until`, a datagram every `period` ns (0: as fast as the paths take them). */
static void run(u64 until, u64 period)
{
	u64 floor;
	int p;

	while (t < until) {
		if (period && t < next_ready) {
			t = next_ready;
			continue;
		}
		p = sdr_paths_pick(rate, 2, usable, t, &floor);
		if (p < 0) {
			t += US;
			continue;
		}
		sdr_paths_used(&rate[p], PAYLOAD, t, floor);
		count(p);
		next_ready += period;
	}
}

/* Datagrams of path `p` sent in [from, to). */
static u64 sent_between(int p, u64 from, u64 to)
{
	u64 n = 0;
	unsigned int k;

	for (k = 0; k < logged; k++)
		n += sent_log[k].path == p && sent_log[k].t >= from && sent_log[k].t < to;
	return n;
}

static void equal_links_take_turns(void)
{
	unsigned int k;

	reset(10000, 10000);
	run(t + 5 * MS, 0);
	CHECK(logged > 1000);
	for (k = 0; k < logged; k++)
		CHECK(sent_log[k].path == (int)(k % 2));
	/* Without rates of their own, the same (never short of room: the clock stands). */
	reset(0, 0);
	for (k = 0; k < 2000; k++) {
		u64 floor;
		int p = sdr_paths_pick(rate, 2, usable, t, &floor);

		CHECK(p == (int)(k % 2));
		sdr_paths_used(&rate[p], PAYLOAD, t, floor);
	}
}

static void unequal_links_share_by_their_rates(void)
{
	double share, offered;

	reset(10000, 5000);
	run(t + 100 * MS, 0);
	share = (double)bytes[0] / (double)bytes[1];
	CHECK(share > 1.98 && share < 2.02);
	/* Together they carry what they are given, 97 % of 15 Gbit/s, and no more. */
	offered = (double)(bytes[0] + bytes[1]) * 8 / 0.100;
	CHECK(offered > 0.97 * 15e9 * 0.99 && offered < 0.97 * 15e9 * 1.01);
	/* A stream they carry with room shares the same way. */
	reset(10000, 5000);
	run(t + 20 * MS, WIRE * 8 * 1000000000ULL / 8000000000ULL);	/* 8 Gbit/s offered */
	share = (double)datagrams[0] / (double)datagrams[1];
	CHECK(share > 1.95 && share < 2.05);
}

static void a_capped_path_never_carries_more_than_its_cap(void)
{
	const u64 window = 10 * MS, cap = rate_of(1000);
	unsigned int k;
	u64 most = 0, n;

	reset(10000, 1000);
	run(t + 50 * MS, 0);
	for (k = 0; k < logged; k++) {
		if (sent_log[k].path != 1)
			continue;
		n = sent_between(1, sent_log[k].t, sent_log[k].t + window);
		most = n > most ? n : most;
	}
	/* What 10 ms of its rate carries, and the 400 us it may run ahead of it. */
	CHECK(most * WIRE <= cap * window / 1000000000ULL + cap * 2 * SDR_PATHS_BURST_NS / 1000000000ULL + WIRE);
	CHECK(most * WIRE >= cap * window / 1000000000ULL * 98 / 100);
}

static void a_path_without_its_link_carries_nothing(void)
{
	u64 floor;

	reset(10000, 10000);
	usable = 1;
	run(t + 5 * MS, 0);
	CHECK(datagrams[1] == 0 && datagrams[0] > 500);
	usable = 2;
	run(t + 5 * MS, 0);
	CHECK(datagrams[1] > 500);
	usable = 0;
	CHECK(sdr_paths_pick(rate, 2, usable, t, &floor) == -1);
}

static void a_path_that_stood_still_does_not_burst_afterwards(void)
{
	/* 6 Gbit/s offered to two 10 Gbit/s links: room on both. Path 1 is gone for 100 ms and
	 * path 0 carries it all; when path 1 is back it makes up at most a millisecond of its
	 * link's time, and then the two share again. Without the floor path 1 would take every
	 * datagram for about 100 ms. */
	const u64 period = WIRE * 8 * 1000000000ULL / 6000000000ULL;
	u64 back, first, second;

	reset(10000, 10000);
	usable = 1;
	run(t + 100 * MS, period);
	CHECK(datagrams[1] == 0);
	usable = 3;
	back = t;
	run(t + 20 * MS, period);
	first = sent_between(0, back + 5 * MS, back + 20 * MS);
	second = sent_between(1, back + 5 * MS, back + 20 * MS);
	CHECK(first * 100 >= (first + second) * 45 && second * 100 >= (first + second) * 45);
	/* The making up: in the first 5 ms path 1 carries no more than a millisecond of its
	 * link's time beyond what path 0 does. */
	second = sent_between(1, back, back + 5 * MS);
	first = sent_between(0, back, back + 5 * MS);
	CHECK(second > first);
	CHECK((second - first) * WIRE <= rate_of(10000) / 1000 + 2 * WIRE);
}

int main(void)
{
	equal_links_take_turns();
	unequal_links_share_by_their_rates();
	a_capped_path_never_carries_more_than_its_cap();
	a_path_without_its_link_carries_nothing();
	a_path_that_stood_still_does_not_burst_afterwards();
	printf("export-paths-test: %lu checks passed\n", checks);
	return 0;
}
