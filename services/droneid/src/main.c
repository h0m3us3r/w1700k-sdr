// SPDX-License-Identifier: MIT
/*
 * w1700k-droneidd [--device DEV] [--listen ADDRESS] [--port N] [--band 0|1]
 *                 [--rate MSPS] [--lo HZ] [--filter MHZ] [--gain auto|agc|LNA,LPF]
 *                 [--workers N] [--icfo-bins N] [--turbo-iters N] [--open-db DB]
 *                 [--noise-dbm DBM|none] [--cal DB] [--drop-ms MS] [--expire-ms MS]
 *                 [--pump-cpu N] [--gps PORT] [--gps-baud N] [--set-clock]
 *                 [--load COMMAND] [--eeprom FILE] [--status FILE] [--state FILE]
 * w1700k-droneidd --replay FILE [--ci16|--cf32] [--write FILE] [--write-json FILE]
 *                 [--serve-clients N] [--gps FILE] [--gain-steps S:DB[,S:DB]...]
 *                 [--rate MSPS] [--lo HZ]
 * w1700k-droneidd --gps-only --gps PORT [--gps-baud N] [--set-clock]
 *
 * Standalone DJI OcuSync DroneID (RemoteID) wideband passive tracker.
 * Captures 2.4 GHz (band 0, LO 2442 MHz) or 5.8 GHz (band 1, LO 5785 MHz) at 160 Msps,
 * detects 10 MHz / 550-750 us OFDM DroneID bursts, distinguishes controller-only narrowband
 * FHSS from active aircraft downlinks, decodes 8/9-symbol ZC600/ZC147 + LTE Turbo + 91-byte
 * DUML CRC-16 frames, and serves live JSON/SSE + embedded dashboard SPA on TCP port 57016.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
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
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "droneid.h"
#include "hw/mt7996/probe_page.h"
#include "radio.h"
#include "radio/radio_cmd.h"
#include "w1700k_sdr.h"

#define HTTP_RING_BYTES (4u << 20)
#define BAND_2G4 0
#define BAND_5G8 1
#define BAND_AUTO 2
#define BAND_DWELL_S 4
#define BAND_HOLD_S 15
#define DEFAULT_LO_BAND0 2442000000.0
#define DEFAULT_LO_BAND1 5785000000.0
#define GAIN_AUTO 0
#define GAIN_AGC 1
#define GAIN_FIXED 2
#define CLIP 7800
#define CLIP_LOOKS_STEP 200
#define CLIP_LOOKS_QUIET 20
#define QUIET_SECONDS 5
#define GPS_AGAIN_S 2
#define GPS_SILENT_NS 5000000000ull
#define GPS_FRESH_NS 250000000ull

static const int ladder[][2] = { { 4, 9 }, { 3, 9 }, { 2, 9 }, { 1, 9 }, { 0, 9 }, { 0, 5 }, { 0, 0 } };
#define RUNGS ((int)(sizeof(ladder) / sizeof(ladder[0])))
static const float ladder_less_db[] = { 0.0f, 5.6f, 11.4f, 17.5f, 24.3f, 32.3f, DID_GAIN_UNKNOWN };

enum replay_fmt {
	FMT_RAW14 = 0,
	FMT_CI16 = 1,
	FMT_CF32 = 2
};

struct options {
	const char *device, *replay, *write_path, *write_json_path, *listen, *load, *eeprom;
	const char *status, *state, *gps, *gain_steps;
	int port, band, band_mode, lo_given;
	double lo_band0, lo_band1;
	enum replay_fmt fmt;
	int gain_mode, lna, lpf, pump_cpu, filter_mhz, serve_clients, drop_given;
	int set_clock, gps_only;
	long gps_baud;
	struct did_pipe_cfg pipe;
};

struct locator {
	const struct options *o;
	pthread_t thread;
	atomic_int started;
	atomic_int quit;
	int fresh;
	uint64_t read_ns;
	struct gps_clock clock;
	pthread_mutex_t lock;
	struct did_pipe *p;
	int open, err, ended;
	struct gps_stats stats;
	int have_fix, clock_err;
	struct gps_fix fix;
	uint64_t fix_ns, heard_ns;
	uint64_t clock_sets;
};

struct sink {
	struct did_http *http;
	FILE *file;
	const char *file_path;
	int file_err;
	pthread_mutex_t lock;
	_Atomic uint64_t events;
};

struct device {
	int fd;
	void *map;
	size_t map_len;
	struct did_ring_view view;
	pthread_t pump;
	struct w1700k_sdr_stream_rx rx;
	int rc, err, cpu;
	atomic_int done;
};

struct app_ctx {
	struct options *o;
	struct sink *sink;
	struct device *dev;
	pthread_mutex_t lock;
	struct did_pipe *pipe;
	char state[32];
	char error[256];
	int rung;
	int pending_gain_change;
	int req_gain_mode, req_lna, req_lpf;
	int pending_filter;
	int req_filter_mhz;
	int pending_band_mode;
	int req_band_mode;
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
	fputs("w1700k-droneidd: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static const char *rf_state_name(enum did_rf_state s)
{
	switch (s) {
	case DID_RF_CONTROLLER_ONLY:
		return "controller_only";
	case DID_RF_LINKED:
		return "linked";
	default:
		return "ambient";
	}
}

static void file_failed_locked(struct sink *k, int err)
{
	if (!k->file)
		return;
	k->file_err = err ? err : EIO;
	say("%s: %s; output file closed", k->file_path ? k->file_path : "write", strerror(k->file_err));
	fclose(k->file);
	k->file = NULL;
}

static int file_close(struct sink *k)
{
	int err = 0;

	pthread_mutex_lock(&k->lock);
	if (k->file) {
		if (fflush(k->file) == EOF || ferror(k->file))
			err = errno ? errno : EIO;
		if (fclose(k->file) != 0 && !err)
			err = errno ? errno : EIO;
		k->file = NULL;
		if (err && !k->file_err) {
			k->file_err = err;
			say("%s: %s", k->file_path ? k->file_path : "write", strerror(err));
		}
	}
	err = k->file_err;
	pthread_mutex_unlock(&k->lock);
	return err ? -1 : 0;
}

static void emit_event(void *ctx, const char *json, size_t len)
{
	struct sink *k = ctx;

	if (!len)
		return;
	atomic_fetch_add(&k->events, 1);
	if (k->http && did_http_has_clients(k->http))
		did_http_emit(k->http, json, len);
	pthread_mutex_lock(&k->lock);
	if (k->file) {
		if (fwrite(json, 1, len, k->file) != len || fputc('\n', k->file) == EOF)
			file_failed_locked(k, errno);
	}
	pthread_mutex_unlock(&k->lock);
}

static void set_error(struct app_ctx *app, const char *fmt, ...)
{
	va_list ap;

	pthread_mutex_lock(&app->lock);
	va_start(ap, fmt);
	vsnprintf(app->error, sizeof(app->error), fmt, ap);
	va_end(ap);
	pthread_mutex_unlock(&app->lock);
}

/* ---- CLI parsing ------------------------------------------------------------------------------ */

static int usage(void)
{
	fprintf(stderr,
		"usage: w1700k-droneidd [--device DEV] [--listen ADDRESS] [--port N] [--band 0|1|auto]\n"
		"       [--rate MSPS] [--lo HZ] [--filter MHZ] [--gain auto|agc|LNA,LPF] [--workers N]\n"
		"       [--icfo-bins N] [--turbo-iters N] [--open-db DB] [--noise-dbm DBM|none] [--cal DB]\n"
		"       [--drop-ms MS] [--expire-ms MS] [--pump-cpu N] [--gps PORT] [--gps-baud N]\n"
		"       [--set-clock] [--load COMMAND] [--eeprom FILE] [--status FILE] [--state FILE]\n"
		"       w1700k-droneidd --replay FILE [--ci16|--cf32] [--write FILE] [--write-json FILE]\n"
		"       [--serve-clients N] [--gps FILE] [--gain-steps S:DB[,S:DB]...] [--rate MSPS] [--lo HZ]\n"
		"       w1700k-droneidd --gps-only --gps PORT [--gps-baud N] [--set-clock]\n");
	return 2;
}

static int parse_double(const char *opt, const char *v, double lo, double hi, double *out)
{
	char *end;
	double x;

	errno = 0;
	x = strtod(v, &end);
	if (end == v || *end != '\0' || errno == ERANGE || !isfinite(x) || x < lo || x > hi) {
		say("%s: expected a number in [%.6g, %.6g]", opt, lo, hi);
		return -1;
	}
	*out = x;
	return 0;
}

static int parse_long(const char *opt, const char *v, long lo, long hi, long *out)
{
	char *end;
	long x;

	errno = 0;
	x = strtol(v, &end, 10);
	if (end == v || *end != '\0' || errno == ERANGE || x < lo || x > hi) {
		say("%s: expected an integer in [%ld, %ld]", opt, lo, hi);
		return -1;
	}
	*out = x;
	return 0;
}

static int parse_gain_pair(const char *v, int *lna, int *lpf)
{
	int a = -1, b = -1, used = 0;

	if (sscanf(v, "%d,%d%n", &a, &b, &used) != 2 || v[used] != '\0')
		return -1;
	if (a < 0 || a > 4 || b < 0 || b > 9)
		return -1;
	*lna = a;
	*lpf = b;
	return 0;
}

static int valid_filter_mhz(long f)
{
	return f == 20 || f == 40 || f == 80 || f == 160 || f == 320;
}

static int parse(int argc, char **argv, struct options *o)
{
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
		long lv;
		double dv;

		if (!strcmp(a, "--ci16")) {
			o->fmt = FMT_CI16;
		} else if (!strcmp(a, "--cf32")) {
			o->fmt = FMT_CF32;
		} else if (!strcmp(a, "--verbose")) {
			o->pipe.verbose = 1;
		} else if (!strcmp(a, "--set-clock")) {
			o->set_clock = 1;
		} else if (!strcmp(a, "--gps-only")) {
			o->gps_only = 1;
		} else if (!v) {
			return -1;
		} else if (!strcmp(a, "--device")) {
			o->device = v, i++;
		} else if (!strcmp(a, "--replay")) {
			o->replay = v, i++;
		} else if (!strcmp(a, "--write")) {
			o->write_path = v, i++;
		} else if (!strcmp(a, "--write-json")) {
			o->write_json_path = v, i++;
		} else if (!strcmp(a, "--listen")) {
			struct in_addr addr;

			if (inet_pton(AF_INET, v, &addr) != 1) {
				say("--listen: invalid IPv4 address '%s'", v);
				return -1;
			}
			o->listen = v, i++;
		} else if (!strcmp(a, "--port")) {
			if (parse_long(a, v, 0, 65535, &lv))
				return -1;
			o->port = (int)lv, i++;
		} else if (!strcmp(a, "--band")) {
			if (!strcmp(v, "auto")) {
				o->band_mode = BAND_AUTO;
				o->band = BAND_2G4;
			} else if (parse_long(a, v, 0, 1, &lv) == 0) {
				o->band_mode = (int)lv;
				o->band = (int)lv;
			} else {
				say("--band: 0 (2.4 GHz), 1 (5.8 GHz) or auto");
				return -1;
			}
			i++;
		} else if (!strcmp(a, "--serve-clients")) {
			if (parse_long(a, v, 0, 32, &lv))
				return -1;
			o->serve_clients = (int)lv, i++;
		} else if (!strcmp(a, "--gain-steps")) {
			o->gain_steps = v, i++;
		} else if (!strcmp(a, "--gps")) {
			o->gps = v, i++;
		} else if (!strcmp(a, "--gps-baud")) {
			if (parse_long(a, v, 115200, 921600, &lv))
				return -1;
			o->gps_baud = lv, i++;
		} else if (!strcmp(a, "--rate")) {
			if (parse_double(a, v, 15.36, 160.0, &dv))
				return -1;
			o->pipe.fs = dv * 1e6, i++;
		} else if (!strcmp(a, "--lo")) {
			if (parse_double(a, v, 2.08e9, 8.0e9, &dv))
				return -1;
			o->pipe.lo_hz = dv, o->lo_given = 1, i++;
		} else if (!strcmp(a, "--filter")) {
			if (parse_long(a, v, 20, 320, &lv) || !valid_filter_mhz(lv)) {
				say("--filter: 20, 40, 80, 160 or 320 (MHz)");
				return -1;
			}
			o->filter_mhz = (int)lv, i++;
		} else if (!strcmp(a, "--gain")) {
			if (!strcmp(v, "auto"))
				o->gain_mode = GAIN_AUTO;
			else if (!strcmp(v, "agc"))
				o->gain_mode = GAIN_AGC;
			else if (parse_gain_pair(v, &o->lna, &o->lpf) == 0)
				o->gain_mode = GAIN_FIXED;
			else {
				say("--gain: auto, agc, or LNA,LPF (0..4,0..9)");
				return -1;
			}
			i++;
		} else if (!strcmp(a, "--workers")) {
			if (parse_long(a, v, 1, 8, &lv))
				return -1;
			o->pipe.workers = (int)lv, i++;
		} else if (!strcmp(a, "--icfo-bins")) {
			if (parse_long(a, v, 0, 40, &lv))
				return -1;
			o->pipe.max_icfo_bins = (int)lv, i++;
		} else if (!strcmp(a, "--turbo-iters")) {
			if (parse_long(a, v, 0, 20, &lv))
				return -1;
			o->pipe.turbo_iters = (int)lv, i++;
		} else if (!strcmp(a, "--cal")) {
			if (parse_double(a, v, -300.0, 300.0, &dv))
				return -1;
			o->pipe.have_cal = 1, o->pipe.cal_db = (float)dv, i++;
		} else if (!strcmp(a, "--noise-dbm")) {
			if (!strcmp(v, "none")) {
				o->pipe.have_noise = 0;
			} else {
				if (parse_double(a, v, -120.0, -60.0, &dv))
					return -1;
				o->pipe.have_noise = 1;
				o->pipe.noise_dbm = (float)dv;
			}
			i++;
		} else if (!strcmp(a, "--open-db")) {
			if (parse_double(a, v, 1.0, 40.0, &dv))
				return -1;
			o->pipe.open_db = (float)dv, i++;
		} else if (!strcmp(a, "--drop-ms")) {
			if (parse_double(a, v, 0.0, 1e6, &dv))
				return -1;
			o->pipe.drop_s = dv / 1e3, o->drop_given = 1, i++;
		} else if (!strcmp(a, "--expire-ms")) {
			if (parse_double(a, v, 1000.0, 3.6e6, &dv))
				return -1;
			o->pipe.expire_ms = dv, i++;
		} else if (!strcmp(a, "--pump-cpu")) {
			if (parse_long(a, v, 0, CPU_SETSIZE - 1, &lv))
				return -1;
			o->pump_cpu = (int)lv, i++;
		} else if (!strcmp(a, "--load")) {
			o->load = v, i++;
		} else if (!strcmp(a, "--eeprom")) {
			o->eeprom = v, i++;
		} else if (!strcmp(a, "--status")) {
			o->status = v, i++;
		} else if (!strcmp(a, "--state")) {
			o->state = v, i++;
		} else {
			say("unknown option: %s", a);
			return -1;
		}
	}

	o->lo_band0 = DEFAULT_LO_BAND0;
	o->lo_band1 = DEFAULT_LO_BAND1;
	if (!o->lo_given && o->band == 1)
		o->pipe.lo_hz = DEFAULT_LO_BAND1;
	if (o->lo_given) {
		if (o->band == 0)
			o->lo_band0 = o->pipe.lo_hz;
		else
			o->lo_band1 = o->pipe.lo_hz;
	}

	if (!o->replay) {
		if (o->pipe.fs != 40e6 && o->pipe.fs != 80e6 && o->pipe.fs != 160e6) {
			say("--rate: 40, 80 or 160 (Msps) in live mode");
			return -1;
		}
		if (o->band == 0 && (o->pipe.lo_hz < 2.08e9 || o->pipe.lo_hz > 2.74e9)) {
			say("--lo: 2080 to 2740 MHz on band 0");
			return -1;
		}
		if (o->band == 1 && (o->pipe.lo_hz < 4.64e9 || o->pipe.lo_hz > 8.0e9)) {
			say("--lo: 4640 to 8000 MHz on band 1");
			return -1;
		}
	} else {
		if (o->pipe.fs < DID_BASEBAND_FS - 1e3 || o->pipe.fs > 160e6) {
			say("--rate: 15.36 to 160 (Msps) in replay mode");
			return -1;
		}
	}
	if (o->gps_baud != 115200 && o->gps_baud != 230400 && o->gps_baud != 460800 && o->gps_baud != 921600) {
		say("--gps-baud: 115200, 230400, 460800 or 921600");
		return -1;
	}
	if (!o->replay && o->gain_steps) {
		say("--gain-steps is only valid with --replay");
		return -1;
	}
	if (!o->replay && o->pipe.have_cal && o->gain_mode == GAIN_AGC) {
		say("--cal cannot be combined with --gain agc on a live radio");
		return -1;
	}
	if (!o->filter_mhz)
		o->filter_mhz = (int)(o->pipe.fs / 1e6);
	return 0;
}

/* ---- GPS locator thread ----------------------------------------------------------------------- */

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
		const uint64_t now = fix->utc_ns + (mono_ns() - l->read_ns);
		const int64_t off = (int64_t)(now - wall_ns());

		if (gps_clock_off(&l->clock, off)) {
			const struct timespec t = { .tv_sec = (time_t)(now / 1000000000ull),
						    .tv_nsec = (long)(now % 1000000000ull) };
			const int err = clock_settime(CLOCK_REALTIME, &t) ? errno : 0;

			pthread_mutex_lock(&l->lock);
			l->clock_err = err;
			l->clock_sets += !err;
			pthread_mutex_unlock(&l->lock);
		}
	}
	pthread_mutex_lock(&l->lock);
	if (l->p)
		set = did_pipe_fix(l->p, did_pipe_newest(l->p), fix);
	pthread_mutex_unlock(&l->lock);
	if (set)
		say("the stream's clock was set by the GPS receiver");
}

static void *locator_main(void *arg)
{
	struct locator *l = arg;
	struct gps *g = gps_new(on_fix, l);
	sigset_t set;
	char buf[4096];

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
				break;
			l->read_ns = mono_ns();
			l->fresh = empty && l->read_ns - empty <= GPS_FRESH_NS;
			empty = n < (ssize_t)sizeof(buf) ? l->read_ns : 0;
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
		}
		for (int i = 0; i < GPS_AGAIN_S * 10 && !atomic_load(&l->quit); i++)
			usleep(100000);
	}
	gps_free(g);
	return NULL;
}

static void locator_stream(struct did_pipe *p)
{
	pthread_mutex_lock(&locator.lock);
	locator.p = p;
	pthread_mutex_unlock(&locator.lock);
}

static int locator_report(char *text, size_t size)
{
	struct locator *l = &locator;
	const char *state;
	char error[96] = "";
	struct did_sb sb;

	did_sb_init(&sb, text, size);
	pthread_mutex_lock(&l->lock);
	const uint64_t now = mono_ns();
	uint64_t heard_age = (l->heard_ns && now >= l->heard_ns) ? (now - l->heard_ns) : 0ull;
	uint64_t fix_age = (l->have_fix && now >= l->fix_ns) ? (now - l->fix_ns) : 0ull;

	if (!atomic_load(&l->started)) {
		state = "off";
	} else if (!l->open) {
		state = l->err == EBUSY ? "busy" : "absent";
		snprintf(error, sizeof(error), "%s", l->err ? strerror(l->err) : (l->ended ? "port closed" : ""));
	} else if (!l->heard_ns || heard_age > GPS_SILENT_NS) {
		state = "silent";
	} else if (l->have_fix && fix_age <= (uint64_t)(DID_FIX_KEEPS_S * 1e9)) {
		state = "fix";
	} else {
		state = "searching";
	}
	did_sb_printf(&sb, "{\"receiver\":\"%s\",\"why\":", state);
	did_sb_put_json_str(&sb, error);
	did_sb_printf(&sb,
		      ",\"dimensions\":%d,\"satellites\":%d,"
		      "\"fix_age_s\":%.1f,\"sentences\":%llu,\"fixes\":%llu}",
		      !strcmp(state, "fix") ? l->fix.dims : 0,
		      !strcmp(state, "fix") ? l->fix.satellites : 0,
		      l->have_fix ? (double)fix_age / 1e9 : -1.0,
		      (unsigned long long)l->stats.sentences, (unsigned long long)l->stats.fixes);
	pthread_mutex_unlock(&l->lock);
	return (int)sb.len;
}

/* ---- status / drones JSON & HTTP /api/control ------------------------------------------------- */

static int build_drones_json(struct app_ctx *app, char *buf, size_t cap)
{
	char *arr = malloc(65536);
	struct did_pipe_stats st = { 0 };
	struct did_sb sb;

	if (!arr)
		return 0;
	strcpy(arr, "[]");
	pthread_mutex_lock(&app->lock);
	if (app->pipe) {
		did_pipe_stats(app->pipe, &st);
		did_pipe_drones_json(app->pipe, arr, 65536);
	}
	pthread_mutex_unlock(&app->lock);

	did_sb_init(&sb, buf, cap);
	did_sb_printf(&sb, "{\"active\":%d,\"rf_state\":\"%s\",\"drones\":%s}\n",
		      st.drones_active, rf_state_name(st.rf_state), arr);
	free(arr);
	return (int)sb.len;
}

static int build_status_json(struct app_ctx *app, char *buf, size_t cap)
{
	struct did_pipe_stats st = { 0 };
	struct did_http_stats hs = { 0 };
	char *drones = malloc(65536);
	char gps_buf[384] = "{}";
	int rung, gain_mode, lna, lpf, filter_mhz, band, band_mode, file_err = 0;
	double lo_hz = 0.0;
	char state[32], error[256], listen_buf[64];
	struct did_sb sb;

	if (!drones)
		return 0;
	strcpy(drones, "[]");
	pthread_mutex_lock(&app->lock);
	struct did_pipe *p = app->pipe;
	rung = app->rung;
	gain_mode = app->o->gain_mode;
	lna = app->o->lna;
	lpf = app->o->lpf;
	filter_mhz = app->o->filter_mhz;
	band = app->o->band;
	band_mode = app->o->band_mode;
	lo_hz = app->o->pipe.lo_hz;
	snprintf(state, sizeof(state), "%s", app->state);
	snprintf(error, sizeof(error), "%s", app->error);
	if (p) {
		did_pipe_stats(p, &st);
		did_pipe_drones_json(p, drones, 65536);
	}
	pthread_mutex_unlock(&app->lock);

	pthread_mutex_lock(&app->sink->lock);
	file_err = app->sink->file_err;
	pthread_mutex_unlock(&app->sink->lock);

	if (app->sink->http)
		did_http_stats(app->sink->http, &hs);
	locator_report(gps_buf, sizeof(gps_buf));

	int eff_lna = gain_mode == GAIN_AGC ? -1 : gain_mode == GAIN_AUTO ? ladder[rung][0] : lna;
	int eff_lpf = gain_mode == GAIN_AGC ? -1 : gain_mode == GAIN_AUTO ? ladder[rung][1] : lpf;

	snprintf(listen_buf, sizeof(listen_buf), "%s:%d", app->o->listen,
		 app->sink->http ? did_http_port(app->sink->http) : app->o->port);

	did_sb_init(&sb, buf, cap);
	did_sb_puts(&sb, "{\"state\":");
	did_sb_put_json_str(&sb, state);
	did_sb_puts(&sb, ",\"error\":");
	did_sb_put_json_str(&sb, error);
	if (file_err) {
		did_sb_puts(&sb, ",\"write_error\":");
		did_sb_put_json_str(&sb, strerror(file_err));
	}
	did_sb_puts(&sb, ",\"listen\":");
	did_sb_put_json_str(&sb, listen_buf);
	did_sb_printf(&sb,
		      ",\"listening\":%s,\"sse_clients\":%d,\"http_requests\":%llu,\"bytes_sent\":%llu,"
		      "\"band\":%d,\"band_mode\":\"%s\",\"rate_msps\":%.2f,\"lo_hz\":%.0f,\"filter_mhz\":%d,"
		      "\"gain\":\"%s\",\"lna\":%d,\"lpf\":%d,\"noise_dbm\":%.1f,"
		      "\"rf_state\":\"%s\",\"nb_c2_bursts\":%llu,\"wb_ofdm_bursts\":%llu,"
		      "\"slices\":%llu,\"slices_lost\":%llu,\"bursts\":%llu,\"bursts_dropped\":%llu,"
		      "\"bursts_lapped\":%llu,\"images\":%llu,\"bw_rejected\":%llu,\"zc_missed\":%llu,\"crc_failed\":%llu,"
		      "\"packets\":%llu,\"fast_decodes\":%llu,\"turbo_decodes\":%llu,\"duplicates\":%llu,"
		      "\"drones_active\":%d,\"events\":%llu,\"converted\":%llu,\"queued\":%d,"
		      "\"gps\":%s,\"drones\":%s}\n",
		      hs.listening ? "true" : "false", hs.sse_clients,
		      (unsigned long long)hs.requests, (unsigned long long)hs.bytes_sent,
		      band, band_mode == BAND_AUTO ? "auto" : band_mode == BAND_5G8 ? "1" : "0",
		      app->o->pipe.fs / 1e6, lo_hz, filter_mhz,
		      gain_mode == GAIN_AGC ? "agc" : gain_mode == GAIN_AUTO ? "auto" : "fixed",
		      eff_lna, eff_lpf, (double)app->o->pipe.noise_dbm,
		      rf_state_name(st.rf_state), (unsigned long long)st.nb_c2_bursts,
		      (unsigned long long)st.wb_ofdm_bursts,
		      (unsigned long long)st.slices, (unsigned long long)st.slices_lost,
		      (unsigned long long)st.bursts, (unsigned long long)st.bursts_dropped,
		      (unsigned long long)st.bursts_lapped,
		      (unsigned long long)st.images, (unsigned long long)st.bw_rejected,
		      (unsigned long long)st.zc_missed, (unsigned long long)st.crc_failed,
		      (unsigned long long)st.packets,
		      (unsigned long long)st.fast_decodes, (unsigned long long)st.turbo_decodes,
		      (unsigned long long)st.duplicates, st.drones_active,
		      (unsigned long long)atomic_load(&app->sink->events),
		      (unsigned long long)st.converted, st.queued, gps_buf, drones);
	free(drones);
	return (int)sb.len;
}

static int on_http_status(void *ctx, char *buf, size_t cap)
{
	return build_status_json((struct app_ctx *)ctx, buf, cap);
}

static int on_http_drones(void *ctx, char *buf, size_t cap)
{
	return build_drones_json((struct app_ctx *)ctx, buf, cap);
}

static const char *json_find_val(const char *body, const char *key)
{
	char pat[64];
	int plen = snprintf(pat, sizeof(pat), "\"%s\"", key);

	if (plen <= 0 || (size_t)plen >= sizeof(pat))
		return NULL;
	for (const char *p = body; (p = strstr(p, pat)) != NULL; p += plen) {
		if (p > body) {
			const char *prev = p - 1;

			while (prev > body && isspace((unsigned char)*prev))
				prev--;
			if (*prev != '{' && *prev != ',')
				continue;
		}
		const char *after = p + plen;

		while (*after && isspace((unsigned char)*after))
			after++;
		if (*after != ':')
			continue;
		after++;
		while (*after && isspace((unsigned char)*after))
			after++;
		return after;
	}
	return NULL;
}

static int json_get_str(const char *body, const char *key, char *out, size_t cap)
{
	const char *p = json_find_val(body, key);

	if (!p || *p != '"')
		return 0;
	p++;
	size_t i = 0;

	while (*p && *p != '"' && i + 1 < cap)
		out[i++] = *p++;
	out[i] = '\0';
	return *p == '"';
}

static int json_get_bool(const char *body, const char *key, int *out)
{
	const char *p = json_find_val(body, key);

	if (!p)
		return 0;
	if (!strncmp(p, "true", 4) && !isalnum((unsigned char)p[4])) {
		*out = 1;
		return 1;
	}
	if (!strncmp(p, "false", 5) && !isalnum((unsigned char)p[5])) {
		*out = 0;
		return 1;
	}
	return 0;
}

static int json_get_int(const char *body, const char *key, long *out)
{
	const char *p = json_find_val(body, key);

	if (!p)
		return 0;
	char *end;
	long v = strtol(p, &end, 10);

	if (end == p)
		return 0;
	*out = v;
	return 1;
}

static int on_http_control(void *ctx, const char *method, const char *body, char *resp, size_t resp_cap)
{
	struct app_ctx *app = ctx;
	char val[64];
	int bv = 0;
	long num = 0;

	if (!strcmp(method, "GET")) {
		pthread_mutex_lock(&app->lock);
		int gm = app->o->gain_mode;
		int f = app->o->filter_mhz;
		int ti = app->o->pipe.turbo_iters;
		int bm = app->o->band_mode;
		pthread_mutex_unlock(&app->lock);
		snprintf(resp, resp_cap,
			 "{\"ok\":true,\"band_mode\":\"%s\",\"gain\":\"%s\",\"filter_mhz\":%d,\"turbo_iters\":%d}\n",
			 bm == BAND_AUTO ? "auto" : bm == BAND_5G8 ? "1" : "0",
			 gm == GAIN_AGC ? "agc" : gm == GAIN_AUTO ? "auto" : "fixed", f, ti);
		return 200;
	}

	pthread_mutex_lock(&app->lock);
	if (json_get_str(body, "band", val, sizeof(val))) {
		if (!strcmp(val, "auto")) {
			app->o->band_mode = BAND_AUTO;
			app->req_band_mode = BAND_AUTO;
			app->pending_band_mode = 1;
		} else if (!strcmp(val, "0")) {
			app->o->band_mode = BAND_2G4;
			app->req_band_mode = BAND_2G4;
			app->pending_band_mode = 1;
		} else if (!strcmp(val, "1")) {
			app->o->band_mode = BAND_5G8;
			app->req_band_mode = BAND_5G8;
			app->pending_band_mode = 1;
		} else {
			pthread_mutex_unlock(&app->lock);
			snprintf(resp, resp_cap, "{\"ok\":false,\"error\":\"band must be 0, 1, or auto\"}\n");
			return 400;
		}
	} else if (json_get_int(body, "band", &num)) {
		if (num == 0 || num == 1) {
			app->o->band_mode = (int)num;
			app->req_band_mode = (int)num;
			app->pending_band_mode = 1;
		} else {
			pthread_mutex_unlock(&app->lock);
			snprintf(resp, resp_cap, "{\"ok\":false,\"error\":\"band must be 0, 1, or auto\"}\n");
			return 400;
		}
	}
	if (json_get_str(body, "gain", val, sizeof(val))) {
		int lna = 0, lpf = 0;

		if (!strcmp(val, "auto")) {
			app->o->gain_mode = GAIN_AUTO;
			app->req_gain_mode = GAIN_AUTO;
			app->pending_gain_change = 1;
		} else if (!strcmp(val, "agc")) {
			app->o->gain_mode = GAIN_AGC;
			app->req_gain_mode = GAIN_AGC;
			app->pending_gain_change = 1;
		} else if (parse_gain_pair(val, &lna, &lpf) == 0) {
			app->o->gain_mode = GAIN_FIXED;
			app->o->lna = lna;
			app->o->lpf = lpf;
			app->req_gain_mode = GAIN_FIXED;
			app->req_lna = lna;
			app->req_lpf = lpf;
			app->pending_gain_change = 1;
		} else {
			pthread_mutex_unlock(&app->lock);
			snprintf(resp, resp_cap, "{\"ok\":false,\"error\":\"gain must be auto, agc, or LNA,LPF\"}\n");
			return 400;
		}
	}
	if (json_get_int(body, "filter_mhz", &num)) {
		if (valid_filter_mhz(num)) {
			app->o->filter_mhz = (int)num;
			app->req_filter_mhz = (int)num;
			app->pending_filter = 1;
		} else {
			pthread_mutex_unlock(&app->lock);
			snprintf(resp, resp_cap, "{\"ok\":false,\"error\":\"filter_mhz must be 20, 40, 80, 160 or 320\"}\n");
			return 400;
		}
	}
	if (json_get_int(body, "turbo_iters", &num)) {
		if (num >= 0 && num <= 20) {
			app->o->pipe.turbo_iters = (int)num;
			if (app->pipe)
				did_pipe_set_turbo_iters(app->pipe, (int)num);
		} else {
			pthread_mutex_unlock(&app->lock);
			snprintf(resp, resp_cap, "{\"ok\":false,\"error\":\"turbo_iters must be 0..20\"}\n");
			return 400;
		}
	}
	if (json_get_bool(body, "clear_drones", &bv) && bv) {
		if (app->pipe)
			did_pipe_clear_drones(app->pipe);
	}
	int gm = app->o->gain_mode;
	int f = app->o->filter_mhz;
	int ti = app->o->pipe.turbo_iters;
	int bm = app->o->band_mode;
	pthread_mutex_unlock(&app->lock);

	snprintf(resp, resp_cap,
		 "{\"ok\":true,\"band_mode\":\"%s\",\"gain\":\"%s\",\"filter_mhz\":%d,\"turbo_iters\":%d}\n",
		 bm == BAND_AUTO ? "auto" : bm == BAND_5G8 ? "1" : "0",
		 gm == GAIN_AGC ? "agc" : gm == GAIN_AUTO ? "auto" : "fixed", f, ti);
	return 200;
}

/* ---- replay mode (raw14, --ci16, --cf32) ------------------------------------------------------ */

static int gain_steps(const char *text, double fs, int64_t *at, float *less_db)
{
	double before = -1;
	int n = 0;

	while (*text) {
		char *end;
		const double s = strtod(text, &end);

		if (end == text || *end != ':' || !(s >= 0 && s > before && s < 1e6) || n == DID_GAINS)
			return -1;
		text = end + 1;
		if (!strncmp(text, "unknown", 7)) {
			less_db[n] = DID_GAIN_UNKNOWN;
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
		return;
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

static int read_fixes(const char *path, struct fixes *out)
{
	struct gps *g = gps_new(keep_fix, out);
	FILE *f = fopen(path, "rb");
	char buf[4096];
	size_t n;

	if (!g || !f) {
		if (f)
			fclose(f);
		gps_free(g);
		return -1;
	}
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		gps_feed(g, buf, n);
	gps_feed(g, "\n", 1);
	fclose(f);
	gps_free(g);
	return out->n ? 0 : -1;
}

static uint32_t pack14(int vi, int vq)
{
	if (vi > 8191) vi = 8191;
	else if (vi < -8192) vi = -8192;
	if (vq > 8191) vq = 8191;
	else if (vq < -8192) vq = -8192;
	return (((uint32_t)vi & 0x3fffu) << 16) | ((uint32_t)vq & 0x3fffu);
}

static int write_text_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (!f) {
		say("%s: %s", path, strerror(errno));
		return -1;
	}
	int err = 0;

	if (fputs(text, f) == EOF || fflush(f) == EOF || ferror(f))
		err = errno ? errno : EIO;
	if (fclose(f) != 0 && !err)
		err = errno ? errno : EIO;
	if (err) {
		say("%s: %s", path, strerror(err));
		return -1;
	}
	return 0;
}

static int replay(struct app_ctx *app)
{
	const struct options *o = app->o;
	const uint32_t slots = 1536;
	struct did_pipe_cfg cfg = o->pipe;
	struct did_pipe_stats st;
	struct did_ring_view view = { 0 };
	struct stat sb;
	struct did_pipe *p = NULL;
	struct fixes fixes = { 0 };
	int64_t step_at[DID_GAINS];
	float step_less_db[DID_GAINS];
	int n_steps = 0, rc = 1;
	uint64_t n, completed, epoch = 0;
	struct timespec began, ended, cpu_began, cpu_ended;
	uint32_t *ctrl = NULL;
	uint32_t *cf32_packed = NULL;
	void *mapped = MAP_FAILED;
	size_t map_len = 0;
	size_t bytes_per_sample = (o->fmt == FMT_CF32) ? 8u : 4u;
	int fd = open(o->replay, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || fstat(fd, &sb)) {
		say("%s: %s", o->replay, strerror(errno));
		if (fd >= 0)
			close(fd);
		return 1;
	}
	n = (uint64_t)sb.st_size / ((uint64_t)DID_SLICE_SAMPLES * bytes_per_sample);
	if (!n) {
		say("%s: not a recording of whole slices", o->replay);
		close(fd);
		return 1;
	}
	map_len = (size_t)(n * (uint64_t)DID_SLICE_SAMPLES * bytes_per_sample);
	mapped = mmap(NULL, map_len, PROT_READ | (o->fmt == FMT_CI16 ? PROT_WRITE : 0), MAP_PRIVATE, fd, 0);
	close(fd);
	ctrl = malloc((size_t)(n + slots + 65) * sizeof(*ctrl));
	if (mapped == MAP_FAILED || !ctrl) {
		say("%s: cannot map recording or allocate ring control", o->replay);
		goto out;
	}

	const uint8_t *slices_ptr = (const uint8_t *)mapped;

	if (o->fmt == FMT_CI16) {
		uint32_t *words = mapped;

		for (uint64_t i = 0; i < n * DID_SLICE_SAMPLES; i++) {
			int vi = (int16_t)(words[i] & 0xffffu);
			int vq = (int16_t)(words[i] >> 16);

			words[i] = pack14(vi, vq);
		}
	} else if (o->fmt == FMT_CF32) {
		cf32_packed = malloc((size_t)n * DID_SLICE_BYTES);
		if (!cf32_packed) {
			say("%s: out of memory converting cf32", o->replay);
			goto out;
		}
		const float *fl = (const float *)mapped;
		uint64_t ns = n * DID_SLICE_SAMPLES;

		for (uint64_t i = 0; i < ns; i++) {
			int vi = (int)lroundf(fl[2 * i] * 8191.0f);
			int vq = (int)lroundf(fl[2 * i + 1] * 8191.0f);

			cf32_packed[i] = pack14(vi, vq);
		}
		slices_ptr = (const uint8_t *)cf32_packed;
	}

	for (uint64_t i = 0; i < n + slots + 65; i++)
		ctrl[i] = (uint32_t)DID_SLICE_BYTES << 16;
	completed = n;
	view.completed = &completed;
	view.ctrl = ctrl;
	view.slices = slices_ptr;
	view.n_slices = (uint32_t)(n + slots + 65);
	view.slots = slots;
	view.final = 1;
	if (!o->drop_given)
		cfg.drop_s = 1e9;

	clock_gettime(CLOCK_MONOTONIC, &began);
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_began);
	if (o->gps && read_fixes(o->gps, &fixes)) {
		say("%s: could not read GPS fixes", o->gps);
		goto out;
	}
	if (o->gain_steps && (n_steps = gain_steps(o->gain_steps, cfg.fs, step_at, step_less_db)) < 0) {
		say("--gain-steps: invalid format");
		goto out;
	}
	p = did_pipe_new(&cfg, &view, emit_event, app->sink);
	if (!p) {
		say("cannot create pipeline");
		goto out;
	}
	pthread_mutex_lock(&app->lock);
	app->pipe = p;
	snprintf(app->state, sizeof(app->state), "replaying");
	pthread_mutex_unlock(&app->lock);

	if (fixes.n)
		epoch = fixes.v[0].utc_ns;
	for (size_t i = 0; i < fixes.n; i++)
		did_pipe_fix(p, (int64_t)llround(((double)fixes.v[i].utc_ns - (double)epoch) / 1e9 * cfg.fs), &fixes.v[i]);
	free(fixes.v);
	fixes.v = NULL;
	for (int i = 0; i < n_steps; i++)
		did_pipe_gain(p, step_at[i], step_less_db[i]);

	if (did_pipe_start(p, 0, epoch)) {
		say("cannot start pipeline");
		goto out;
	}
	did_pipe_drain(p, n);
	did_pipe_stats(p, &st);
	clock_gettime(CLOCK_MONOTONIC, &ended);
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu_ended);

	if (o->write_json_path) {
		char *jbuf = malloc(131072);

		if (!jbuf || build_drones_json(app, jbuf, 131072) <= 0 || write_text_file(o->write_json_path, jbuf)) {
			free(jbuf);
			goto out;
		}
		free(jbuf);
	}

	printf("{\"slices\":%llu,\"bursts\":%llu,\"bursts_dropped\":%llu,\"bursts_lapped\":%llu,\"images\":%llu,"
	       "\"bw_rejected\":%llu,\"zc_missed\":%llu,\"crc_failed\":%llu,\"packets\":%llu,"
	       "\"fast_decodes\":%llu,\"turbo_decodes\":%llu,\"duplicates\":%llu,"
	       "\"drones_active\":%d,\"rf_state\":\"%s\",\"nb_c2_bursts\":%llu,\"wb_ofdm_bursts\":%llu,"
	       "\"events\":%llu,\"converted\":%llu,\"located\":%llu,"
	       "\"seconds\":%.6f,\"elapsed_s\":%.6f,\"cpu_s\":%.6f}\n",
	       (unsigned long long)st.slices, (unsigned long long)st.bursts,
	       (unsigned long long)st.bursts_dropped, (unsigned long long)st.bursts_lapped,
	       (unsigned long long)st.images,
	       (unsigned long long)st.bw_rejected, (unsigned long long)st.zc_missed,
	       (unsigned long long)st.crc_failed,
	       (unsigned long long)st.packets, (unsigned long long)st.fast_decodes,
	       (unsigned long long)st.turbo_decodes, (unsigned long long)st.duplicates,
	       st.drones_active, rf_state_name(st.rf_state),
	       (unsigned long long)st.nb_c2_bursts, (unsigned long long)st.wb_ofdm_bursts,
	       (unsigned long long)atomic_load(&app->sink->events),
	       (unsigned long long)st.converted, (unsigned long long)st.located,
	       (double)n * DID_SLICE_SAMPLES / cfg.fs,
	       (double)(ended.tv_sec - began.tv_sec) + (double)(ended.tv_nsec - began.tv_nsec) / 1e9,
	       (double)(cpu_ended.tv_sec - cpu_began.tv_sec) + (double)(cpu_ended.tv_nsec - cpu_began.tv_nsec) / 1e9);

	rc = 0;
out:
	pthread_mutex_lock(&app->lock);
	app->pipe = NULL;
	snprintf(app->state, sizeof(app->state), "done");
	pthread_mutex_unlock(&app->lock);
	did_pipe_free(p);
	free(fixes.v);
	free(ctrl);
	free(cf32_packed);
	if (mapped != MAP_FAILED)
		munmap(mapped, map_len);
	return rc;
}

/* ---- live unit radio session (reuses sniffer/src/radio.c) ------------------------------------- */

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
		say("%s: driver ABI %u, this program's %u", path, info.abi_version, W1700K_SDR_ABI_VERSION);
		close(d->fd);
		d->fd = -1;
		return -1;
	}
	return 0;
}

static int dev_map(struct device *d)
{
	struct w1700k_sdr_stream_rx g = { 0 };
	const struct w1700k_sdr_stream_ring *ring;

	if (d->map) {
		munmap(d->map, d->map_len);
		d->map = NULL;
	}
	if (ioctl(d->fd, W1700K_SDR_STREAM_RX, &g) < 0 || g.slice_bytes != DID_SLICE_BYTES) {
		say("stream ring geometry: %s", strerror(errno));
		return -1;
	}
	d->map_len = (size_t)g.header_bytes + (size_t)g.slices * g.slice_bytes;
	d->map = mmap(NULL, d->map_len, PROT_READ, MAP_SHARED, d->fd, 0);
	if (d->map == MAP_FAILED) {
		d->map = NULL;
		say("mapping stream ring: %s", strerror(errno));
		return -1;
	}
	ring = d->map;
	d->view = (struct did_ring_view){
		.completed = (const uint64_t *)&ring->completed,
		.ctrl = ring->ctrl,
		.slices = (const uint8_t *)d->map + g.header_bytes,
		.n_slices = g.slices,
		.slots = g.slots,
	};
	return 0;
}

static void dev_unmap(struct device *d)
{
	if (d->map)
		munmap(d->map, d->map_len);
	d->map = NULL;
}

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

static void stream_stop(struct device *d, const struct radio_io *io, uint32_t req)
{
	struct radio_err err;
	uint32_t res;

	while (!atomic_load(&d->done)) {
		pthread_kill(d->pump, SIGUSR1);
		usleep(10000);
	}
	pthread_join(d->pump, NULL);
	for (int waited = 0; waited < 6000 && radio_acked(io, req, &res, &err) == 0; waited += 100)
		usleep(100000);
}

static int stream_start(struct device *d, const struct radio_io *io, uint32_t *req, struct radio_err *err)
{
	const uint32_t args[4] = { RADIO_PACKING_RAW };
	uint32_t res = 0, word = 0;

	if (radio_post(io, RADIO_OP_STREAM, args, req, err))
		return -1;
	usleep(50000);
	int ack = radio_acked(io, *req, &res, err);

	if (ack != 0) {
		if (ack > 0)
			snprintf(err->text, sizeof(err->text), "WM refused stream (result %#x)", res);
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
		snprintf(err->text, sizeof(err->text), "no thread for pump");
		return -1;
	}
	for (int waited = 0; waited < 10000 && !stopping; waited += 100) {
		usleep(100000);
		if (atomic_load(&d->done))
			break;
		if (!io->ctl(io->ctx, NULL, NULL, 0, MT7996_PROBE_WM_GO, &word, 1) && !word)
			return 0;
	}
	stream_stop(d, io, *req);
	snprintf(err->text, sizeof(err->text), stopping ? "stopped while starting stream" : "producer did not take go word");
	return -1;
}

static int set_band_gain(const struct radio_io *io, uint32_t band, int lna, int lpf, struct radio_err *err)
{
	int rc = lna < 0 ? radio_rf(io, MT7996_PROBE_CTL_RF_GAIN, band, MT7996_PROBE_CTL_RF_GAIN_AGC, 0, NULL, err)
			 : radio_rf(io, MT7996_PROBE_CTL_RF_GAIN, band, (uint32_t)lna, (uint32_t)lpf, NULL, err);

	return rc < 0 ? -1 : 0;
}

static void write_file(const char *path, const char *text)
{
	char tmp[PATH_MAX];
	FILE *f;
	int n;

	if (!path)
		return;
	n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	if (n < 0 || (size_t)n >= sizeof(tmp))
		return;
	f = fopen(tmp, "w");
	if (!f)
		return;
	int werr = (fputs(text, f) == EOF) || ferror(f);
	int cerr = fclose(f);

	if (werr || cerr != 0) {
		unlink(tmp);
		return;
	}
	rename(tmp, path);
}

static void write_status(struct app_ctx *app)
{
	if (!app->o->status)
		return;
	char *buf = malloc(131072);

	if (!buf)
		return;
	build_status_json(app, buf, 131072);
	write_file(app->o->status, buf);
	free(buf);
}

static void publish_state(const struct options *o, int up)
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
	double b0_lo = o->lo_band0 > 0.0 ? o->lo_band0 : DEFAULT_LO_BAND0;
	double b1_lo = o->lo_band1 > 0.0 ? o->lo_band1 : DEFAULT_LO_BAND1;

	snprintf(text, sizeof(text),
		 "{\"boot_id\": \"%s\", \"loaded\": true, \"band\": %d, \"lo_lock\": {}, \"bands\": {"
		 "\"0\": {\"lo_hz\": %.0f, \"sample_rate\": %.0f, \"capture_rate\": %.0f}, "
		 "\"1\": {\"lo_hz\": %.0f, \"sample_rate\": %.0f, \"capture_rate\": %.0f}, "
		 "\"2\": {\"lo_hz\": 6105000000, \"sample_rate\": 320000000, \"capture_rate\": 320000000}}, "
		 "\"bands_ready\": [0, 1, 2], \"packing\": null, \"link_mbps\": null, \"packing_manual\": null, "
		 "\"filter_follows_rate\": true, \"rf\": {"
		 "\"0\": {\"lo_hz\": %.0f, \"agc\": %s, \"lna\": null, \"lpf\": null, \"filter_mhz\": %d}, "
		 "\"1\": {\"lo_hz\": %.0f, \"agc\": %s, \"lna\": null, \"lpf\": null, \"filter_mhz\": %d}, "
		 "\"2\": {\"lo_hz\": 6105000000, \"agc\": true, \"lna\": null, \"lpf\": null, \"filter_mhz\": 320}}, "
		 "\"synth_locked\": [true, true, true], \"session\": \"droneid\", "
		 "\"busy\": \"tracking DJI DroneID on the unit (w1700k-droneid stop frees the radio)\", "
		 "\"busy_since\": %.2f}",
		 boot, o->band, b0_lo, o->pipe.fs, o->pipe.fs, b1_lo, o->pipe.fs, o->pipe.fs,
		 b0_lo, o->gain_mode == GAIN_AGC ? "true" : "false", o->filter_mhz,
		 b1_lo, o->gain_mode == GAIN_AGC ? "true" : "false", o->filter_mhz,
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
	if ((n != sizeof(file) && n != RADIO_EEPROM_BYTES) || file[0] != 0x90 || file[1] != 0x79)
		return -1;
	for (size_t i = RADIO_EEPROM_BYTES; i < n; i++)
		if (file[i] != 0x00 && file[i] != 0xff)
			return -1;
	memcpy(image, file, RADIO_EEPROM_BYTES);
	return 0;
}

static float fixed_gain_less_db(int lna, int lpf)
{
	for (int i = 0; i < RUNGS; i++)
		if (ladder[i][0] == lna && ladder[i][1] == lpf)
			return ladder_less_db[i];
	return DID_GAIN_UNKNOWN;
}

static int session(struct app_ctx *app)
{
	struct options *o = app->o;
	struct device *d = app->dev;
	const struct radio_io io = { .ctl = dev_ctl, .nap = dev_nap, .ctx = d };
	struct radio_err err = { "" };
	struct did_pipe *p = NULL;
	uint8_t eeprom[RADIO_EEPROM_BYTES];
	uint32_t req = 0;
	int rung = 0, quiet = 0, streaming = 0, again = 1;
	int band1_ready = 0;

	pthread_mutex_lock(&app->lock);
	uint32_t bw = o->pipe.fs == 160e6 ? 2 : o->pipe.fs == 80e6 ? 1 : 0;
	int active_band = o->band_mode == BAND_5G8 ? BAND_5G8 : BAND_2G4;
	double lo0 = o->lo_band0 > 0.0 ? o->lo_band0 : DEFAULT_LO_BAND0;
	double lo1 = o->lo_band1 > 0.0 ? o->lo_band1 : DEFAULT_LO_BAND1;
	o->band = active_band;
	o->pipe.lo_hz = active_band == BAND_5G8 ? lo1 : lo0;
	struct radio_plan plan = {
		.lo_hz = (uint64_t)lo0,
		.bw = bw,
		.filter_mhz = (uint32_t)o->filter_mhz,
		.lna = o->gain_mode == GAIN_AGC ? -1 : o->gain_mode == GAIN_AUTO ? ladder[0][0] : o->lna,
		.lpf = o->gain_mode == GAIN_AUTO ? ladder[0][1] : o->lpf,
	};
	int init_gm = o->gain_mode, init_lna = o->lna, init_lpf = o->lpf;
	int cur_filter_mhz = o->filter_mhz;
	int init_band_mode = o->band_mode;
	struct did_pipe_cfg cfg = o->pipe;

	snprintf(app->state, sizeof(app->state), "loading");
	app->error[0] = '\0';
	app->rung = rung;
	pthread_mutex_unlock(&app->lock);
	write_status(app);

	dev_unmap(d);
	if (system(o->load)) {
		set_error(app, "firmware load failed (%s)", o->load);
		return 1;
	}
	if (read_eeprom(o->eeprom, eeprom)) {
		set_error(app, "%s is not a valid calibration EEPROM", o->eeprom);
		return 1;
	}
	if (ioctl(d->fd, W1700K_SDR_ACQUIRE_HOST, 0) < 0 && errno != EBUSY) {
		set_error(app, "host ownership: %s", strerror(errno));
		return 1;
	}
	if (radio_bring_up(&io, &plan, eeprom, &err)) {
		set_error(app, "%s", err.text);
		return 1;
	}
	/* Always configure Band 1 (5.8 GHz) alongside Band 0 (2.4 GHz) so dual-band auto-dwell
	 * and live Web UI band switching work cleanly without reloading firmware. */
	{
		uint64_t lo = (uint64_t)lo1;
		uint32_t outs[MT7996_PROBE_CTL_RF_OUT_MAX];

		if (radio_rf(&io, MT7996_PROBE_CTL_RF_FILTER, 1, (uint32_t)cur_filter_mhz, 0, NULL, &err) < 0 ||
		    radio_cmd(&io, "setup1", RADIO_OP_SETUP, 1, (uint32_t)lo, (uint32_t)(lo >> 32), bw, 60000, &err) ||
		    radio_cmd(&io, "capture1", RADIO_OP_CAPTURE, 1, bw, 0, 0, 60000, &err) ||
		    set_band_gain(&io, 1, plan.lna, plan.lpf, &err) ||
		    radio_rf(&io, MT7996_PROBE_CTL_RF_LOCKS, 0, 0, 0, outs, &err) < 0) {
			if (init_band_mode == BAND_5G8) {
				set_error(app, "%s", err.text);
				return 1;
			}
			say("band 1 (5.8 GHz) setup failed (%s); staying on 2.4 GHz", err.text);
		} else if (outs[1] & 3u) {
			if (init_band_mode == BAND_5G8) {
				set_error(app, "band 1 synthesizer is not in lock at %.3f MHz", (double)lo / 1e6);
				return 1;
			}
			say("band 1 synthesizer not in lock at %.3f MHz; staying on 2.4 GHz", (double)lo / 1e6);
		} else {
			band1_ready = 1;
		}
	}
	if (radio_cmd(&io, active_band == BAND_5G8 ? "select1" : "select0",
		      RADIO_OP_SELECT, (uint32_t)active_band, 0, 0, 0, 60000, &err) ||
	    set_band_gain(&io, (uint32_t)active_band, plan.lna, plan.lpf, &err)) {
		set_error(app, "%s", err.text);
		return 1;
	}
	if (dev_map(d)) {
		set_error(app, "cannot map ring");
		return 1;
	}

	if (d->view.n_slices > d->view.slots + 64) {
		double keeps = 0.8 * (double)(d->view.n_slices - d->view.slots - 64) * DID_SLICE_SAMPLES / cfg.fs;

		if (!o->drop_given || cfg.drop_s > keeps)
			cfg.drop_s = keeps;
	}

	p = did_pipe_new(&cfg, &d->view, emit_event, app->sink);
	if (!p) {
		set_error(app, "no memory for pipeline");
		return 1;
	}
	if (init_gm == GAIN_AGC)
		did_pipe_gain(p, 0, DID_GAIN_UNKNOWN);
	else if (init_gm == GAIN_FIXED)
		did_pipe_gain(p, 0, fixed_gain_less_db(init_lna, init_lpf));
	pthread_mutex_lock(&app->lock);
	app->pipe = p;
	pthread_mutex_unlock(&app->lock);

	uint64_t last_seen_pkts = 0;
	int hold_left_s = 0;

	while (!stopping) {
		uint64_t from = did_ring_completed(&d->view);
		int dwell_s = 0;
		int want_band = active_band;

		if (stream_start(d, &io, &req, &err)) {
			set_error(app, "%s", err.text);
			break;
		}
		streaming = 1;
		{
			const uint64_t come = did_ring_completed(&d->view) - from;
			const double since = (double)come * DID_SLICE_SAMPLES / cfg.fs;

			if (did_pipe_start(p, from, wall_ns() - (since < 15.0 ? (uint64_t)llround(since * 1e9) : 0))) {
				set_error(app, "cannot start pipeline threads");
				break;
			}
			{
				float init_less = ladder_less_db[rung];

				pthread_mutex_lock(&app->lock);
				if (app->o->gain_mode == GAIN_AGC)
					init_less = DID_GAIN_UNKNOWN;
				else if (app->o->gain_mode == GAIN_FIXED)
					init_less = fixed_gain_less_db(app->o->lna, app->o->lpf);
				pthread_mutex_unlock(&app->lock);
				did_pipe_gain(p, (int64_t)from * DID_SLICE_SAMPLES, init_less);
			}
		}
		locator_stream(p);
		publish_state(o, 1);
		pthread_mutex_lock(&app->lock);
		snprintf(app->state, sizeof(app->state), "sniffing");
		app->error[0] = '\0';
		pthread_mutex_unlock(&app->lock);

		while (!stopping && !atomic_load(&d->done)) {
			sleep(1);
			int peak = did_pipe_take_peak(p);
			int clips = did_pipe_take_clips(p);
			struct did_pipe_stats pst;

			did_pipe_stats(p, &pst);
			uint64_t cur_pkts = pst.packets + pst.duplicates;
			if (cur_pkts > last_seen_pkts) {
				last_seen_pkts = cur_pkts;
				hold_left_s = BAND_HOLD_S;
			} else if (hold_left_s > 0) {
				hold_left_s--;
			}
			dwell_s++;

			pthread_mutex_lock(&app->lock);
			int do_gain = app->pending_gain_change;
			int cur_gm = app->o->gain_mode;
			int gm = app->req_gain_mode, rlna = app->req_lna, rlpf = app->req_lpf;
			int do_filter = app->pending_filter, rf_mhz = app->req_filter_mhz;
			int do_band = app->pending_band_mode;
			int cur_bm = app->o->band_mode;
			app->pending_gain_change = 0;
			app->pending_filter = 0;
			app->pending_band_mode = 0;
			pthread_mutex_unlock(&app->lock);

			if (do_filter) {
				if (radio_rf(&io, MT7996_PROBE_CTL_RF_FILTER, (uint32_t)active_band,
					     (uint32_t)rf_mhz, 0, NULL, &err) < 0)
					say("filter %d MHz failed: %s", rf_mhz, err.text);
				else if (band1_ready)
					radio_rf(&io, MT7996_PROBE_CTL_RF_FILTER,
						 (uint32_t)(active_band ^ 1), (uint32_t)rf_mhz, 0, NULL, &err);
			}
			if (do_gain) {
				if (gm == GAIN_AGC) {
					if (!set_band_gain(&io, (uint32_t)active_band, -1, 0, &err))
						did_pipe_gain(p, did_pipe_newest(p), DID_GAIN_UNKNOWN);
					else
						say("gain agc failed: %s", err.text);
				} else if (gm == GAIN_FIXED) {
					if (!set_band_gain(&io, (uint32_t)active_band, rlna, rlpf, &err))
						did_pipe_gain(p, did_pipe_newest(p), fixed_gain_less_db(rlna, rlpf));
					else
						say("gain %d,%d failed: %s", rlna, rlpf, err.text);
				} else {
					if (!set_band_gain(&io, (uint32_t)active_band, ladder[0][0], ladder[0][1], &err)) {
						rung = 0;
						quiet = 0;
						did_pipe_gain(p, did_pipe_newest(p), ladder_less_db[0]);
					} else {
						say("gain auto failed: %s", err.text);
					}
				}
			} else if (cur_gm == GAIN_AUTO) {
				int to = rung;

				quiet = clips < CLIP_LOOKS_QUIET ? quiet + 1 : 0;
				if (peak >= CLIP && clips >= CLIP_LOOKS_STEP && rung + 1 < RUNGS)
					to = rung + 1;
				else if (quiet >= QUIET_SECONDS && rung > 0)
					to = rung - 1;
				if (to != rung) {
					did_pipe_gain(p, did_pipe_newest(p), ladder_less_db[to]);
					if (!set_band_gain(&io, (uint32_t)active_band, ladder[to][0], ladder[to][1], &err)) {
						rung = to;
						quiet = 0;
					} else {
						did_pipe_gain(p, did_pipe_newest(p), ladder_less_db[rung]);
					}
				}
			}
			pthread_mutex_lock(&app->lock);
			app->rung = rung;
			pthread_mutex_unlock(&app->lock);
			write_status(app);
			if (do_filter || do_gain || do_band)
				publish_state(o, 1);

			/* Check requested or automatic dual-band (2.4 GHz <-> 5.8 GHz) switch. */
			if (cur_bm == BAND_2G4 && active_band != BAND_2G4) {
				want_band = BAND_2G4;
				break;
			}
			if (cur_bm == BAND_5G8 && active_band != BAND_5G8 && band1_ready) {
				want_band = BAND_5G8;
				break;
			}
			if (cur_bm == BAND_AUTO && band1_ready && hold_left_s == 0 && dwell_s >= BAND_DWELL_S) {
				want_band = active_band ^ 1;
				break;
			}
		}
		locator_stream(NULL);
		did_pipe_stop(p);
		stream_stop(d, &io, req);
		streaming = 0;
		if (stopping) {
			again = 0;
			break;
		}
		if (want_band != active_band) {
			double new_lo = want_band == BAND_5G8 ? lo1 : lo0;
			int glna, glpf;

			pthread_mutex_lock(&app->lock);
			int cgm = app->o->gain_mode;
			glna = cgm == GAIN_AGC ? -1 : cgm == GAIN_FIXED ? app->o->lna : ladder[0][0];
			glpf = cgm == GAIN_FIXED ? app->o->lpf : ladder[0][1];
			pthread_mutex_unlock(&app->lock);
			if (radio_cmd(&io, want_band == BAND_5G8 ? "select1" : "select0",
				      RADIO_OP_SELECT, (uint32_t)want_band, 0, 0, 0, 60000, &err) ||
			    set_band_gain(&io, (uint32_t)want_band, glna, glpf, &err)) {
				say("band %d switch failed: %s", want_band, err.text);
			} else {
				active_band = want_band;
				if (cgm == GAIN_AUTO) {
					rung = 0;
					quiet = 0;
				}
				did_pipe_set_lo(p, new_lo);
				pthread_mutex_lock(&app->lock);
				o->band = active_band;
				o->pipe.lo_hz = new_lo;
				app->rung = rung;
				pthread_mutex_unlock(&app->lock);
			}
			continue;
		}
		say("stream ended (pump %d); restarting", d->rc);
		if (radio_wait_running(&io, 1000, &err)) {
			set_error(app, "%s", err.text);
			break;
		}
	}

	if (stopping)
		again = 0;
	if (streaming) {
		locator_stream(NULL);
		did_pipe_stop(p);
		stream_stop(d, &io, req);
	}
	pthread_mutex_lock(&app->lock);
	app->pipe = NULL;
	pthread_mutex_unlock(&app->lock);
	did_pipe_free(p);
	publish_state(o, 0);
	dev_unmap(d);
	return again;
}

int main(int argc, char **argv)
{
	struct options o = {
		.device = "/dev/w1700k-sdr",
		.listen = "10.77.0.1",
		.port = DID_DEFAULT_PORT,
		.band = BAND_2G4,
		.band_mode = BAND_2G4,
		.load = "/usr/sbin/w1700k-sniffer load",
		.eeprom = "/run/w1700k-sniffer/eeprom.bin",
		.pump_cpu = -1,
		.gps_baud = 921600,
		.pipe = {
			.fs = DID_DEFAULT_FS,
			.lo_hz = DID_DEFAULT_LO_HZ,
			.workers = 3,
			.max_icfo_bins = 10,
			.turbo_iters = 8,
			.have_noise = 1,
			.noise_dbm = -95.0f,
			.open_db = 5.5f,
			.drop_s = 1e9,
			.expire_ms = 60000.0,
		},
	};
	struct sigaction sa = { .sa_handler = on_signal };
	struct sink sink = { 0 };
	struct device dev = { .fd = -1, .cpu = -1 };
	struct app_ctx app = { .o = &o, .sink = &sink, .dev = &dev, .state = "starting" };
	int wait_s = 5, rc = 0;

	if (parse(argc, argv, &o))
		return usage();
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	pthread_mutex_init(&sink.lock, NULL);
	pthread_mutex_init(&app.lock, NULL);
	locator.o = &o;

	if (o.gps_only) {
		char text[512];

		if (!o.gps || o.replay)
			return usage();
		if (pthread_create(&locator.thread, NULL, locator_main, &locator))
			return 1;
		atomic_store(&locator.started, 1);
		while (!stopping) {
			sleep(1);
			locator_report(text, sizeof(text));
			puts(text);
			fflush(stdout);
			write_status(&app);
		}
		atomic_store(&locator.quit, 1);
		pthread_join(locator.thread, NULL);
		return 0;
	}

	if (o.write_path) {
		sink.file_path = o.write_path;
		sink.file = fopen(o.write_path, "wbe");
		if (!sink.file) {
			say("%s: %s", o.write_path, strerror(errno));
			return 1;
		}
	}

	if (o.replay) {
		if (o.serve_clients > 0) {
			struct did_http_stats hs = { 0 };

			sink.http = did_http_new(o.listen, o.port, HTTP_RING_BYTES,
						 on_http_status, on_http_drones, on_http_control, &app);
			if (!sink.http || did_http_start(sink.http)) {
				say("cannot serve HTTP on %s:%d", o.listen, o.port);
				did_http_stop(sink.http, 0);
				file_close(&sink);
				return 1;
			}
			for (int w = 0; w < 30000 && !stopping && hs.sse_clients < o.serve_clients; w += 20) {
				usleep(20000);
				did_http_stats(sink.http, &hs);
			}
		}
		rc = replay(&app);
		if (sink.http)
			did_http_stop(sink.http, 2000);
		if (file_close(&sink))
			rc = 1;
		return rc;
	}

	sink.http = did_http_new(o.listen, o.port, HTTP_RING_BYTES,
				 on_http_status, on_http_drones, on_http_control, &app);
	if (!sink.http || did_http_start(sink.http)) {
		say("cannot serve HTTP on %s:%d", o.listen, o.port);
		did_http_stop(sink.http, 0);
		file_close(&sink);
		return 1;
	}
	dev.cpu = o.pump_cpu;
	if (dev_open(&dev, o.device)) {
		did_http_stop(sink.http, 0);
		file_close(&sink);
		return 1;
	}
	if (o.gps && !pthread_create(&locator.thread, NULL, locator_main, &locator))
		atomic_store(&locator.started, 1);

	while (!stopping && session(&app)) {
		char err_copy[256];

		pthread_mutex_lock(&app.lock);
		snprintf(err_copy, sizeof(err_copy), "%s", app.error);
		snprintf(app.state, sizeof(app.state), "waiting");
		pthread_mutex_unlock(&app.lock);
		say("%s; retry in %d s", err_copy, wait_s);
		write_status(&app);
		for (int i = 0; i < wait_s && !stopping; i++)
			sleep(1);
		wait_s = wait_s < 60 ? 2 * wait_s : 60;
	}
	if (atomic_load(&locator.started)) {
		atomic_store(&locator.quit, 1);
		pthread_join(locator.thread, NULL);
	}
	pthread_mutex_lock(&app.lock);
	snprintf(app.state, sizeof(app.state), "stopped");
	pthread_mutex_unlock(&app.lock);
	write_status(&app);
	did_http_stop(sink.http, 500);
	file_close(&sink);
	close(dev.fd);
	return 0;
}
