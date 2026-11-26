// SPDX-License-Identifier: GPL-2.0-only
/*
 * The export's choice of path (export-paths.h). One thread calls it, the
 * export's, so the counts are plain words.
 */
#ifdef __KERNEL__
#include <linux/math64.h>
#else
#define div64_u64(a, b) ((a) / (b))
#endif
#include "export-paths.h"

static int sdr_paths_room(const struct sdr_path_rate *r, u64 now)
{
	return !r->bytes_per_s || r->due_ns <= now + SDR_PATHS_BURST_NS;
}

int sdr_paths_pick(const struct sdr_path_rate *rates, unsigned int paths, unsigned int usable,
		   u64 now, u64 *floor)
{
	u64 most = 0, least = 0;
	unsigned int p;
	int best = -1;

	for (p = 0; p < paths; p++) {
		const struct sdr_path_rate *r = &rates[p];

		if (r->used_ns > most)
			most = r->used_ns;
		if (!(usable & 1U << p) || !sdr_paths_room(r, now))
			continue;
		if (best < 0 || r->used_ns < least) {
			best = (int)p;
			least = r->used_ns;
		}
	}
	*floor = most > SDR_PATHS_EVEN_NS ? most - SDR_PATHS_EVEN_NS : 0;
	return best;
}

void sdr_paths_used(struct sdr_path_rate *r, u32 payload, u64 now, u64 floor)
{
	const u64 took = div64_u64((u64)(payload + SDR_PATHS_WIRE) * 1000000000ULL,
				   r->bytes_per_s ? r->bytes_per_s : SDR_PATHS_UNKNOWN);
	const u64 from = now > SDR_PATHS_BURST_NS ? now - SDR_PATHS_BURST_NS : 0;

	r->used_ns = (r->used_ns > floor ? r->used_ns : floor) + took;
	if (r->bytes_per_s)
		r->due_ns = (r->due_ns > from ? r->due_ns : from) + took;
}
