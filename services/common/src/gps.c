// SPDX-License-Identifier: MIT
/* Fixes out of a GPS receiver's sentences (gps.h).
 *
 * A receiver sends a handful of sentences every second, all of one moment, in an order of its
 * own. RMC and GGA name that moment (the time of day); GSA does not, and belongs to the
 * sentences around it. So:
 *
 *   a fix is given out when the second of RMC and GGA for one moment has come: no later than
 *   the receiver lets it be, whatever order it sends them in. A receiver that sends only one
 *   of the two is known as such once a moment has passed without the other, and has its fix
 *   given out with the one it sends;
 *   GSA's word on the dimensions counts for the moment it came next to, and GST's error
 *   figures for the moment they name or the one before (they come last on some receivers).
 *
 * A fix is a fix when the receiver vouches for it: RMC's status is A, GGA's quality is that of
 * a measured position (not none, not dead reckoning, not typed in, not simulated), and GSA does
 * not say otherwise. Its time is taken only with a date, and only a date this side of 2024: a
 * receiver that has not heard the date yet counts from a year of its maker's choosing.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

/* The kernel's own word on what kind of port this is, where its headers are at hand (they are
 * in the unit's toolchain; a C library installed without them builds this all the same). */
#if defined(__has_include) && __has_include(<linux/serial.h>)
#include <linux/serial.h>
#define HAVE_SERIAL_TYPE 1
#endif

#include "gps.h"
#include "minmea.h"

#define LINE 256			/* the longest line taken: the standard's sentences end within 82
					 * characters, and receivers with more decimals go over that */
#define DAY_MS 86400000
#define EARLIEST 1704067200		/* 2024-01-01 00:00:00 UTC */
#define GST_FOR_MS 1500			/* error figures count for a moment this near theirs */
#define GSV_GROUPS 8			/* distinct talker IDs (GP, GL, GA, GB, BD, GQ, ...) */

struct gsv_group {
	char talker[2];
	int used;
	int cur_total_sats, cur_with_snr, cur_max_snr, cur_msg;
	int total_sats, with_snr, max_snr;
};

struct gps {
	gps_fix_fn fn;
	void *ctx;
	char line[LINE];
	size_t len;
	int skip;			/* the line in hand is too long to be a sentence */
	/* the moment being put together */
	int tod_ms;			/* its time of day; -1: none yet */
	int have_rmc, have_gga, given;
	int pair;			/* the moment before had both RMC and GGA (or there was none) */
	int rmc_valid, quality, satellites, have_alt;
	double rmc_lat, rmc_lon, gga_lat, gga_lon, alt_m;
	float hdop;
	uint64_t utc_ns;
	/* beside it */
	int gsa_dims, gsa_for, gsa_run;	/* GSA's dimensions; moments it still counts for; there has
					 * been a GSA since the last RMC or GGA */
	int gst_tod_ms;
	float eph_m, epv_m;
	struct gsv_group gsv[GSV_GROUPS];
	struct gps_stats stats;
};

struct gps *gps_new(gps_fix_fn fn, void *ctx)
{
	struct gps *g = calloc(1, sizeof(*g));

	if (!g)
		return NULL;
	g->fn = fn;
	g->ctx = ctx;
	g->tod_ms = -1;
	g->gst_tod_ms = -1;
	g->pair = 1;
	return g;
}

void gps_free(struct gps *g)
{
	free(g);
}

void gps_stats(const struct gps *g, struct gps_stats *out)
{
	*out = g->stats;
}

/* ddmm.mmmm as minmea holds it, value over scale, in degrees. minmea's own conversion is in
 * single precision; the division is the same. 0 if it is not a number that can be one. */
static int degrees(const struct minmea_float *f, double limit, double *out)
{
	int_least32_t whole, minutes;

	if (f->scale <= 0 || f->scale > INT_LEAST32_MAX / 100)
		return 0;
	whole = f->value / (f->scale * 100);
	minutes = f->value % (f->scale * 100);
	*out = (double)whole + (double)minutes / (60.0 * (double)f->scale);
	return fabs(*out) <= limit && abs((int)minutes) < 60 * f->scale;
}

static int time_of_day(const struct minmea_time *t)
{
	if (t->hours < 0 || t->hours > 23 || t->minutes < 0 || t->minutes > 59 || t->seconds < 0 || t->seconds > 60)
		return -1;
	return ((t->hours * 60 + t->minutes) * 60 + t->seconds) * 1000 + t->microseconds / 1000;
}

/* The moment in hand as a fix, if it is one. */
static void give(struct gps *g)
{
	struct gps_fix fix = { .eph_m = -1, .epv_m = -1 };
	int apart;

	if (g->given || (!g->have_rmc && !g->have_gga))
		return;
	g->given = 1;
	if ((g->have_rmc && !g->rmc_valid) || (g->have_gga && (g->quality < 1 || g->quality > 5)) ||
	    (g->gsa_for > 0 && g->gsa_dims < 2)) {
		g->stats.searching = 1;
		return;
	}
	g->stats.searching = 0;
	fix.lat = g->have_rmc ? g->rmc_lat : g->gga_lat;
	fix.lon = g->have_rmc ? g->rmc_lon : g->gga_lon;
	fix.dims = g->gsa_for > 0 ? g->gsa_dims : g->have_alt ? 3 : 2;
	if (fix.dims > 2 && !g->have_alt)
		fix.dims = 2;
	if (fix.dims > 2)
		fix.alt_m = g->alt_m;
	fix.utc_ns = g->have_rmc ? g->utc_ns : 0;
	if (g->have_gga) {
		fix.differential = g->quality == 2 || g->quality == 4 || g->quality == 5;
		fix.satellites = g->satellites;
		fix.hdop = g->hdop;
	}
	if (g->gst_tod_ms >= 0) {
		apart = abs(g->tod_ms - g->gst_tod_ms);
		if (apart > DAY_MS / 2)
			apart = DAY_MS - apart;		/* across midnight */
		if (apart <= GST_FOR_MS) {
			fix.eph_m = g->eph_m;
			fix.epv_m = g->epv_m;
		}
	}
	g->stats.fixes++;
	g->fn(g->ctx, &fix);
}

/* A sentence of the moment `tod_ms`: the one in hand, or the next. */
static void moment(struct gps *g, int tod_ms)
{
	if (tod_ms == g->tod_ms)
		return;
	give(g);		/* the first moment of a receiver that sends one of the two only */
	if (g->tod_ms >= 0)
		g->pair = g->have_rmc && g->have_gga;
	g->tod_ms = tod_ms;
	g->have_rmc = g->have_gga = g->given = g->have_alt = 0;
	if (g->gsa_for > 0)
		g->gsa_for--;
}

static void sentence(struct gps *g, const char *line)
{
	enum minmea_sentence_id id;
	int was_gsa = g->gsa_run;

	/* A sentence is a line from $ to a checksum that holds: whose it is, and whether it is
	 * one of a kind known here, comes after (a maker's own, of any name, is a sentence). */
	if (!minmea_check(line, true)) {
		g->stats.bad++;
		return;
	}
	g->stats.sentences++;
	id = minmea_sentence_id(line, true);
	if (id == MINMEA_SENTENCE_RMC || id == MINMEA_SENTENCE_GGA)
		g->gsa_run = 0;		/* the GSAs between two of these are one moment's */
	switch (id) {
	case MINMEA_SENTENCE_RMC: {
		struct minmea_sentence_rmc rmc;
		struct timespec ts;
		int tod;

		if (!minmea_parse_rmc(&rmc, line))
			break;
		tod = time_of_day(&rmc.time);
		if (tod < 0) {		/* no time yet: no fix either */
			g->stats.searching = 1;
			break;
		}
		moment(g, tod);
		g->have_rmc = 1;
		g->rmc_valid = rmc.valid && degrees(&rmc.latitude, 90, &g->rmc_lat) &&
			       degrees(&rmc.longitude, 180, &g->rmc_lon);
		g->utc_ns = 0;
		/* (a day or a month that is none is counted on into the next by the conversion) */
		if (rmc.date.day >= 1 && rmc.date.day <= 31 && rmc.date.month >= 1 && rmc.date.month <= 12 &&
		    !minmea_gettime(&ts, &rmc.date, &rmc.time) && ts.tv_sec >= EARLIEST)
			g->utc_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
		if (g->have_gga || !g->pair)
			give(g);
		break;
	}
	case MINMEA_SENTENCE_GGA: {
		struct minmea_sentence_gga gga;
		int tod;

		if (!minmea_parse_gga(&gga, line))
			break;
		tod = time_of_day(&gga.time);
		if (tod < 0) {
			g->stats.searching = 1;
			break;
		}
		moment(g, tod);
		g->have_gga = 1;
		g->quality = gga.fix_quality;
		if (!degrees(&gga.latitude, 90, &g->gga_lat) || !degrees(&gga.longitude, 180, &g->gga_lon))
			g->quality = 0;
		g->satellites = gga.satellites_tracked;
		g->hdop = gga.hdop.scale ? minmea_tofloat(&gga.hdop) : 0;
		g->have_alt = gga.altitude.scale != 0 && gga.altitude_units == 'M';
		g->alt_m = g->have_alt ? (double)gga.altitude.value / (double)gga.altitude.scale : 0;
		if (g->have_rmc || !g->pair)
			give(g);
		break;
	}
	case MINMEA_SENTENCE_GSA: {
		struct minmea_sentence_gsa gsa;

		if (!minmea_parse_gsa(&gsa, line) || gsa.fix_type < 1 || gsa.fix_type > 3)
			break;		/* 1: no fix, 2 and 3: its dimensions; anything else says nothing */
		/* one a constellation, with or without their GSVs between them: the most any of
		 * them says, for this moment and (they may come before its RMC and GGA) the next */
		if (!was_gsa || gsa.fix_type > g->gsa_dims)
			g->gsa_dims = gsa.fix_type;
		g->gsa_for = 2;
		g->gsa_run = 1;
		break;
	}
	case MINMEA_SENTENCE_GST: {
		struct minmea_sentence_gst gst;
		int tod;

		if (!minmea_parse_gst(&gst, line) || (tod = time_of_day(&gst.time)) < 0)
			break;
		if (!gst.latitude_error_deviation.scale || !gst.longitude_error_deviation.scale) {
			g->gst_tod_ms = -1;
			break;
		}
		g->gst_tod_ms = tod;
		g->eph_m = hypotf(minmea_tofloat(&gst.latitude_error_deviation),
				  minmea_tofloat(&gst.longitude_error_deviation));
		g->epv_m = gst.altitude_error_deviation.scale ? minmea_tofloat(&gst.altitude_error_deviation) : -1;
		break;
	}
	case MINMEA_SENTENCE_GSV: {
		struct minmea_sentence_gsv gsv;
		struct gsv_group *grp = NULL;
		int rem;

		if (!minmea_parse_gsv(&gsv, line) || gsv.total_msgs < 1 || gsv.msg_nr < 1 ||
		    gsv.msg_nr > gsv.total_msgs || gsv.total_sats < 0)
			break;
		for (int i = 0; i < GSV_GROUPS; i++) {
			if (g->gsv[i].used && g->gsv[i].talker[0] == gsv.type.talker_id[0] &&
			    g->gsv[i].talker[1] == gsv.type.talker_id[1]) {
				grp = &g->gsv[i];
				break;
			}
			if (!g->gsv[i].used && !grp)
				grp = &g->gsv[i];
		}
		if (!grp)
			break;
		if (!grp->used) {
			memset(grp, 0, sizeof(*grp));
			grp->used = 1;
			grp->talker[0] = gsv.type.talker_id[0];
			grp->talker[1] = gsv.type.talker_id[1];
		}
		if (gsv.msg_nr == 1) {
			grp->cur_total_sats = gsv.total_sats;
			grp->cur_with_snr = 0;
			grp->cur_max_snr = 0;
			grp->cur_msg = 0;
		} else if (gsv.msg_nr != grp->cur_msg + 1) {
			break;
		}
		/* Only inspect satellites belonging to this message so a trailing NMEA 4.11 signal ID
		 * in a short (<4 sat) GSV sentence is never misread as an extra satellite. */
		rem = gsv.total_sats - (gsv.msg_nr - 1) * 4;
		if (rem < 0)
			rem = 0;
		if (rem > 4)
			rem = 4;
		for (int i = 0; i < rem; i++) {
			if (gsv.sats[i].snr.scale > 0) {
				int snr = (int)llround((double)gsv.sats[i].snr.value /
						       (double)gsv.sats[i].snr.scale);

				if (snr > 0) {
					grp->cur_with_snr++;
					if (snr > grp->cur_max_snr)
						grp->cur_max_snr = snr;
				}
			}
		}
		grp->cur_msg = gsv.msg_nr;
		if (gsv.msg_nr == gsv.total_msgs) {
			int total = 0, with_snr = 0, max_snr = 0;

			grp->total_sats = grp->cur_total_sats;
			grp->with_snr = grp->cur_with_snr;
			grp->max_snr = grp->cur_max_snr;
			for (int i = 0; i < GSV_GROUPS; i++) {
				if (!g->gsv[i].used)
					continue;
				total += g->gsv[i].total_sats;
				with_snr += g->gsv[i].with_snr;
				if (g->gsv[i].max_snr > max_snr)
					max_snr = g->gsv[i].max_snr;
			}
			g->stats.sats_in_view = total;
			g->stats.sats_with_snr = with_snr;
			g->stats.max_snr_db = max_snr;
		}
		break;
	}
	default:
		break;
	}
}

void gps_feed(struct gps *g, const char *bytes, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		char c = bytes[i];

		if (c == '\n' || c == '\r') {
			if (g->skip)
				g->stats.bad++;
			else if (g->len) {
				g->line[g->len] = 0;
				sentence(g, g->line);
			}
			g->len = 0;
			g->skip = 0;
		} else if (c == '$') {
			g->len = 0;		/* a sentence begins here, whatever came before on the line */
			g->skip = 0;
			g->line[g->len++] = c;
		} else if (g->len + 1 >= sizeof(g->line)) {
			g->skip = 1;
		} else {
			g->line[g->len++] = c;
		}
	}
}

int gps_clock_off(struct gps_clock *c, int64_t off_ns)
{
	int64_t apart;

	if (off_ns <= GPS_CLOCK_SLACK_NS && off_ns >= -GPS_CLOCK_SLACK_NS) {
		c->doubted = 0;
		return 0;
	}
	if (c->doubted && !__builtin_sub_overflow(off_ns, c->by_ns, &apart) &&
	    apart <= GPS_CLOCK_SLACK_NS && apart >= -GPS_CLOCK_SLACK_NS) {
		c->doubted = 0;
		return 1;
	}
	c->doubted = 1;
	c->by_ns = off_ns;
	return 0;
}

/* Optional fallback: when /dev/ttyS2 is held by w1700k-gpsd, connect to its clean
 * NMEA-only local TCP mirror on 127.0.0.1:57021 so sniffers & GPS Viewer coexist cleanly. */
static int gps_open_local_mirror(void)
{
	int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	struct sockaddr_in sa;

	if (s < 0)
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(57021);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(s, (const struct sockaddr *)&sa, sizeof(sa)) < 0) {
		if (errno != EINPROGRESS) {
			close(s);
			return -1;
		}
		struct pollfd pfd = { .fd = s, .events = POLLOUT };
		int err = 0;
		socklen_t elen = sizeof(err);

		if (poll(&pfd, 1, 200) <= 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
			close(s);
			return -1;
		}
	}
	return s;
}

int gps_open(const char *path, long baud)
{
	struct termios tio;
	struct stat st;
	speed_t speed = baud == 115200 ? B115200 : baud == 230400 ? B230400 : baud == 460800 ? B460800 :
			baud == 921600 ? B921600 : B0;
	int fd, err;

	if (speed == B0) {
		errno = EINVAL;
		return -1;
	}
	fd = open(path, O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return -1;
	/* A file would be read at once and to its end, as if all of it had just been said. */
	if (fstat(fd, &st)) {
		err = errno;
		goto fail;
	}
	if (!S_ISCHR(st.st_mode) && !S_ISFIFO(st.st_mode)) {
		err = ENOTTY;
		goto fail;
	}
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		if (errno == EWOULDBLOCK && strcmp(path, "/dev/ttyS2") == 0) {
			int mirror = gps_open_local_mirror();

			if (mirror >= 0) {
				close(fd);
				return mirror;
			}
		}
		err = errno == EWOULDBLOCK ? EBUSY : errno;
		goto fail;
	}
	if (!isatty(fd))
		return fd;
#ifdef HAVE_SERIAL_TYPE
	{
		/* A port the device tree leaves disabled still has its device file: it is of no
		 * type. (Without this it opens, and reading it fails.) */
		struct serial_struct serial;

		if (!ioctl(fd, TIOCGSERIAL, &serial) && serial.type == PORT_UNKNOWN) {
			err = ENODEV;
			goto fail;
		}
	}
#endif
	if (tcgetattr(fd, &tio) < 0) {
		err = errno;
		goto fail;
	}
	cfmakeraw(&tio);
	tio.c_cflag &= ~(tcflag_t)(CSTOPB | CRTSCTS | PARENB);
	tio.c_cflag |= CLOCAL | CREAD;
	tio.c_cc[VMIN] = 1;
	tio.c_cc[VTIME] = 0;
	cfsetispeed(&tio, speed);
	cfsetospeed(&tio, speed);
	if (tcsetattr(fd, TCSANOW, &tio) < 0) {
		err = errno;
		goto fail;
	}
	tcflush(fd, TCIFLUSH);
	/* Default WAAS/SBAS on (volatile, zero NVRAM write) on the real AG3352 UART. */
	if (strcmp(path, "/dev/ttyS2") == 0) {
		int wfd = open(path, O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

		if (wfd >= 0) {
			static const char waas_init[] =
				"\r\n$PAIR410,1*22\r\n"
				"\r\n$PAIR400,2*20\r\n"
				"\r\n$PAIR410,1*22\r\n";
			ssize_t ignored = write(wfd, waas_init, sizeof(waas_init) - 1);
			(void)ignored;
			close(wfd);
		}
	}
	return fd;
fail:
	close(fd);
	errno = err;
	return -1;
}
