// SPDX-License-Identifier: MIT
/* gps_check [CHUNK]
 *
 * What a GPS receiver sent, on standard input, through the sniffer's reader (sniffer/src/gps.c)
 * CHUNK bytes at a time (default: all that a read gives): a line of JSON for every fix it
 * gives out, and a last one with its counts. For tests/test_sniffer_gps.py.
 *
 * gps_check --open PATH BAUD
 *
 * Opens PATH as the receiver's port, says "open" and waits for standard input to end; or says
 * why it could not. For the test of the port's lock.
 *
 * gps_check --clock OFF_NS...
 *
 * A clock that fix after fix finds OFF_NS behind (it is not set in between): for each, 1 if the
 * clock is to be set then, else 0.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gps.h"

static void on_fix(void *ctx, const struct gps_fix *f)
{
	(void)ctx;
	printf("{\"dims\":%d,\"differential\":%d,\"satellites\":%d,\"utc_ns\":%llu,\"lat\":%.9f,\"lon\":%.9f,"
	       "\"alt_m\":%.4f,\"hdop\":%.2f,\"eph_m\":%.3f,\"epv_m\":%.3f}\n",
	       f->dims, f->differential, f->satellites, (unsigned long long)f->utc_ns, f->lat, f->lon, f->alt_m,
	       (double)f->hdop, (double)f->eph_m, (double)f->epv_m);
}

int main(int argc, char **argv)
{
	size_t chunk = argc > 1 ? (size_t)atol(argv[1]) : 4096;
	struct gps_stats st;
	struct gps *g = gps_new(on_fix, NULL);
	char buf[4096];
	ssize_t n;

	if (argc > 1 && !strcmp(argv[1], "--clock")) {
		struct gps_clock clock = { 0 };

		for (int i = 2; i < argc; i++)
			printf("%d%s", gps_clock_off(&clock, atoll(argv[i])), i + 1 < argc ? " " : "\n");
		return 0;
	}
	if (argc == 4 && !strcmp(argv[1], "--open")) {
		int fd = gps_open(argv[2], atol(argv[3]));

		if (fd < 0) {
			printf("%s\n", strerror(errno));
			return 1;
		}
		printf("open\n");
		fflush(stdout);
		while (read(STDIN_FILENO, buf, sizeof(buf)) > 0)
			;
		close(fd);
		return 0;
	}
	if (!g || !chunk || chunk > sizeof(buf))
		return 2;
	while ((n = read(STDIN_FILENO, buf, chunk)) > 0)
		gps_feed(g, buf, (size_t)n);
	gps_stats(g, &st);
	printf("{\"sentences\":%llu,\"bad\":%llu,\"fixes\":%llu,\"searching\":%d}\n", (unsigned long long)st.sentences,
	       (unsigned long long)st.bad, (unsigned long long)st.fixes, st.searching);
	gps_free(g);
	return 0;
}
