// SPDX-License-Identifier: MIT
/*
 * w1700k-sniffd [--device DEV] [--listen ADDRESS] [--port N] [--format pcapng|pcap]
 *               [--header ppi|radiotap] [--frames mgmt|all] [--rate 40|80|160] [--lo HZ]
 *               [--filter MHZ] [--channels LIST] [--gain auto|agc|LNA,LPF] [--workers N]
 *               [--bad-fcs] [--no-phy-records] [--noise-dbm DBM|none] [--cal DB] [--open-db DB]
 *               [--shed-ms MS]
 *               [--drop-ms MS] [--pump-cpu N] [--gps PORT] [--gps-baud N] [--set-clock]
 *               [--load COMMAND] [--eeprom FILE] [--status FILE] [--state FILE]
 * w1700k-sniffd --replay FILE [--ci16] [--write FILE] [--serve-clients N] [--gps FILE]
 *               [--gain-steps S:DB[,S:DB]...] [--rate ..., --lo ...]
 * w1700k-sniffd --gps-only --gps PORT [--gps-baud N] [--set-clock]
 *
 * The 2.4 GHz band as 802.11 frames. On a unit: brings the radio up on band 0 (after COMMAND
 * has downloaded our firmware), streams the whole band into the driver's ring, and serves what
 * it receives in it as a pcapng stream of 802.11 frames to every connection on ADDRESS:PORT
 * (sniffer/README.md). With --replay it does the same to a recording, on any machine: FILE as
 * the ring holds it (sample words), or with --ci16 as sdr-recv records it.
 *
 * --frames mgmt (the default): management frames, which is what a survey of the networks in
 * range is made of, and the rest of the traffic passed over as soon as its first octets show
 * what it is. --frames all: every frame, and (behind radiotap) a record of every PPDU that
 * could not be read.
 *
 * --header ppi (the default): how a frame was received stands before it in a PPI header, which
 * has a field for where, and which Wireshark and Kismet read that from. --header radiotap: in
 * a radiotap header, which says more of the frame and has no such field. Either way, where the
 * frame was received is also an option of its pcapng block (capture.h).
 *
 * --noise-dbm DBM (the default: -95): what the noise of the receiver's front end in a channel
 * is taken to be. A frame's level in dBm is then that plus the frame's ratio to that noise,
 * which is measured: an estimate, as good as the figure. --cal DB: a measured figure instead,
 * what the converter's full scale is in dBm at the gain the stream begins with (with --gain
 * auto: the ladder's first rung). --noise-dbm none: no level in dBm unless --cal gives one.
 * Either way the level follows the gain down the ladder (sniff.h, sniff_gain), by the steps as
 * they were measured; where a step was not, the level is the frame's ratio to all of the
 * channel's noise over the figure, which says too little. --gain-steps, for a recording during
 * which the gain was changed: from S seconds in, it was DB under what the recording began with
 * ("unknown": by an amount not known).
 *
 * --gps PORT: the unit's GPS receiver (gps.h), read for as long as this runs. Every frame is
 * then served with the last fix that had come when it was on the air (capture.h says in what
 * form), and the times in the stream are kept to the receiver's; with --set-clock the system's
 * clock is too. With --replay, --gps names a file of the receiver's sentences instead: the
 * recording is taken to begin at the first fix in it that has a date, and each fix to have
 * come at its own time. With --gps-only the radio is left alone and the receiver is all that is
 * read: what it is doing is printed once a second (never where the unit is; and the status is
 * written, if a file for it is named), for looking at it while the sniffer is stopped.
 *
 * --write FILE: the capture into a file, beside the connections on a unit and in place of them
 * for a recording. The file ends where the file system stops taking it: that is said once, the
 * status has why (write_error) and the connections are served on; a replay whose file did not
 * take all of it ends with status 1.
 *
 * An option's value that cannot be used (no number where one goes, or one outside what the
 * option means) is refused with the option's name before anything is begun: status 2.
 *
 * The radio is the unit's one receiver. While this runs, the host's `w1700k` cannot stream;
 * `w1700k load` stops it first (host/w1700k/radio.py), and a restart of the unit brings it back.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "hw/mt7996/probe_page.h"
#include "mac_mon.h"
#include "radio.h"
#include "radio/radio_cmd.h"
#include "server.h"
#include "sniff.h"
#include "w1700k_sdr.h"

#define RING_BYTES (16u << 20)
#define GAIN_AUTO 0
#define GAIN_AGC 1
#define GAIN_FIXED 2
#define CLIP 7000		/* a sample this large: the converter is nearly full */
#define CLIP_LOOKS_STEP 8	/* sustained clipped looks required before stepping gain down */
#define QUIET 1000		/* nothing larger than this for QUIET_SECONDS: room for more gain */
#define QUIET_SECONDS 10
#define GPS_AGAIN_S 2		/* between two tries to open the receiver's port */
#define GPS_SILENT_NS 5000000000ull	/* no sentence for this long: nothing is being said */
#define GPS_FRESH_NS 250000000ull	/* a sentence read no later than this after it came is "now":
					 * the slack a clock is given anyway (GPS_CLOCK_SLACK_NS) */

/* The vendor's own ladder of forced gains, strongest first (include/hw/mt7996/phy.h, RXGAIN). */
static const int ladder[][2] = { { 4, 9 }, { 3, 9 }, { 2, 9 }, { 1, 9 }, { 0, 9 }, { 0, 5 }, { 0, 0 } };
#define RUNGS ((int)(sizeof(ladder) / sizeof(ladder[0])))
/* How far under the first each rung is, in dB, by the steps measured with a tone (the same
 * place): the four of the LNA to a tenth of a dB, the filter's as "about 2 dB a step", and the
 * filter's last, which does not follow the others, not at all. */
static const float ladder_less_db[] = { 0.0f, 5.6f, 11.4f, 17.5f, 24.3f, 32.3f, SNIFF_GAIN_UNKNOWN };
_Static_assert(sizeof(ladder_less_db) / sizeof(ladder_less_db[0]) == sizeof(ladder) / sizeof(ladder[0]),
	       "a figure for every rung");

struct options {
	const char *device, *replay, *write_path, *listen, *load, *eeprom, *status, *state, *gps, *gain_steps;
	int port, ci16, gain_mode, lna, lpf, pump_cpu, filter_mhz, serve_clients, shed_given, drop_given;
	int set_clock, gps_only, triband, mac_dwell_ms;
	long gps_baud;
	struct sniff_cfg sniff;
};

/* The GPS receiver, read on a thread of its own for as long as the program runs. */
struct locator {
	const struct options *o;
	pthread_t thread;
	atomic_int started;
	atomic_int quit;
	/* the thread's own */
	int fresh;			/* what was just read had only just come: it is what the receiver
					 * says now, not what had piled up */
	uint64_t read_ns;		/* when it was read (CLOCK_MONOTONIC) */
	struct gps_clock clock;		/* the system's */
	pthread_mutex_t lock;		/* of what follows */
	struct sniff *s;		/* the stream that is running, if one is */
	int open, err, ended;		/* the port is open; or why it is not (errno), or that it was and
					 * has ended */
	struct gps_stats stats;
	int have_fix, clock_err;
	struct gps_fix fix;		/* the last */
	uint64_t fix_ns, heard_ns;	/* when it came, and the last sentence (CLOCK_MONOTONIC) */
	uint64_t clock_sets;
};

struct sink {
	struct server *server;
	FILE *file;
	const char *path;		/* the file's */
	pthread_mutex_t lock;
	_Atomic uint64_t blocks;
	atomic_int file_errno;		/* why the file ends before the capture does, once it does */
};

struct device {
	int fd;
	void *map;
	size_t map_len;
	struct ring_view view;
	pthread_t pump;
	struct w1700k_sdr_stream_rx rx;
	int rc, err, cpu;
	atomic_int done;
};

static volatile sig_atomic_t stopping;
static struct locator locator = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void on_signal(int sig)
{
	if (sig != SIGUSR1)
		stopping = 1;
}

static uint64_t wall_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint64_t mono_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("w1700k-sniffd: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

/* The file has taken less than it was given (a full disk, mostly): it ends there, since blocks
 * behind a gap would not be a capture, and that is said once. The connections are served on. */
static void file_failed(struct sink *k, int err)
{
	if (atomic_load(&k->file_errno))
		return;
	atomic_store(&k->file_errno, err ? err : EIO);
	say("%s: %s: the capture in the file ends here", k->path, strerror(err ? err : EIO));
}

static void emit(void *ctx, const uint8_t *block, size_t len)
{
	struct sink *k = ctx;

	if (!len)
		return;
	atomic_fetch_add(&k->blocks, 1);
	if (k->server)
		server_emit(k->server, block, len);
	if (k->file) {
		pthread_mutex_lock(&k->lock);
		if (!atomic_load(&k->file_errno) && fwrite(block, 1, len, k->file) != len)
			file_failed(k, errno);
		pthread_mutex_unlock(&k->lock);
	}
}

/* The file closed. What it had not yet been given to the disk goes there now, and may be what
 * does not fit. 0: the file holds the whole capture, or there was no file. */
static int file_close(struct sink *k)
{
	if (!k->file)
		return 0;
	pthread_mutex_lock(&k->lock);
	if (fflush(k->file))
		file_failed(k, errno);
	if (fclose(k->file))
		file_failed(k, errno);
	k->file = NULL;
	pthread_mutex_unlock(&k->lock);
	return atomic_load(&k->file_errno) != 0;
}

/* ---- options ---------------------------------------------------------------------------------- */

static int usage(void)
{
	fprintf(stderr,
		"usage: w1700k-sniffd [--device DEV] [--listen ADDRESS] [--port N] [--format pcapng|pcap]\n"
		"       [--header ppi|radiotap] [--frames mgmt|all] [--rate 40|80|160] [--lo HZ] [--filter MHZ]\n"
		"       [--channels LIST] [--gain auto|agc|LNA,LPF]\n"
		"       [--workers N] [--bad-fcs] [--no-phy-records] [--noise-dbm DBM|none] [--cal DB]\n"
		"       [--open-db DB] [--shed-ms MS] [--beacon-dedup-ms MS] [--triband] [--mac-dwell-ms MS]\n"
		"       [--drop-ms MS] [--pump-cpu N] [--gps PORT] [--gps-baud 115200|230400|460800|921600]\n"
		"       [--set-clock] [--load COMMAND] [--eeprom FILE] [--status FILE] [--state FILE]\n"
		"       w1700k-sniffd --replay FILE [--ci16] [--write FILE] [--serve-clients N] [--gps FILE]\n"
		"       [--gain-steps S:DB[,S:DB]...] [--rate ...] [--lo ...]\n"
		"       w1700k-sniffd --gps-only --gps PORT [--gps-baud N] [--set-clock]\n");
	return 2;
}

/* "1-13", "1,6,11", "1-11,14": the channels as bits. 0: not a list. */
static uint16_t channel_list(const char *text)
{
	uint16_t mask = 0;

	while (*text) {
		char *end;
		long a = strtol(text, &end, 10), b = a;

		if (end == text)
			return 0;
		if (*end == '-') {
			text = end + 1;
			b = strtol(text, &end, 10);
			if (end == text)
				return 0;
		}
		if (a < 1 || b > 14 || a > b || (*end && (*end != ',' || !end[1])))
			return 0;
		for (long c = a; c <= b; c++)
			mask |= (uint16_t)(1u << c);
		text = *end ? end + 1 : end;
	}
	return mask;
}

/* A number and nothing else, from lo to hi: 0. "", "12x", "nan" and "1e999" are none, where
 * atof() makes 0, 12, a number no comparison holds for, and infinity of them. */
static int number(const char *text, double lo, double hi, double *out)
{
	char *end;
	double v;

	errno = 0;
	v = strtod(text, &end);
	if (end == text || *end || errno == ERANGE || !(v >= lo && v <= hi))
		return -1;
	*out = v;
	return 0;
}

static int whole(const char *text, long lo, long hi, long *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(text, &end, 10);
	if (end == text || *end || errno == ERANGE || v < lo || v > hi)
		return -1;
	*out = v;
	return 0;
}

static int parse(int argc, char **argv, struct options *o)
{
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
		double x = 0;
		long k = 0;

		if (!strcmp(a, "--bad-fcs")) {
			o->sniff.bad_fcs = 1;
		} else if (!strcmp(a, "--no-phy-records")) {
			o->sniff.phy_records = 0;
		} else if (!strcmp(a, "--ci16")) {
			o->ci16 = 1;
		} else if (!strcmp(a, "--verbose")) {
			o->sniff.verbose = 1;
		} else if (!strcmp(a, "--set-clock")) {
			o->set_clock = 1;
		} else if (!strcmp(a, "--gps-only")) {
			o->gps_only = 1;
		} else if (!strcmp(a, "--triband")) {
			o->triband = 1;
		} else if (!v) {
			return -1;
		} else if (!strcmp(a, "--mac-dwell-ms")) {
			if (whole(v, 20, 2000, &k)) {
				say("--mac-dwell-ms: 20 to 2000 (ms)");
				return -1;
			}
			o->mac_dwell_ms = (int)k, i++;
		} else if (!strcmp(a, "--device")) {
			o->device = v, i++;
		} else if (!strcmp(a, "--replay")) {
			o->replay = v, i++;
		} else if (!strcmp(a, "--write")) {
			o->write_path = v, i++;
		} else if (!strcmp(a, "--listen")) {
			struct in_addr address;

			if (inet_pton(AF_INET, v, &address) != 1) {
				say("--listen: an IPv4 address, as in 10.77.0.1");
				return -1;
			}
			o->listen = v, i++;
		} else if (!strcmp(a, "--port")) {
			if (whole(v, 1, 65535, &k)) {
				say("--port: 1 to 65535");
				return -1;
			}
			o->port = (int)k, i++;
		} else if (!strcmp(a, "--serve-clients")) {
			if (whole(v, 1, SERVER_CLIENTS_MAX, &k)) {
				say("--serve-clients: 1 to %d connections", SERVER_CLIENTS_MAX);
				return -1;
			}
			o->serve_clients = (int)k, i++;
		} else if (!strcmp(a, "--format")) {
			if (strcmp(v, "pcapng") && strcmp(v, "pcap"))
				return -1;
			o->sniff.format = !strcmp(v, "pcap") ? CAP_PCAP : CAP_PCAPNG, i++;
		} else if (!strcmp(a, "--header")) {
			if (strcmp(v, "radiotap") && strcmp(v, "ppi"))
				return -1;
			o->sniff.header = !strcmp(v, "ppi") ? CAP_HEADER_PPI : CAP_HEADER_RADIOTAP, i++;
		} else if (!strcmp(a, "--gain-steps")) {
			o->gain_steps = v, i++;
		} else if (!strcmp(a, "--gps")) {
			o->gps = v, i++;
		} else if (!strcmp(a, "--gps-baud")) {
			o->gps_baud = whole(v, 1, 4000000, &k) ? 0 : k, i++;	/* which ones: below */
		} else if (!strcmp(a, "--frames")) {
			if (strcmp(v, "mgmt") && strcmp(v, "all"))
				return -1;
			o->sniff.frames = !strcmp(v, "all") ? SNIFF_FRAMES_ALL : SNIFF_FRAMES_MGMT, i++;
		} else if (!strcmp(a, "--rate")) {
			o->sniff.fs = number(v, 1, 1000, &x) ? 0 : x * 1e6, i++;	/* which ones: below */
		} else if (!strcmp(a, "--lo")) {
			o->sniff.lo_hz = number(v, 0, 1e11, &x) ? 0 : x, i++;	/* which ones: below */
		} else if (!strcmp(a, "--filter")) {
			/* the widths the radio's filter has (firmware/radio/rfctl.c); any other it refuses,
			 * at every bring-up, on the unit */
			if (whole(v, 20, 320, &k) || (k != 20 && k != 40 && k != 80 && k != 160 && k != 320)) {
				say("--filter: 20, 40, 80, 160 or 320 (MHz)");
				return -1;
			}
			o->filter_mhz = (int)k, i++;
		} else if (!strcmp(a, "--channels")) {
			if (!(o->sniff.channels = channel_list(v)))
				return -1;
			i++;
		} else if (!strcmp(a, "--gain")) {
			int lna, lpf, used = 0;

			if (!strcmp(v, "auto")) {
				o->gain_mode = GAIN_AUTO;
			} else if (!strcmp(v, "agc")) {
				o->gain_mode = GAIN_AGC;
			} else if (sscanf(v, "%d,%d%n", &lna, &lpf, &used) == 2 && !v[used] && lna >= 0 && lna <= 4 &&
				   lpf >= 0 && lpf <= 9) {
				o->gain_mode = GAIN_FIXED;
				o->lna = lna, o->lpf = lpf;
			} else {
				say("--gain: auto, agc, or LNA,LPF (0 to 4, 0 to 9)");
				return -1;
			}
			i++;
		} else if (!strcmp(a, "--workers")) {
			if (whole(v, 1, 8, &k)) {
				say("--workers: 1 to 8");
				return -1;
			}
			o->sniff.workers = (int)k, i++;
		} else if (!strcmp(a, "--cal")) {
			if (number(v, -300, 300, &x)) {
				say("--cal: the level of full scale in dBm, a number from -300 to 300");
				return -1;
			}
			o->sniff.have_cal = 1, o->sniff.cal_db = (float)x, i++;
		} else if (!strcmp(a, "--noise-dbm")) {
			char *end;
			double dbm = strtod(v, &end);

			o->sniff.have_noise = strcmp(v, "none") != 0;
			if (o->sniff.have_noise && (end == v || *end || !(dbm >= -120 && dbm <= -60))) {
				say("--noise-dbm: a level from -120 to -60, or none");
				return -1;
			}
			o->sniff.noise_dbm = (float)dbm, i++;
		} else if (!strcmp(a, "--open-db")) {
			/* at or under the noise everything is a burst; far over it nothing is */
			if (number(v, 1, 40, &x)) {
				say("--open-db: how far over its noise a channel opens a burst, 1 to 40 (dB)");
				return -1;
			}
			o->sniff.open_db = (float)x, i++;
		} else if (!strcmp(a, "--beacon-dedup-ms")) {
			if (number(v, 0, 10000, &x)) {
				say("--beacon-dedup-ms: 0 to 10000 (ms)");
				return -1;
			}
			o->sniff.beacon_dedup_s = x / 1e3, i++;
		} else if (!strcmp(a, "--shed-ms") || !strcmp(a, "--drop-ms")) {
			/* under 0 everything would be behind, and with --drop-ms nothing read at all */
			if (number(v, 0, 1e12, &x)) {
				say("%s: milliseconds, 0 or more", a);
				return -1;
			}
			if (a[2] == 's')
				o->sniff.shed_s = x / 1e3, o->shed_given = 1;
			else
				o->sniff.drop_s = x / 1e3, o->drop_given = 1;
			i++;
		} else if (!strcmp(a, "--pump-cpu")) {
			if (whole(v, 0, CPU_SETSIZE - 1, &k)) {
				say("--pump-cpu: a processor's number, from 0");
				return -1;
			}
			o->pump_cpu = (int)k, i++;
		} else if (!strcmp(a, "--load")) {
			o->load = v, i++;
		} else if (!strcmp(a, "--eeprom")) {
			o->eeprom = v, i++;
		} else if (!strcmp(a, "--status")) {
			o->status = v, i++;
		} else if (!strcmp(a, "--state")) {
			o->state = v, i++;
		} else {
			return -1;
		}
	}
	if (o->sniff.fs != 40e6 && o->sniff.fs != 80e6 && o->sniff.fs != 160e6) {
		say("--rate: 40, 80 or 160 (Msps)");
		return -1;
	}
	/* The channel oscillators are tables of at most 640 samples (ddc.c): an LO on the 250 kHz
	 * grid keeps every channel's exact. */
	if (o->sniff.lo_hz < 2.08e9 || o->sniff.lo_hz > 2.74e9 || fmod(o->sniff.lo_hz, 250e3) != 0) {
		say("--lo: 2080 to 2740 MHz, a multiple of 250 kHz");
		return -1;
	}
	if (o->gps_baud != 115200 && o->gps_baud != 230400 && o->gps_baud != 460800 && o->gps_baud != 921600) {
		say("--gps-baud: 115200, 230400, 460800 or 921600");
		return -1;
	}
	if (o->sniff.have_cal && o->gain_mode == GAIN_AGC && !o->replay) {
		say("--cal: a calibration holds for a gain that is known, and --gain agc leaves it to the radio");
		return -1;
	}
	if (o->gain_steps && !o->replay) {
		say("--gain-steps: for a recording (--replay)");
		return -1;
	}
	if (!o->filter_mhz)
		o->filter_mhz = (int)(o->sniff.fs / 1e6);
	return 0;
}

/* ---- a recording played back ------------------------------------------------------------------- */

/* "0.5:11.4,2:0,3.5:unknown": the changes of gain a recording was made through, each from so many
 * seconds in and so many dB under the gain it began with. How many, or -1. */
static int gain_steps(const char *text, double fs, int64_t *at, float *less_db)
{
	double before = -1;
	int n = 0;

	while (*text) {
		char *end;
		const double s = strtod(text, &end);

		if (end == text || *end != ':' || !(s >= 0 && s > before && s < 1e6) || n == SNIFF_GAINS)
			return -1;
		text = end + 1;
		if (!strncmp(text, "unknown", 7)) {
			less_db[n] = SNIFF_GAIN_UNKNOWN;
			end = (char *)text + 7;
		} else {
			less_db[n] = strtof(text, &end);
			if (end == text || !(less_db[n] >= 0 && less_db[n] <= 100))
				return -1;
		}
		if (*end && (*end != ',' || !end[1]))
			return -1;
		at[n++] = (int64_t)llround(s * fs);
		before = s;
		text = *end ? end + 1 : end;
	}
	return n ? n : -1;
}

struct fixes {
	struct gps_fix *v;
	size_t n, cap;
};

static void keep_fix(void *ctx, const struct gps_fix *fix)
{
	struct fixes *k = ctx;

	if (!fix->utc_ns)
		return;			/* without a date there is no saying when it came */
	if (k->n == k->cap) {
		size_t cap = k->cap ? 2 * k->cap : 64;
		struct gps_fix *v = realloc(k->v, cap * sizeof(*v));

		if (!v)
			return;
		k->v = v;
		k->cap = cap;
	}
	k->v[k->n++] = *fix;
}

/* What the receiver said while a recording was made: the fixes in it that have a date. */
static int read_fixes(const char *path, struct fixes *out)
{
	struct gps *g = gps_new(keep_fix, out);
	FILE *f = fopen(path, "rb");
	char buf[4096];
	size_t n;

	if (!g || !f) {
		say("%s: %s", path, f ? "no memory" : strerror(errno));
		if (f)
			fclose(f);
		gps_free(g);
		return -1;
	}
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		gps_feed(g, buf, n);
	gps_feed(g, "\n", 1);		/* a last sentence without its end of line */
	fclose(f);
	gps_free(g);
	if (!out->n) {
		say("%s: no fix with a date in it", path);
		return -1;
	}
	return 0;
}

static int replay(const struct options *o, struct sink *sink)
{
	const uint32_t slots = 1536;
	struct sniff_cfg cfg = o->sniff;
	struct sniff_stats st;
	struct ring_view view = { 0 };
	struct stat sb;
	struct sniff *s = NULL;
	struct fixes fixes = { 0 };
	int64_t step_at[SNIFF_GAINS];
	float step_less_db[SNIFF_GAINS];
	int n_steps = 0;
	uint64_t n, completed, epoch = 0;
	struct timespec began, ended, cpu_began, cpu_ended;
	uint32_t *ctrl = NULL, *words = MAP_FAILED;
	const int fd = open(o->replay, O_RDONLY | O_CLOEXEC);
	const size_t per = 4;		/* octets a sample, either way */
	size_t mapped = 0;
	int rc = 1;

	if (fd < 0 || fstat(fd, &sb)) {
		say("%s: %s", o->replay, strerror(errno));
		if (fd >= 0)
			close(fd);
		return 1;
	}
	n = (uint64_t)sb.st_size / (SLICE_SAMPLES * per);
	if (!n) {
		say("%s: not a recording of whole slices", o->replay);
		close(fd);
		return 1;
	}
	/* The recording is mapped, not read into memory: its pages come from the file as they are
	 * looked at and can be let go again, so a recording may be longer than the memory there
	 * is (160 Msps is 640 MB a second). --ci16 rewrites the words where they lie, in pages of
	 * its own, and those do take the recording's size in memory. */
	mapped = (size_t)n * SLICE_BYTES;
	if ((uint64_t)mapped / SLICE_BYTES == n)
		words = mmap(NULL, mapped, o->ci16 ? PROT_READ | PROT_WRITE : PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	ctrl = malloc((size_t)(n + slots + 65) * sizeof(*ctrl));
	if (words == MAP_FAILED || !ctrl) {
		say("%s: no room for it (%llu MB of addresses%s)", o->replay, (unsigned long long)(sb.st_size >> 20),
		    o->ci16 ? ", and of memory" : "");
		goto out;
	}
	if (o->ci16)		/* int16 I then int16 Q, little-endian, on the 14-bit scale: into sample words */
		for (uint64_t i = 0; i < n * SLICE_SAMPLES; i++) {
			int vi = (int16_t)(words[i] & 0xffffu), vq = (int16_t)(words[i] >> 16);

			vi = vi > 8191 ? 8191 : vi < -8192 ? -8192 : vi;
			vq = vq > 8191 ? 8191 : vq < -8192 ? -8192 : vq;
			words[i] = ((uint32_t)vi & 0x3fffu) << 16 | ((uint32_t)vq & 0x3fffu);
		}
	for (uint64_t i = 0; i < n + slots + 65; i++)
		ctrl[i] = (uint32_t)SLICE_BYTES << 16;
	completed = n;
	view.completed = &completed;
	view.ctrl = ctrl;
	view.slices = (const uint8_t *)words;
	view.n_slices = (uint32_t)(n + slots + 65);
	view.slots = slots;
	view.final = 1;
	/* A recording does not run away: everything is decoded. Unless asked, to see the receiver
	 * fall behind: then what lies more than --shed-ms (--drop-ms) before the recording's end
	 * is as far behind as that. */
	if (!o->shed_given)
		cfg.shed_s = 1e9;
	if (!o->drop_given)
		cfg.drop_s = 1e9;
	clock_gettime(CLOCK_MONOTONIC, &began);
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_began);
	if (o->gps && read_fixes(o->gps, &fixes))
		goto out;
	if (o->gain_steps && (n_steps = gain_steps(o->gain_steps, cfg.fs, step_at, step_less_db)) < 0) {
		say("--gain-steps: SECONDS:DB[,SECONDS:DB]..., later and later, at most %d of them, each DB 0 to 100 "
		    "or \"unknown\"", SNIFF_GAINS);
		goto out;
	}
	s = sniff_new(&cfg, &view, emit, sink);
	if (!s) {
		say("cannot start the receiver");
		goto out;
	}
	/* The recording begins at the first fix, and every fix came at its own time. */
	if (fixes.n)
		epoch = fixes.v[0].utc_ns;
	for (size_t i = 0; i < fixes.n; i++)
		sniff_fix(s, (int64_t)llround(((double)fixes.v[i].utc_ns - (double)epoch) / 1e9 * cfg.fs), &fixes.v[i]);
	for (int i = 0; i < n_steps; i++)
		sniff_gain(s, step_at[i], step_less_db[i]);
	if (sniff_start(s, 0, epoch)) {
		say("cannot start the receiver: no thread for it");
		goto out;
	}
	sniff_drain(s, n);
	sniff_stats(s, &st);
	clock_gettime(CLOCK_MONOTONIC, &ended);
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_ended);
	{
		static uint8_t block[CAP_BLOCK_MAX];	/* what was received and what was not, at its end */

		emit(sink, block, capture_stats(block, cfg.format, sniff_time_ns(s, (int64_t)n * SLICE_SAMPLES),
						st.frames, st.dropped));
	}
	/* What it found, and what that cost: the recording's length, the time it took, and the
	 * processor time of all threads (over the length: the cores a live band like it needs). */
	printf("{\"slices\":%llu,\"bursts\":%llu,\"images\":%llu,\"second_tries\":%llu,\"duplicates\":%llu,\"ppdus\":%llu,\"frames\":%llu,"
	       "\"bad_fcs\":%llu,\"headers_only\":%llu,\"unwanted\":%llu,\"repeats\":%llu,\"dropped\":%llu,"
	       "\"converted\":%llu,\"located\":%llu,\"blocks\":%llu,\"seconds\":%.6f,\"elapsed_s\":%.6f,\"cpu_s\":%.6f}\n",
	       (unsigned long long)st.slices, (unsigned long long)st.bursts, (unsigned long long)st.images,
	       (unsigned long long)st.second_tries, (unsigned long long)st.duplicates, (unsigned long long)st.ppdus,
	       (unsigned long long)st.frames, (unsigned long long)st.bad_fcs, (unsigned long long)st.headers_only,
	       (unsigned long long)st.unwanted, (unsigned long long)st.repeats, (unsigned long long)st.dropped,
	       (unsigned long long)st.converted, (unsigned long long)st.located, (unsigned long long)atomic_load(&sink->blocks),
	       (double)n * SLICE_SAMPLES / cfg.fs,
	       (double)(ended.tv_sec - began.tv_sec) + (double)(ended.tv_nsec - began.tv_nsec) / 1e9,
	       (double)(cpu_ended.tv_sec - cpu_began.tv_sec) + (double)(cpu_ended.tv_nsec - cpu_began.tv_nsec) / 1e9);
	rc = 0;
out:
	sniff_free(s);
	free(fixes.v);
	free(ctrl);
	if (words != MAP_FAILED)
		munmap(words, mapped);
	return rc;
}

/* ---- the unit's GPS receiver -------------------------------------------------------------------- */

/* A fix, on the locator's thread. What the receiver says now goes to the clock and to the
 * stream; what had piled up before it was read (the thread held up) says where the unit was
 * and what time it was then, and is let go. */
static void on_fix(void *ctx, const struct gps_fix *fix)
{
	struct locator *l = ctx;
	int set = 0;

	pthread_mutex_lock(&l->lock);
	l->fix = *fix;
	l->have_fix = 1;
	l->fix_ns = l->read_ns;
	pthread_mutex_unlock(&l->lock);
	if (!l->fresh)
		return;
	if (l->o->set_clock && fix->utc_ns) {
		/* the time now, by the receiver: its fix, and what has passed since that was read */
		const uint64_t now = fix->utc_ns + (mono_ns() - l->read_ns);
		const int64_t off = (int64_t)(now - wall_ns());

		if (gps_clock_off(&l->clock, off)) {
			const struct timespec t = { .tv_sec = (time_t)(now / 1000000000ull),
						    .tv_nsec = (long)(now % 1000000000ull) };
			const int err = clock_settime(CLOCK_REALTIME, &t) ? errno : 0;

			pthread_mutex_lock(&l->lock);
			if (err && !l->clock_err) {
				say("the clock cannot be set by the GPS receiver: %s", strerror(err));
			} else if (!err) {
				char when[32] = "";
				struct tm tm;

				if (gmtime_r(&t.tv_sec, &tm))
					strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
				say("the clock was set by the GPS receiver: %s UTC (it was %.3f s %s)", when,
				    fabs((double)off) / 1e9, off > 0 ? "behind" : "ahead");
			}
			l->clock_err = err;
			l->clock_sets += !err;
			pthread_mutex_unlock(&l->lock);
		}
	}
	pthread_mutex_lock(&l->lock);
	if (l->s)
		set = sniff_fix(l->s, sniff_newest(l->s), fix);
	pthread_mutex_unlock(&l->lock);
	if (set)
		say("the stream's clock was set by the GPS receiver");
}

/* The receiver is read as it speaks: a burst of sentences, then nothing until the next. When a
 * fix came is taken to be when its last sentence was read, which is right when that was read
 * as it came. So it is asked of every read: when was the port last seen empty? What is read
 * now came since then, and if that is no longer ago than GPS_FRESH_NS it is what the receiver
 * says now. If it is longer (this program was stopped and let run again, or held up for want
 * of a processor), what is read had lain there for nobody knows how long. */
static void *locator_main(void *arg)
{
	struct locator *l = arg;
	struct gps *g = gps_new(on_fix, l);
	sigset_t set;
	char buf[4096];
	int said = -1;

	sigfillset(&set);
	pthread_sigmask(SIG_SETMASK, &set, NULL);
	while (g && !atomic_load(&l->quit)) {
		int fd = gps_open(l->o->gps, l->o->gps_baud), err = fd < 0 ? errno : 0;
		struct pollfd p = { .fd = fd, .events = POLLIN };

		pthread_mutex_lock(&l->lock);
		l->open = fd >= 0;
		l->err = err;
		l->ended = 0;
		pthread_mutex_unlock(&l->lock);
		if (err != said) {	/* once, and again when it changes */
			if (err)
				say("the GPS receiver's port %s: %s; trying every %d s", l->o->gps,
				    err == EBUSY ? "another program has it" :
				    err == ENODEV ? "the device tree of this boot leaves it disabled" : strerror(err),
				    GPS_AGAIN_S);
			else
				say("reading the GPS receiver on %s", l->o->gps);
			said = err;
		}
		for (uint64_t empty = 0; fd >= 0 && !atomic_load(&l->quit);) {
			struct gps_stats st;
			ssize_t n;

			if (!poll(&p, 1, 0)) {
				empty = mono_ns();
				if (poll(&p, 1, 200) <= 0)
					continue;
			}
			n = read(fd, buf, sizeof(buf));
			if (n < 0 && (errno == EAGAIN || errno == EINTR))
				continue;
			if (n <= 0)
				break;		/* the port is gone, or whoever wrote to the pipe is */
			l->read_ns = mono_ns();
			l->fresh = empty && l->read_ns - empty <= GPS_FRESH_NS;
			empty = n < (ssize_t)sizeof(buf) ? l->read_ns : 0;	/* a read that filled its buffer
										 * may have left some */
			gps_feed(g, buf, (size_t)n);
			gps_stats(g, &st);
			pthread_mutex_lock(&l->lock);
			if (st.sentences != l->stats.sentences)
				l->heard_ns = l->read_ns;
			l->stats = st;
			pthread_mutex_unlock(&l->lock);
		}
		if (fd >= 0) {
			close(fd);
			pthread_mutex_lock(&l->lock);
			l->open = 0;
			l->ended = 1;
			pthread_mutex_unlock(&l->lock);
			said = -1;	/* opened again, it is said again */
		}
		for (int i = 0; i < GPS_AGAIN_S * 10 && !atomic_load(&l->quit); i++)
			usleep(100000);
	}
	gps_free(g);
	return NULL;
}

/* The stream that fixes go to: `s` while it runs, NULL when it does not. */
static void locator_stream(struct sniff *s)
{
	pthread_mutex_lock(&locator.lock);
	locator.s = s;
	pthread_mutex_unlock(&locator.lock);
}

/* `s` as a JSON string, quotes included: a quote, a backslash or a control character in it
 * (a path, a command, an error's text) cannot end the string early or break the document. */
static void put_json(FILE *out, const char *s)
{
	fputc('"', out);
	for (; *s; s++) {
		const unsigned char c = (unsigned char)*s;

		if (c == '"' || c == '\\')
			fprintf(out, "\\%c", c);
		else if (c < 0x20 || c == 0x7f)
			fprintf(out, "\\u%04x", c);
		else
			fputc(c, out);
	}
	fputc('"', out);
}

/* What the receiver is doing, for the status: never where the unit is. (Its keys are not the
 * status's own "state" and "error": the unit's script looks for those by their text.) */
static void locator_report(FILE *out)
{
	struct locator *l = &locator;
	const char *state;
	char why[96] = "";
	struct gps_stats stats;
	uint64_t clock_sets;
	double fix_age_s = -1.0;
	int dims = 0, differential = 0, satellites = 0, clock_err, set_clock;
	int sats_in_view = 0, sats_with_snr = 0, max_snr_db = 0;

	/* what it knows is taken under its lock, and written once that is given back */
	pthread_mutex_lock(&l->lock);
	const uint64_t now = mono_ns();
	uint64_t heard_age = (l->heard_ns && now >= l->heard_ns) ? (now - l->heard_ns) : 0ull;
	uint64_t fix_age = (l->have_fix && now >= l->fix_ns) ? (now - l->fix_ns) : 0ull;

	if (!atomic_load(&l->started)) {
		state = "off";
	} else if (!l->open) {
		state = l->err == EBUSY ? "busy" : "absent";
		snprintf(why, sizeof(why), "%s", l->err == ENODEV ? "the port is disabled at this boot" :
			 l->err ? strerror(l->err) : l->ended ? "the port closed" : "");
	} else if (!l->heard_ns || heard_age > GPS_SILENT_NS) {
		state = "silent";
	} else if (l->have_fix && fix_age <= (uint64_t)(SNIFF_FIX_KEEPS_S * 1e9)) {
		state = "fix";
		dims = l->fix.dims;
		differential = l->fix.differential;
		satellites = l->fix.satellites;
		sats_in_view = l->stats.sats_in_view;
		sats_with_snr = l->stats.sats_with_snr;
		max_snr_db = l->stats.max_snr_db;
	} else {
		state = "searching";
		sats_in_view = l->stats.sats_in_view;
		sats_with_snr = l->stats.sats_with_snr;
		max_snr_db = l->stats.max_snr_db;
	}
	if (l->have_fix)
		fix_age_s = (double)fix_age / 1e9;
	stats = l->stats;
	clock_sets = l->clock_sets;
	clock_err = l->clock_err;
	set_clock = l->o && l->o->set_clock;
	pthread_mutex_unlock(&l->lock);
	fprintf(out, "{\"receiver\":\"%s\",\"why\":", state);
	put_json(out, why);
	fprintf(out, ",\"dimensions\":%d,\"differential\":%s,\"satellites\":%d,"
		"\"sats_in_view\":%d,\"sats_with_snr\":%d,\"max_snr_db\":%d,"
		"\"fix_age_s\":%.1f,\"sentences\":%llu,\"bad\":%llu,\"fixes\":%llu,\"set_clock\":%s,"
		"\"clock_sets\":%llu,\"clock_error\":",
		dims, differential ? "true" : "false", satellites,
		sats_in_view, sats_with_snr, max_snr_db, fix_age_s,
		(unsigned long long)stats.sentences, (unsigned long long)stats.bad,
		(unsigned long long)stats.fixes, set_clock ? "true" : "false", (unsigned long long)clock_sets);
	put_json(out, clock_err ? strerror(clock_err) : "");
	fputc('}', out);
}

static int locator_current_fix(void *ctx, struct gps_fix *out)
{
	struct locator *l = ctx;
	int ok = 0;

	if (!l || !out)
		return 0;
	pthread_mutex_lock(&l->lock);
	if (l->have_fix && mono_ns() - l->fix_ns <= (uint64_t)(SNIFF_FIX_KEEPS_S * 1e9)) {
		*out = l->fix;
		ok = 1;
	}
	pthread_mutex_unlock(&l->lock);
	return ok;
}

/* ---- the unit's radio -------------------------------------------------------------------------- */

static int dev_ctl(void *ctx, const uint32_t *addr, const uint32_t *val, int n, uint32_t read_addr,
		   uint32_t *read, int n_read)
{
	struct device *d = ctx;
	struct w1700k_sdr_ctl c = { .count = (uint32_t)n, .read_count = (uint32_t)n_read,
				    .read_address = read_addr, .timeout_ms = 2000 };

	for (int i = 0; i < n; i++) {
		c.address[i] = addr[i];
		c.value[i] = val[i];
	}
	if (ioctl(d->fd, W1700K_SDR_CTL, &c) < 0)
		return -errno;
	for (int i = 0; i < n_read; i++)
		read[i] = c.read[i];
	return 0;
}

static void dev_nap(void *ctx, int ms)
{
	(void)ctx;
	usleep((useconds_t)ms * 1000);
}

static int dev_open(struct device *d, const char *path)
{
	struct w1700k_sdr_info info = { 0 };

	d->fd = open(path, O_RDWR | O_CLOEXEC);
	if (d->fd < 0 || ioctl(d->fd, W1700K_SDR_GET_INFO, &info) < 0) {
		say("%s: %s", path, strerror(errno));
		if (d->fd >= 0) {
			close(d->fd);
			d->fd = -1;
		}
		return -1;
	}
	if (info.abi_version != W1700K_SDR_ABI_VERSION ||
	    (info.capabilities & (W1700K_SDR_CAP_STREAM_RX | W1700K_SDR_CAP_CTL)) !=
	    (W1700K_SDR_CAP_STREAM_RX | W1700K_SDR_CAP_CTL)) {
		say("%s: driver ABI %u, this program's %u: the module and the programs come from one build",
		    path, info.abi_version, W1700K_SDR_ABI_VERSION);
		close(d->fd);
		d->fd = -1;
		return -1;
	}
	return 0;
}

/* The ring, mapped: once the firmware is down, since the driver makes it at the first download. */
static int dev_map(struct device *d)
{
	struct w1700k_sdr_stream_rx g = { 0 };
	const struct w1700k_sdr_stream_ring *ring;

	if (d->map) {
		munmap(d->map, d->map_len);
		d->map = NULL;
	}
	if (ioctl(d->fd, W1700K_SDR_STREAM_RX, &g) < 0 || g.slice_bytes != SLICE_BYTES) {
		say("the stream ring's geometry: %s", strerror(errno));
		return -1;
	}
	d->map_len = (size_t)g.header_bytes + (size_t)g.slices * g.slice_bytes;
	d->map = mmap(NULL, d->map_len, PROT_READ, MAP_SHARED, d->fd, 0);
	if (d->map == MAP_FAILED) {
		d->map = NULL;
		say("mapping the stream ring: %s", strerror(errno));
		return -1;
	}
	ring = d->map;
	d->view = (struct ring_view){ .completed = (const uint64_t *)&ring->completed, .ctrl = ring->ctrl,
				      .slices = (const uint8_t *)d->map + g.header_bytes,
				      .n_slices = g.slices, .slots = g.slots };
	return 0;
}

static void dev_unmap(struct device *d)
{
	if (d->map)
		munmap(d->map, d->map_len);
	d->map = NULL;
}

/* The pump (kernel/w1700k_sdr/pump.c) on a thread of its own, on its own CPU and before
 * everything else: held up for 10 ms it runs the radio out of descriptors. */
static void *pump_main(void *arg)
{
	struct device *d = arg;
	sigset_t set;

	sigfillset(&set);
	sigdelset(&set, SIGUSR1);
	pthread_sigmask(SIG_SETMASK, &set, NULL);
	if (d->cpu >= 0) {
		cpu_set_t cpus;

		CPU_ZERO(&cpus);
		CPU_SET(d->cpu, &cpus);
		sched_setaffinity(0, sizeof(cpus), &cpus);
	}
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -20);
	d->rc = ioctl(d->fd, W1700K_SDR_STREAM_RX, &d->rx);
	d->err = errno;
	atomic_store(&d->done, 1);
	return NULL;
}

static void stream_stop(struct device *d, const struct radio_io *io, uint32_t req);

static int stream_start(struct device *d, const struct radio_io *io, uint32_t *req, struct radio_err *err)
{
	const uint32_t args[4] = { RADIO_PACKING_RAW };
	uint32_t res = 0, word = 0;

	if (radio_post(io, RADIO_OP_STREAM, args, req, err))
		return -1;
	usleep(50000);
	int ack = radio_acked(io, *req, &res, err);

	if (ack != 0) {	/* acknowledged at once: refused (or WM trapped) */
		if (ack > 0)
			snprintf(err->text, sizeof(err->text), "our WM refused the stream (result %#x)", res);
		return -1;
	}
	d->rx = (struct w1700k_sdr_stream_rx){
		.timeout_ms = W1700K_SDR_STREAM_TIMEOUT_MAX, .idle_ms = 300,
		.go_address = MT7996_PROBE_WM_GO, .go_value = MT7996_PROBE_GO_MAGIC,
		.stop_address = MT7996_PROBE_WM_GO, .stop_value = MT7996_PROBE_STOP_MAGIC,
	};
	atomic_store(&d->done, 0);
	if (pthread_create(&d->pump, NULL, pump_main, d)) {
		const uint32_t stop_addr = MT7996_PROBE_WM_GO, stop_val = MT7996_PROBE_STOP_MAGIC;

		io->ctl(io->ctx, &stop_addr, &stop_val, 1, 0, NULL, 0);
		snprintf(err->text, sizeof(err->text), "no thread for the pump");
		return -1;
	}
	/* Running once the producer has taken the go word (it reads as 0 then). Not waited for
	 * once the program is asked to stop: stopping the pump takes its own time (stream_stop),
	 * and the unit's script gives the program ten seconds in all. */
	for (int waited = 0; waited < 10000 && !stopping; waited += 100) {
		usleep(100000);
		if (atomic_load(&d->done))
			break;
		if (!io->ctl(io->ctx, NULL, NULL, 0, MT7996_PROBE_WM_GO, &word, 1) && !word)
			return 0;
	}
	if (stopping && !atomic_load(&d->done))
		snprintf(err->text, sizeof(err->text), "asked to stop while the stream was starting");
	else
		snprintf(err->text, sizeof(err->text), "the producer did not take the go word (pump: %s)",
			 atomic_load(&d->done) ? strerror(d->err) : "running");
	/* The pump is not left where it is. It holds the device for as long as it runs (seven
	 * days, if nothing ends it): the next try's download and its look at the ring would wait
	 * behind it, and a second pump beside it would be handed this one's results. */
	stream_stop(d, io, *req);
	return -1;
}

/* Stop the pump (it tells the producer), then wait for our WM to acknowledge the stream. */
static void stream_stop(struct device *d, const struct radio_io *io, uint32_t req)
{
	struct radio_err err;
	uint32_t res;

	/* The signal is what ends the pump's call, and one that comes before the pump is in its
	 * call ends nothing: it is sent until the pump has come back. */
	while (!atomic_load(&d->done)) {
		pthread_kill(d->pump, SIGUSR1);
		usleep(10000);
	}
	pthread_join(d->pump, NULL);
	for (int waited = 0; waited < 6000 && radio_acked(io, req, &res, &err) == 0; waited += 100)
		usleep(100000);
}

/* A file written anew beside `path`, to take its place once it is whole (file_done): whoever
 * reads `path` never finds half a file. NULL: no path, or no file can be made there. */
static FILE *file_begin(const char *path, char *tmp, size_t size)
{
	/* (a name too long for `tmp` is no file's, with or without the four characters more) */
	if (!path || snprintf(tmp, size, "%s.tmp", path) >= (int)size)
		return NULL;
	return fopen(tmp, "w");
}

/* In place if all of it was written; if not, what was there before stays. */
static void file_done(FILE *f, const char *tmp, const char *path)
{
	const int failed = ferror(f);

	if (fclose(f) || failed)
		unlink(tmp);
	else
		rename(tmp, path);
}

static void write_file(const char *path, const char *text)
{
	char tmp[PATH_MAX];
	FILE *f = file_begin(path, tmp, sizeof(tmp));

	if (!f)
		return;
	fputs(text, f);
	file_done(f, tmp, path);
}

/* What the unit is doing, for `w1700k-sniffer status` and for whoever looks. It is written
 * into its file a piece at a time by the C library: there is no buffer of ours for a piece to
 * be too long for. */
static void report(const struct options *o, const char *state, const char *error, struct sniff *s,
		   struct mac_mon *mm, struct sink *sink, int rung)
{
	struct sniff_stats st = { 0 };
	struct mac_mon_stats ms = { 0 };
	struct server_stats sv = { 0 };
	const int file_errno = atomic_load(&sink->file_errno);
	char tmp[PATH_MAX];
	FILE *t = file_begin(o->status, tmp, sizeof(tmp));

	if (!t)
		return;
	if (s)
		sniff_stats(s, &st);
	if (mm)
		mac_mon_stats(mm, &ms);
	if (sink->server)
		server_stats(sink->server, &sv);
	fprintf(t, "{\"state\":\"%s\",\"error\":", state);
	put_json(t, error);				/* it may name a path or a command of the owner's */
	fprintf(t, ",\"listen\":\"%s:%d\",\"listening\":%s,\"clients\":%d,"
		"\"accepted\":%llu,\"clients_dropped\":%llu,\"bytes_sent\":%llu,\"write_error\":",
		o->listen, o->port, sv.listening ? "true" : "false", sv.connected,
		(unsigned long long)sv.accepted, (unsigned long long)sv.dropped, (unsigned long long)sv.sent);
	put_json(t, file_errno ? strerror(file_errno) : "");	/* --write's file: why it ended early */
	fprintf(t, ",\"wanted\":\"%s\",\"header\":\"%s\",",
		o->sniff.frames == SNIFF_FRAMES_ALL ? "all" : "mgmt",
		o->sniff.header == CAP_HEADER_PPI ? "ppi" : "radiotap");
	/* What a frame's level in dBm is by: a calibration, the noise, or nothing; the figures
	 * for it; and how far the gain is under the one they hold for (null: nobody measured). */
	fprintf(t, "\"levels\":\"%s\",", o->sniff.have_cal ? "measured" : o->sniff.have_noise ? "estimated" : "none");
	if (o->sniff.have_cal)
		fprintf(t, "\"cal_db\":%.1f,", (double)o->sniff.cal_db);
	if (o->sniff.have_noise)
		fprintf(t, "\"noise_dbm\":%.1f,", (double)o->sniff.noise_dbm);
	if (o->gain_mode == GAIN_AUTO && ladder_less_db[rung] >= 0)
		fprintf(t, "\"gain_less_db\":%.1f,", (double)ladder_less_db[rung]);
	else
		fprintf(t, "\"gain_less_db\":%s,", o->gain_mode == GAIN_FIXED ? "0.0" : "null");
	fprintf(t, "\"rate_msps\":%d,\"lo_hz\":%.0f,"
		"\"gain\":\"%s\",\"lna\":%d,\"lpf\":%d,\"slices\":%llu,\"slices_lost\":%llu,\"bursts\":%llu,"
		"\"images\":%llu,\"second_tries\":%llu,\"duplicates\":%llu,\"bursts_shed\":%llu,\"bursts_dropped\":%llu,\"ppdus\":%llu,\"headers_only\":%llu,"
		"\"frames\":%llu,\"bad_fcs\":%llu,\"unwanted\":%llu,\"repeats\":%llu,\"dropped\":%llu,\"converted\":%llu,"
		"\"located\":%llu,\"stream_clock_sets\":%llu,\"queued\":%d,\"noise_dbfs\":[",
		(int)(o->sniff.fs / 1e6), o->sniff.lo_hz,
		o->gain_mode == GAIN_AGC ? "agc" : o->gain_mode == GAIN_AUTO ? "auto" : "fixed",
		o->gain_mode == GAIN_AGC ? -1 : o->gain_mode == GAIN_AUTO ? ladder[rung][0] : o->lna,
		o->gain_mode == GAIN_AGC ? -1 : o->gain_mode == GAIN_AUTO ? ladder[rung][1] : o->lpf,
		(unsigned long long)st.slices, (unsigned long long)st.slices_lost, (unsigned long long)st.bursts,
		(unsigned long long)st.images, (unsigned long long)st.second_tries, (unsigned long long)st.duplicates,
		(unsigned long long)st.bursts_shed,
		(unsigned long long)st.bursts_dropped,
		(unsigned long long)st.ppdus, (unsigned long long)st.headers_only, (unsigned long long)st.frames,
		(unsigned long long)st.bad_fcs, (unsigned long long)st.unwanted, (unsigned long long)st.repeats,
		(unsigned long long)st.dropped, (unsigned long long)st.converted, (unsigned long long)st.located,
		(unsigned long long)st.clock_sets, st.queued);
	for (int ch = 1; ch < CHANNELS_MAX; ch++)
		fprintf(t, "%s%.1f", ch > 1 ? "," : "", (double)st.floor_dbfs[ch]);
	fprintf(t, "],\"triband\":%s,\"frames_5g\":%llu,\"frames_6g\":%llu,\"mac_ring_drops\":%llu,"
		"\"mac_data_drops\":%llu,\"band1_mhz\":%u,\"band2_mhz\":%u,\"pse_free\":%u,\"gps\":",
		o->triband ? "true" : "false",
		(unsigned long long)ms.frames_5g, (unsigned long long)ms.frames_6g,
		(unsigned long long)ms.ring_drops, (unsigned long long)ms.data_drops,
		ms.band1_mhz, ms.band2_mhz, ms.pse_free);
	locator_report(t);
	fputs("}\n", t);
	file_done(t, tmp, o->status);
}

/* The receiver's state as the host's controller and the front LED read it (host/w1700k/
 * controller.py STATE_FILE, kernel/w1700k_sdr/ledd.h): loaded and tuned, and busy with us. */
static void publish(const struct options *o, int up)
{
	char text[1536], boot[64] = "";
	struct timespec t;
	FILE *f;

	if (!o->state)
		return;
	if (!up) {
		unlink(o->state);
		return;
	}
	f = fopen("/proc/sys/kernel/random/boot_id", "r");
	if (f) {
		if (fscanf(f, "%63s", boot) != 1)
			boot[0] = 0;
		fclose(f);
	}
	clock_gettime(CLOCK_BOOTTIME, &t);
	snprintf(text, sizeof(text),
		 "{\"boot_id\": \"%s\", \"loaded\": true, \"band\": 0, \"lo_lock\": {}, \"bands\": {"
		 "\"0\": {\"lo_hz\": %.0f, \"sample_rate\": %.0f, \"capture_rate\": %.0f}, "
		 "\"1\": {\"lo_hz\": 5250000000, \"sample_rate\": 320000000, \"capture_rate\": 320000000}, "
		 "\"2\": {\"lo_hz\": 6105000000, \"sample_rate\": 320000000, \"capture_rate\": 320000000}}, "
		 "\"bands_ready\": [0, 1, 2], \"packing\": null, \"link_mbps\": null, \"packing_manual\": null, "
		 "\"filter_follows_rate\": true, \"rf\": {"
		 "\"0\": {\"lo_hz\": %.0f, \"agc\": %s, \"lna\": null, \"lpf\": null, \"filter_mhz\": %d}, "
		 "\"1\": {\"lo_hz\": 5250000000, \"agc\": true, \"lna\": null, \"lpf\": null, \"filter_mhz\": 320}, "
		 "\"2\": {\"lo_hz\": 6105000000, \"agc\": true, \"lna\": null, \"lpf\": null, \"filter_mhz\": 320}}, "
		 "\"synth_locked\": [true, true, true], \"session\": \"sniffer\", "
		 "\"busy\": \"sniffing 802.11 on the unit (w1700k-sniffer stop frees the radio)\", "
		 "\"busy_since\": %.2f}",
		 boot, o->sniff.lo_hz, o->sniff.fs, o->sniff.fs, o->sniff.lo_hz,
		 o->gain_mode == GAIN_AGC ? "true" : "false", o->filter_mhz,
		 (double)t.tv_sec + (double)t.tv_nsec / 1e9);
	write_file(o->state, text);
}

static int read_eeprom(const char *path, uint8_t *image)
{
	uint8_t file[16384];
	FILE *f = fopen(path, "rb");
	size_t n = f ? fread(file, 1, sizeof(file), f) : 0;

	if (f)
		fclose(f);
	/* 16 KiB as the calibration partition holds it, the image at its start (chip 0x7990) and
	 * nothing behind its 7680 bytes; or those bytes alone (host/w1700k/radio.py eeprom_image). */
	if ((n != sizeof(file) && n != RADIO_EEPROM_BYTES) || file[0] != 0x90 || file[1] != 0x79)
		return -1;
	for (size_t i = RADIO_EEPROM_BYTES; i < n; i++)
		if (file[i] != 0x00 && file[i] != 0xff)
			return -1;
	memcpy(image, file, RADIO_EEPROM_BYTES);
	return 0;
}

/* One life of the radio: loaded, brought up, streaming until something ends it. 0: asked to
 * stop; 1: to be tried again. */
static int session(const struct options *o, struct device *d, struct sink *sink, char *error, size_t size)
{
	const struct radio_io io = { .ctl = dev_ctl, .nap = dev_nap, .ctx = d };
	struct radio_plan plan = { .lo_hz = (uint64_t)o->sniff.lo_hz,
				   .bw = o->sniff.fs == 160e6 ? 2 : o->sniff.fs == 80e6 ? 1 : 0,
				   .filter_mhz = (uint32_t)o->filter_mhz };
	struct radio_err err = { "" };
	struct sniff_cfg cfg = o->sniff;
	struct sniff *s = NULL;
	struct mac_mon *mm = NULL;
	pthread_mutex_t rf_lock = PTHREAD_MUTEX_INITIALIZER;
	uint8_t eeprom[RADIO_EEPROM_BYTES], block[256];
	uint32_t req = 0;
	int rung = 0, quiet = 0, streaming = 0, again = 1;

	plan.lna = o->gain_mode == GAIN_AGC ? -1 : o->gain_mode == GAIN_AUTO ? ladder[0][0] : o->lna;
	plan.lpf = o->gain_mode == GAIN_AUTO ? ladder[0][1] : o->lpf;
	report(o, "loading", "", NULL, NULL, sink, rung);
	dev_unmap(d);
	if (system(o->load)) {
		snprintf(error, size, "the firmware did not load (%s)", o->load);
		return 1;
	}
	if (read_eeprom(o->eeprom, eeprom)) {
		snprintf(error, size, "%s is not this unit's calibration", o->eeprom);
		return 1;
	}
	if (ioctl(d->fd, W1700K_SDR_ACQUIRE_HOST, 0) < 0 && errno != EBUSY) {
		snprintf(error, size, "host ownership: %s", strerror(errno));
		return 1;
	}
	if (radio_bring_up(&io, &plan, eeprom, &err) || dev_map(d)) {
		snprintf(error, size, "%s", err.text[0] ? err.text : "the stream ring could not be mapped");
		return 1;
	}
	/* What the ring keeps before the radio writes over it, less a fifth, and less what the
	 * workers need to get through a burst. */
	{
		double keeps = 0.8 * (double)(d->view.n_slices - d->view.slots - 64) * SLICE_SAMPLES / cfg.fs;

		if (!o->drop_given || cfg.drop_s > keeps)
			cfg.drop_s = keeps;
	}
	if (cfg.shed_s > cfg.drop_s / 2)
		cfg.shed_s = cfg.drop_s / 2;
	s = sniff_new(&cfg, &d->view, emit, sink);
	if (!s) {
		snprintf(error, size, "no memory for the receiver");
		return 1;
	}
	while (!stopping) {
		struct sniff_stats st;
		uint64_t from = ring_completed(&d->view);

		if (stream_start(d, &io, &req, &err)) {
			snprintf(error, size, "%s", err.text);
			break;
		}
		{
			/* The stream began up to a tenth of a second ago (stream_start looks ten
			 * times a second): its beginning is now, less what has come of it since. */
			const uint64_t come = ring_completed(&d->view) - from;
			const double since = (double)come * SLICE_SAMPLES / cfg.fs;

			if (sniff_start(s, from, wall_ns() - (since < 15.0 ? (uint64_t)llround(since * 1e9) : 0))) {
				/* No thread for it: none of the receiver runs (sniff_start), and a stream
				 * that nobody reads is not kept going. Tried again from the top. */
				stream_stop(d, &io, req);
				snprintf(error, size, "no thread for the receiver");
				break;
			}
		}
		streaming = 1;
		if (o->gain_mode == GAIN_AUTO && rung > 0)
			sniff_gain(s, (int64_t)from * SLICE_SAMPLES, ladder_less_db[rung]);
		locator_stream(s);
		if (o->triband) {
			struct mac_mon_cfg mcfg = {
				.enable_5g = 1, .enable_6g = 1, .dwell_ms = o->mac_dwell_ms,
				.format = cfg.format, .header = cfg.header,
				.have_noise = cfg.have_noise, .noise_dbm = cfg.noise_dbm,
			};
			mm = mac_mon_start(&mcfg, &io, &rf_lock, emit, sink, locator_current_fix, &locator);
			if (!mm)
				say("tri-band hardware MAC monitor failed to start; continuing on 2.4 GHz");
		}
		publish(o, 1);
		error[0] = 0;
		while (!stopping && !atomic_load(&d->done)) {
			struct mac_mon_stats ms;
			int peak, clips;

			sleep(1);
			peak = sniff_take_peak(s);
			clips = sniff_take_clips(s);
			if (o->gain_mode == GAIN_AUTO) {
				/* Down at once when the converter fills, up after a quiet while. */
				int to = rung;

				quiet = peak < QUIET ? quiet + 1 : 0;
				if (peak >= CLIP && clips >= CLIP_LOOKS_STEP && rung + 1 < RUNGS)
					to = rung + 1;
				else if (quiet >= QUIET_SECONDS && rung > 0)
					to = rung - 1;
				if (to != rung) {
					int grc;

					/* said before it is done: nothing received with the new gain is
					 * then taken for the old one's (sniff.h) */
					sniff_gain(s, sniff_newest(s), ladder_less_db[to]);
					pthread_mutex_lock(&rf_lock);
					grc = radio_gain(&io, ladder[to][0], ladder[to][1], &err);
					pthread_mutex_unlock(&rf_lock);
					if (!grc) {
						rung = to;
						quiet = 0;
					} else {
						sniff_gain(s, sniff_newest(s), ladder_less_db[rung]);
					}
				}
			}
			sniff_stats(s, &st);
			mac_mon_stats(mm, &ms);
			emit(sink, block, capture_stats(block, cfg.format, sniff_time_ns(s, sniff_newest(s)),
							st.frames + ms.frames_5g + ms.frames_6g,
							st.dropped + ms.ring_drops));
			report(o, "sniffing", "", s, mm, sink, rung);
		}
		mac_mon_stop(mm);
		mm = NULL;
		locator_stream(NULL);
		sniff_stop(s);
		stream_stop(d, &io, req);
		streaming = 0;
		if (stopping) {
			again = 0;
			break;
		}
		/* The stream ended by itself (the pump's seven days, an overrun): started again on the
		 * radio as it is, unless our WM no longer answers. */
		say("the stream ended (pump %d, %s); starting it again", d->rc, d->rc ? strerror(d->err) : "no error");
		if (radio_wait_running(&io, 1000, &err)) {
			snprintf(error, size, "%s", err.text);
			break;
		}
	}
	if (stopping)
		again = 0;
	if (streaming) {
		mac_mon_stop(mm);
		mm = NULL;
		locator_stream(NULL);
		sniff_stop(s);
		stream_stop(d, &io, req);
	}
	pthread_mutex_destroy(&rf_lock);
	sniff_free(s);
	publish(o, 0);
	dev_unmap(d);
	return again;
}

int main(int argc, char **argv)
{
	struct options o = {
		.device = "/dev/w1700k-sdr", .listen = "10.77.0.1", .port = 57012,
		.load = "/usr/sbin/w1700k-sniffer load", .eeprom = "/run/w1700k-sniffer/eeprom.bin",
		.pump_cpu = -1, .gps_baud = 921600, .mac_dwell_ms = 110,
		.sniff = { .fs = 160e6, .lo_hz = 2442e6, .channels = 0x3ffe, .workers = 2, .phy_records = 1,
			   .header = CAP_HEADER_PPI, .have_noise = 1, .noise_dbm = -95.0f,
			   .open_db = 5.0f, .strong_db = 9.0f, .shed_s = 0.4, .drop_s = 1e9 },
	};
	struct sigaction sa = { .sa_handler = on_signal };
	struct sink sink = { 0 };
	struct device dev = { .fd = -1, .cpu = -1 };
	uint8_t preamble[CAP_PREAMBLE_MAX];
	char error[256] = "";
	size_t lead;
	int wait = 5, rc = 0;

	if (parse(argc, argv, &o))
		return usage();
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	locator.o = &o;
	if (o.gps_only) {
		/* The receiver and nothing else: what it is doing, a line a second. */
		if (!o.gps || o.replay)
			return usage();
		if (pthread_create(&locator.thread, NULL, locator_main, &locator)) {
			say("no thread for the GPS receiver");
			return 1;
		}
		atomic_store(&locator.started, 1);
		while (!stopping) {
			sleep(1);
			locator_report(stdout);
			putchar('\n');
			fflush(stdout);
			report(&o, "receiver only", "", NULL, NULL, &sink, 0);	/* with --status: the file */
		}
		atomic_store(&locator.quit, 1);
		pthread_join(locator.thread, NULL);
		return 0;
	}
	pthread_mutex_init(&sink.lock, NULL);
	if (o.gps && o.sniff.format == CAP_PCAP && o.sniff.header == CAP_HEADER_RADIOTAP)
		say("classic pcap with radiotap has no place for where a frame was received: the times are the "
		    "receiver's, and that is all (--format pcapng, or --header ppi)");
	lead = capture_preamble(preamble, o.sniff.format, o.sniff.header);
	if (o.write_path) {
		sink.file = fopen(o.write_path, "wbe");
		sink.path = o.write_path;
		if (!sink.file) {
			say("%s: %s", o.write_path, strerror(errno));
			return 1;
		}
		if (fwrite(preamble, 1, lead, sink.file) != lead)
			file_failed(&sink, errno);
	}
	if (o.replay) {
		/* A recording: into a file, or (--serve-clients N) to N connections once they are there. */
		if (!sink.file && !o.serve_clients)
			return usage();
		if (o.serve_clients) {
			struct server_stats sv = { 0 };

			sink.server = server_new(o.listen, o.port, preamble, lead, RING_BYTES);
			if (!sink.server || server_start(sink.server)) {
				say("cannot serve on %s:%d", o.listen, o.port);
				server_stop(sink.server, 0);
				file_close(&sink);
				return 1;
			}
			for (int waited = 0; waited < 30000 && sv.connected < o.serve_clients; waited += 20) {
				usleep(20000);
				server_stats(sink.server, &sv);
			}
		}
		rc = replay(&o, &sink);
		if (sink.server)
			server_stop(sink.server, 5000);
		if (file_close(&sink))		/* said already: a capture that is not whole is not a success */
			rc = 1;
		return rc;
	}
	sink.server = server_new(o.listen, o.port, preamble, lead, RING_BYTES);
	if (!sink.server || server_start(sink.server)) {
		say("cannot serve on %s:%d", o.listen, o.port);
		server_stop(sink.server, 0);
		file_close(&sink);
		return 1;
	}
	dev.cpu = o.pump_cpu;
	if (dev_open(&dev, o.device)) {
		server_stop(sink.server, 0);
		file_close(&sink);
		return 1;
	}
	if (o.gps && !pthread_create(&locator.thread, NULL, locator_main, &locator))
		atomic_store(&locator.started, 1);
	else if (o.gps)
		say("no thread for the GPS receiver: it is not read");
	while (!stopping && session(&o, &dev, &sink, error, sizeof(error))) {
		say("%s; again in %d s", error, wait);
		report(&o, "waiting", error, NULL, NULL, &sink, 0);
		for (int i = 0; i < wait && !stopping; i++)
			sleep(1);
		wait = wait < 60 ? 2 * wait : 60;
	}
	if (atomic_load(&locator.started)) {
		atomic_store(&locator.quit, 1);
		pthread_join(locator.thread, NULL);
	}
	file_close(&sink);
	report(&o, "stopped", error, NULL, NULL, &sink, 0);
	server_stop(sink.server, 500);
	close(dev.fd);
	return 0;
}
