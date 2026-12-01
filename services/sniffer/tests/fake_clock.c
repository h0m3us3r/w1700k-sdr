// SPDX-License-Identifier: MIT
/* The system's clock, for a w1700k-sniffd built to be tested (tests/sniffer_build.py compiles
 * the daemon with clock_settime and clock_gettime renamed to these): a clock of this process's
 * own, which begins as the real one, is set as the daemon sets it, and writes every setting
 * down. The real clock is read and never set: a test of how the daemon sets the clock by the
 * GPS receiver must not be able to set the clock of the machine it runs on.
 *
 * W1700K_FAKE_CLOCK_LOG   the file each setting is appended to, a line of nanoseconds since
 *                         1970; without it nothing can be set (EPERM)
 */
#undef clock_settime			/* here they are the system's own */
#undef clock_gettime

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int fake_clock_settime(clockid_t id, const struct timespec *t);
int fake_clock_gettime(clockid_t id, struct timespec *t);

static long long ahead_ns;		/* this clock, over the real one */

static long long ns(const struct timespec *t)
{
	return (long long)t->tv_sec * 1000000000ll + t->tv_nsec;
}

int fake_clock_gettime(clockid_t id, struct timespec *t)
{
	long long now;

	if (clock_gettime(id, t))
		return -1;
	if (id != CLOCK_REALTIME)
		return 0;
	now = ns(t) + ahead_ns;
	t->tv_sec = (time_t)(now / 1000000000ll);
	t->tv_nsec = (long)(now % 1000000000ll);
	return 0;
}

int fake_clock_settime(clockid_t id, const struct timespec *t)
{
	const char *path = getenv("W1700K_FAKE_CLOCK_LOG");
	struct timespec real;
	FILE *f = path && id == CLOCK_REALTIME ? fopen(path, "a") : NULL;

	if (!f) {
		errno = EPERM;
		return -1;
	}
	clock_gettime(CLOCK_REALTIME, &real);
	ahead_ns = ns(t) - ns(&real);
	fprintf(f, "%lld\n", ns(t));
	fclose(f);
	return 0;
}
