// SPDX-License-Identifier: MIT
/*
 * w1700k-sdrd [--device DEV] [--load PATH] [--eeprom FILE] [--stream-bin PATH]
 *             [--iface IFACE] [--src-ip IP] [--dst-ip IP] [--dst-mac MAC]
 *             [--port N] [--ports N] [--band 0|1|2] [--lo HZ] [--rate 40|80|160|320]
 *             [--filter 20|40|80|160|320] [--packing auto|raw|half|full|split|16|14|8|7]
 *             [--piece BYTES] [--gain auto|agc|LNA,LPF]
 *             [--status FILE] [--state FILE] [--hold FILE] [--dry-run]
 *
 * Unit-side launcher/supervisor for Wideband SDR IQ streaming (mt7996-stream).
 * Brings up all three MT7996 bands using sniffer/src/radio.c, starts WM RADIO_OP_STREAM,
 * launches mt7996-stream exporting UDP IQ slices to the host, and publishes a
 * host/w1700k/controller.py-compatible /tmp/w1700k-state.json so host tools
 * (w1700k-stream, w1700k-spectrum, sdr-recv, SoapySDR, and w1700k tune/band/stop)
 * can consume and control the stream immediately.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "hw/mt7996/probe_page.h"
#include "radio.h"
#include "radio/radio_cmd.h"
#include "w1700k_sdr.h"

#define STREAM_SECONDS_STR "604800"
#define IDLE_MS_STR "300"
#define DRAIN_MS_STR "3000"
#define IP_UDP_OVERHEAD 28
#define HEADERS_OVERHEAD 44		/* 28 IP/UDP + 16 SDR export header */
#define MIN_JUMBO_MTU (8192 + HEADERS_OVERHEAD)
#define WIRE_OVERHEAD 82
#define SENDER_MAX_DATAGRAMS 200000.0
#define LINK_FILL 0.975

struct sdr_opts {
	const char *device;
	const char *load_bin;
	const char *eeprom_path;
	const char *stream_bin;
	const char *iface;
	const char *src_ip;
	const char *dst_ip;
	const char *dst_mac;
	const char *packing;
	const char *status_path;
	const char *state_path;
	const char *hold_path;
	int port;
	int ports;
	int band;
	int rate_msps;
	int filter_mhz;
	int piece;
	int agc;
	int lna;
	int lpf;
	int dry_run;
	int lo_given;
	uint64_t lo_hz;
};

static volatile sig_atomic_t stopping;

static void on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("w1700k-sdrd: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static uint64_t default_lo_hz(int band)
{
	if (band == 0)
		return 2442000000ull;
	if (band == 2)
		return 6105000000ull;
	return 5250000000ull;
}

static uint32_t rate_code_of(int rate_msps)
{
	switch (rate_msps) {
	case 40: return 0;
	case 80: return 1;
	case 160: return 2;
	case 320: return 3;
	default: return 2;
	}
}

static int packing_is_reduced(const char *p)
{
	return !strcmp(p, "16") || !strcmp(p, "14") || !strcmp(p, "8") || !strcmp(p, "7");
}

static int reduced_chunk_bytes(const char *p)
{
	if (!strcmp(p, "16")) return 4096;
	if (!strcmp(p, "14")) return 3584;
	if (!strcmp(p, "8")) return 2048;
	if (!strcmp(p, "7")) return 1792;
	return 0;
}

static int uses_sender(const char *p, int piece)
{
	return packing_is_reduced(p) || !strcmp(p, "split") || piece > 0;
}

static uint32_t fw_packing_code(const char *p)
{
	if (!strcmp(p, "half")) return RADIO_PACKING_HALF;
	if (!strcmp(p, "full")) return RADIO_PACKING_FULL;
	if (!strcmp(p, "split")) return RADIO_PACKING_SPLIT;
	return RADIO_PACKING_RAW;
}

static double on_wire_bytes(int chunk, int piece)
{
	int dgrams = piece > 0 ? (chunk + piece - 1) / piece : 1;

	return (double)chunk + (double)dgrams * WIRE_OVERHEAD;
}

static double wire_rate_bps(const char *p, int rate_msps, int piece)
{
	double per_chunk;

	if (!strcmp(p, "split"))
		per_chunk = 0.625 * on_wire_bytes(3588, piece) + 0.375 * on_wire_bytes(3584, piece);
	else if (packing_is_reduced(p))
		per_chunk = on_wire_bytes(reduced_chunk_bytes(p), piece);
	else if (!strcmp(p, "full"))
		per_chunk = on_wire_bytes(7168, piece);
	else if (!strcmp(p, "half"))
		per_chunk = 0.5 * on_wire_bytes(7168, piece) + 0.5 * on_wire_bytes(8192, piece);
	else
		per_chunk = on_wire_bytes(8192, piece);
	return ((double)rate_msps * 1e6 * 4.0 / 8192.0) * per_chunk * 8.0;
}

static double datagram_rate_ps(const char *p, int rate_msps, int piece)
{
	double avg_dgrams;

	if (packing_is_reduced(p)) {
		int c = reduced_chunk_bytes(p);

		avg_dgrams = (double)((c + piece - 1) / piece);
	} else if (!strcmp(p, "full")) {
		avg_dgrams = (double)((7168 + piece - 1) / piece);
	} else if (!strcmp(p, "half")) {
		avg_dgrams = 0.5 * ((8192 + piece - 1) / piece + (7168 + piece - 1) / piece);
	} else {
		avg_dgrams = (double)((8192 + piece - 1) / piece);
	}
	return ((double)rate_msps * 1e6 * 4.0 / 8192.0) * avg_dgrams;
}

static int packing_fits(const char *p, int rate_msps, int link_mbps, int piece)
{
	if (!strcmp(p, "full") && rate_msps > 160)
		return 0;
	if (packing_is_reduced(p) && rate_msps > 160)
		return 0;
	if (!strcmp(p, "split"))
		return piece == 0 && rate_msps > 160 && wire_rate_bps(p, rate_msps, 0) <= link_mbps * 1e6 * LINK_FILL;
	if (piece > 0 && datagram_rate_ps(p, rate_msps, piece) > SENDER_MAX_DATAGRAMS)
		return 0;
	return wire_rate_bps(p, rate_msps, piece) <= link_mbps * 1e6 * LINK_FILL;
}

static int mtu_needed(const char *p, int piece)
{
	if (!uses_sender(p, piece) || !strcmp(p, "split"))
		return MIN_JUMBO_MTU;
	int chunk = packing_is_reduced(p) ? reduced_chunk_bytes(p) : !strcmp(p, "full") ? 7168 : 8192;
	int payload = (piece > 0 && piece < chunk) ? piece : chunk;

	return payload + HEADERS_OVERHEAD;
}

static const char *choose_packing(const char *req, int rate_msps, int link_mbps, int piece, int mtu,
				  char *err, size_t err_cap)
{
	static const char *const order[] = { "raw", "full", "half", "split", "16", "14", "8", "7" };

	if (req && strcmp(req, "auto") != 0) {
		if (!strcmp(req, "full") && rate_msps > 160) {
			snprintf(err, err_cap, "packing full supports up to 160 Msps (got %d)", rate_msps);
			return NULL;
		}
		if (packing_is_reduced(req) && rate_msps > 160) {
			snprintf(err, err_cap, "reduced packing %s supports up to 160 Msps (got %d)", req, rate_msps);
			return NULL;
		}
		if (!strcmp(req, "split") && (rate_msps <= 160 || piece > 0)) {
			snprintf(err, err_cap, "packing split requires 320 Msps and whole slices");
			return NULL;
		}
		int need = mtu_needed(req, piece);

		if (mtu > 0 && mtu < need) {
			snprintf(err, err_cap, "MTU %d too small for packing %s (needs %d)", mtu, req, need);
			return NULL;
		}
		return req;
	}
	for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
		if (!packing_fits(order[i], rate_msps, link_mbps, piece))
			continue;
		if (mtu > 0 && mtu < mtu_needed(order[i], piece))
			continue;
		return order[i];
	}
	snprintf(err, err_cap, "%d Msps does not fit %d Mbit/s link (MTU %d, piece %d)",
		 rate_msps, link_mbps, mtu, piece);
	return NULL;
}

static void read_link_info(const char *iface, int *speed_mbps, int *mtu)
{
	char path[256], buf[64];
	FILE *f;

	*speed_mbps = 10000;
	*mtu = 9216;
	if (!iface || !*iface)
		return;
	snprintf(path, sizeof(path), "/sys/class/net/%s/mtu", iface);
	f = fopen(path, "r");
	if (f) {
		if (fgets(buf, sizeof(buf), f)) {
			int v = atoi(buf);

			if (v > 0)
				*mtu = v;
		}
		fclose(f);
	}
	snprintf(path, sizeof(path), "/sys/class/net/%s/speed", iface);
	f = fopen(path, "r");
	if (f) {
		if (fgets(buf, sizeof(buf), f)) {
			int v = atoi(buf);

			if (v > 0)
				*speed_mbps = v;
		}
		fclose(f);
	}
}

static int parse_mac(const char *s)
{
	unsigned int m[6];
	char extra = 0;

	return s && sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%c",
			   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &extra) == 6 &&
	       (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]) != 0;
}

static int lookup_arp_mac(const char *ip, const char *iface, char *out, size_t cap)
{
	FILE *f = fopen("/proc/net/arp", "r");
	char line[256];

	if (!f)
		return 0;
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return 0;
	}
	while (fgets(line, sizeof(line), f)) {
		char a_ip[64], hw[16], flags[16], mac[32], mask[32], dev[64];

		if (sscanf(line, "%63s %15s %15s %31s %31s %63s", a_ip, hw, flags, mac, mask, dev) == 6) {
			if (!strcmp(a_ip, ip) && (!iface || !*iface || !strcmp(dev, iface)) && parse_mac(mac)) {
				snprintf(out, cap, "%s", mac);
				fclose(f);
				return 1;
			}
		}
	}
	fclose(f);
	return 0;
}

static int resolve_dst_mac(const char *src_ip, const char *dst_ip, const char *iface, char *out, size_t cap)
{
	if (lookup_arp_mac(dst_ip, iface, out, cap))
		return 1;
	/* Nudge ARP resolution with a harmless 1-byte UDP datagram to port 9 (discard). */
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (fd >= 0) {
		struct sockaddr_in sa = { .sin_family = AF_INET }, da = { .sin_family = AF_INET, .sin_port = htons(9) };

		if (src_ip && inet_pton(AF_INET, src_ip, &sa.sin_addr) == 1)
			(void)bind(fd, (struct sockaddr *)&sa, sizeof(sa));
		if (inet_pton(AF_INET, dst_ip, &da.sin_addr) == 1) {
			uint8_t zero = 0;

			(void)sendto(fd, &zero, 1, 0, (struct sockaddr *)&da, sizeof(da));
		}
		close(fd);
	}
	for (int i = 0; i < 10 && !stopping; i++) {
		usleep(50000);
		if (lookup_arp_mac(dst_ip, iface, out, cap))
			return 1;
	}
	return 0;
}

static void write_file_atomic(const char *path, const char *text)
{
	char tmp[PATH_MAX];
	FILE *f;
	int n;

	if (!path || !*path)
		return;
	n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	if (n < 0 || (size_t)n >= sizeof(tmp))
		return;
	f = fopen(tmp, "w");
	if (!f)
		return;
	int err = (fputs(text, f) == EOF) || ferror(f);

	if (fclose(f) != 0 || err) {
		unlink(tmp);
		return;
	}
	rename(tmp, path);
}

static void json_escape(const char *s, char *out, size_t cap)
{
	size_t w = 0;

	if (!cap)
		return;
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && w + 7 < cap; p++) {
		if (*p == '"' || *p == '\\') {
			out[w++] = '\\';
			out[w++] = (char)*p;
		} else if (*p == '\n') {
			out[w++] = '\\';
			out[w++] = 'n';
		} else if (*p < 0x20 || *p == 0x7f) {
			w += (size_t)snprintf(out + w, cap - w, "\\u%04x", (unsigned)*p);
		} else {
			out[w++] = (char)*p;
		}
	}
	out[w] = '\0';
}

static void write_status(const struct sdr_opts *o, const char *state, const char *packing,
			 const char *transport, int link_mbps, int mtu, const char *err)
{
	char e_esc[512], buf[1536];

	json_escape(err ? err : "", e_esc, sizeof(e_esc));
	snprintf(buf, sizeof(buf),
		 "{\"state\":\"%s\",\"error\":\"%s\",\"band\":%d,\"lo_hz\":%llu,"
		 "\"rate_msps\":%d,\"filter_mhz\":%d,\"packing\":\"%s\",\"transport\":\"%s\","
		 "\"iface\":\"%s\",\"src_ip\":\"%s\",\"dst_ip\":\"%s\",\"port\":%d,\"ports\":%d,"
		 "\"piece\":%d,\"link_mbps\":%d,\"mtu\":%d,\"gain\":\"%s\",\"lna\":%d,\"lpf\":%d}\n",
		 state, e_esc, o->band, (unsigned long long)o->lo_hz, o->rate_msps, o->filter_mhz,
		 packing ? packing : "", transport ? transport : "",
		 o->iface, o->src_ip, o->dst_ip, o->port, o->ports, o->piece,
		 link_mbps, mtu, o->agc ? "agc" : "fixed", o->agc ? -1 : o->lna, o->agc ? -1 : o->lpf);
	write_file_atomic(o->status_path, buf);
}

static void publish_state(const struct sdr_opts *o, const char *packing, int link_mbps, const int locked[3])
{
	char boot[64] = "", text[2048];
	FILE *f;
	uint64_t lo[3] = { default_lo_hz(0), default_lo_hz(1), default_lo_hz(2) };
	int sr[3] = { 320, 320, 320 };
	int flt[3] = { 320, 320, 320 };

	if (!o->state_path || !*o->state_path)
		return;
	lo[o->band] = o->lo_hz;
	sr[o->band] = o->rate_msps;
	flt[o->band] = o->filter_mhz;

	f = fopen("/proc/sys/kernel/random/boot_id", "r");
	if (f) {
		if (fscanf(f, "%63s", boot) != 1)
			boot[0] = '\0';
		fclose(f);
	}
	char pack_json[32];

	if (packing && *packing)
		snprintf(pack_json, sizeof(pack_json), "\"%s\"", packing);
	else
		snprintf(pack_json, sizeof(pack_json), "null");

	char lna_s[16], lpf_s[16];

	if (o->agc) {
		snprintf(lna_s, sizeof(lna_s), "null");
		snprintf(lpf_s, sizeof(lpf_s), "null");
	} else {
		snprintf(lna_s, sizeof(lna_s), "%d", o->lna);
		snprintf(lpf_s, sizeof(lpf_s), "%d", o->lpf);
	}

	snprintf(text, sizeof(text),
		 "{\"boot_id\": \"%s\", \"loaded\": true, \"band\": %d, \"lo_lock\": {}, \"bands\": {"
		 "\"0\": {\"lo_hz\": %llu, \"sample_rate\": %llu, \"capture_rate\": %llu}, "
		 "\"1\": {\"lo_hz\": %llu, \"sample_rate\": %llu, \"capture_rate\": %llu}, "
		 "\"2\": {\"lo_hz\": %llu, \"sample_rate\": %llu, \"capture_rate\": %llu}}, "
		 "\"bands_ready\": [0, 1, 2], \"packing\": %s, \"link_mbps\": %d, \"channels\": 1, "
		 "\"gain_was_agc\": false, \"packing_manual\": null, \"filter_follows_rate\": %s, \"rf\": {"
		 "\"0\": {\"lo_hz\": %llu, \"agc\": %s, \"lna\": %s, \"lpf\": %s, \"filter_mhz\": %d}, "
		 "\"1\": {\"lo_hz\": %llu, \"agc\": %s, \"lna\": %s, \"lpf\": %s, \"filter_mhz\": %d}, "
		 "\"2\": {\"lo_hz\": %llu, \"agc\": %s, \"lna\": %s, \"lpf\": %s, \"filter_mhz\": %d}}, "
		 "\"synth_locked\": [%s, %s, %s], \"relocks\": [1, 1, 1], "
		 "\"session\": \"sdr\", \"busy\": null, \"busy_since\": null}",
		 boot, o->band,
		 (unsigned long long)lo[0], (unsigned long long)sr[0] * 1000000ull, (unsigned long long)sr[0] * 1000000ull,
		 (unsigned long long)lo[1], (unsigned long long)sr[1] * 1000000ull, (unsigned long long)sr[1] * 1000000ull,
		 (unsigned long long)lo[2], (unsigned long long)sr[2] * 1000000ull, (unsigned long long)sr[2] * 1000000ull,
		 pack_json, link_mbps, o->filter_mhz == o->rate_msps ? "true" : "false",
		 (unsigned long long)lo[0], o->band == 0 ? (o->agc ? "true" : "false") : "true",
		 o->band == 0 ? lna_s : "null", o->band == 0 ? lpf_s : "null", flt[0],
		 (unsigned long long)lo[1], o->band == 1 ? (o->agc ? "true" : "false") : "true",
		 o->band == 1 ? lna_s : "null", o->band == 1 ? lpf_s : "null", flt[1],
		 (unsigned long long)lo[2], o->band == 2 ? (o->agc ? "true" : "false") : "true",
		 o->band == 2 ? lna_s : "null", o->band == 2 ? lpf_s : "null", flt[2],
		 locked[0] ? "true" : "false", locked[1] ? "true" : "false", locked[2] ? "true" : "false");
	write_file_atomic(o->state_path, text);
}

static int state_owned_by_sdr(const char *path)
{
	FILE *f = path ? fopen(path, "r") : NULL;
	char buf[2048];
	size_t n;

	if (!f)
		return 0;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return strstr(buf, "\"session\": \"sdr\"") != NULL || strstr(buf, "\"session\":\"sdr\"") != NULL;
}

static int dev_ctl(void *ctx, const uint32_t *addr, const uint32_t *val, int n, uint32_t read_addr,
		   uint32_t *read, int n_read)
{
	int fd = *(int *)ctx;
	struct w1700k_sdr_ctl c = { .count = (uint32_t)n, .read_count = (uint32_t)n_read,
				    .read_address = read_addr, .timeout_ms = 2000 };

	for (int i = 0; i < n; i++) {
		c.address[i] = addr[i];
		c.value[i] = val[i];
	}
	if (ioctl(fd, W1700K_SDR_CTL, &c) < 0)
		return -errno;
	for (int i = 0; i < n_read; i++)
		read[i] = c.read[i];
	return 0;
}

static void dev_nap(void *ctx, int ms)
{
	(void)ctx;
	usleep((useconds_t)ms * 1000u);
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

static int run_load(const char *load_bin)
{
	pid_t pid = fork();

	if (pid < 0)
		return -1;
	if (pid == 0) {
		setpgid(0, 0);
		signal(SIGPIPE, SIG_DFL);
		char *argv[3] = { (char *)load_bin, (char *)"load", NULL };

		execv(load_bin, argv);
		_exit(127);
	}
	(void)setpgid(pid, pid);
	int status = 0;

	for (;;) {
		pid_t w = waitpid(pid, &status, WNOHANG);

		if (w == pid)
			break;
		if (stopping) {
			kill(-pid, SIGKILL);
			while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
				;
			return -1;
		}
		usleep(50000);
	}
	return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int bring_up_all_bands(const struct radio_io *io, const struct sdr_opts *o, const uint8_t *eeprom,
			      int locked[3], struct radio_err *err)
{
	uint64_t lo[3] = { default_lo_hz(0), default_lo_hz(1), default_lo_hz(2) };
	uint32_t bw[3] = { 3, 3, 3 };
	uint32_t flt[3] = { 320, 320, 320 };
	uint32_t outs[MT7996_PROBE_CTL_RF_OUT_MAX];

	lo[o->band] = o->lo_hz;
	bw[o->band] = rate_code_of(o->rate_msps);
	flt[o->band] = (uint32_t)o->filter_mhz;

	if (radio_wait_running(io, 5000, err) || radio_put_eeprom(io, eeprom, err) ||
	    radio_cmd(io, "bringup", RADIO_OP_BRINGUP, 0, 0, 0, 0, 60000, err))
		return -1;

	/* Configure the other two bands first, then the active band last. */
	int order[3];
	int idx = 0;

	for (int b = 0; b < 3; b++)
		if (b != o->band)
			order[idx++] = b;
	order[2] = o->band;

	for (int i = 0; i < 3; i++) {
		int b = order[i];

		if (radio_rf(io, MT7996_PROBE_CTL_RF_FILTER, (uint32_t)b, flt[b], 0, NULL, err) < 0 ||
		    radio_cmd(io, "setup", RADIO_OP_SETUP, (uint32_t)b, (uint32_t)lo[b],
			      (uint32_t)(lo[b] >> 32), bw[b], 60000, err) ||
		    radio_cmd(io, "capture", RADIO_OP_CAPTURE, (uint32_t)b, bw[b], 0, 0, 60000, err))
			return -1;
	}
	if (radio_cmd(io, "select", RADIO_OP_SELECT, (uint32_t)o->band, 0, 0, 0, 60000, err))
		return -1;
	if (o->agc) {
		if (radio_rf(io, MT7996_PROBE_CTL_RF_GAIN, (uint32_t)o->band,
			     MT7996_PROBE_CTL_RF_GAIN_AGC, 0, NULL, err) < 0)
			return -1;
	} else {
		if (radio_rf(io, MT7996_PROBE_CTL_RF_GAIN, (uint32_t)o->band,
			     (uint32_t)o->lna, (uint32_t)o->lpf, NULL, err) < 0)
			return -1;
	}
	if (radio_rf(io, MT7996_PROBE_CTL_RF_LOCKS, 0, 0, 0, outs, err) < 0)
		return -1;
	locked[0] = (outs[0] & 3u) == 0;
	locked[1] = (outs[1] & 3u) == 0;
	locked[2] = (outs[2] & 3u) == 0;
	if (!locked[o->band]) {
		snprintf(err->text, sizeof(err->text), "band %d synthesizer is not in lock at %.3f MHz",
			 o->band, (double)o->lo_hz / 1e6);
		return -1;
	}
	return 0;
}

static int build_stream_argv(const struct sdr_opts *o, const char *packing, const char *dst_mac,
			     int mtu, char **argv, int max_args, char storage[8][32], const char **transport_out)
{
	int n = 0;
	int use_send = uses_sender(packing, o->piece);
	int use_export = !use_send || !strcmp(packing, "split");

	if (use_export && !parse_mac(dst_mac)) {
		if (!strcmp(packing, "split"))
			return -1;
		/* Fallback to kernel UDP sockets (--send) when destination MAC is not resolved. */
		use_export = 0;
		use_send = 1;
	}

	snprintf(storage[0], 32, "0x%08x", MT7996_PROBE_WM_GO);
	snprintf(storage[1], 32, "0x%08x", MT7996_PROBE_STOP_MAGIC);
	snprintf(storage[2], 32, "0x%08x", MT7996_PROBE_GO_MAGIC);
	snprintf(storage[3], 32, "%d", o->port);
	snprintf(storage[4], 32, "%d", o->ports);
	snprintf(storage[5], 32, "%d", o->piece);
	snprintf(storage[6], 32, "%d", mtu > IP_UDP_OVERHEAD ? mtu - IP_UDP_OVERHEAD : 1472);

#define ADD(X) do { if (n + 1 >= max_args) return -1; argv[n++] = (char *)(X); } while (0)
	ADD(o->stream_bin);
	ADD(o->device);
	ADD("--seconds"); ADD(STREAM_SECONDS_STR);
	ADD("--idle-ms"); ADD(IDLE_MS_STR);
	ADD("--stop"); ADD(storage[0]); ADD(storage[1]);
	ADD("--threads"); ADD("0");
	ADD("--go"); ADD(storage[0]); ADD(storage[2]);

	if (use_export) {
		ADD("--export"); ADD(o->iface); ADD(o->src_ip); ADD(o->dst_ip); ADD(dst_mac); ADD(storage[3]);
		ADD("--ports"); ADD(storage[4]);
		ADD("--drain-ms"); ADD(DRAIN_MS_STR);
		if (!use_send) {
			ADD("--export-cpu"); ADD("2");
		}
	}
	if (use_send) {
		ADD("--send"); ADD(o->src_ip); ADD(o->dst_ip); ADD(storage[3]);
		ADD("--ports"); ADD(storage[4]);
		ADD("--senders"); ADD("2");
		if (!strcmp(packing, "split")) {
			ADD("--format"); ADD("14");
			ADD("--split");
		} else if (packing_is_reduced(packing)) {
			ADD("--format"); ADD(packing);
		}
		if (o->piece > 0) {
			ADD("--piece"); ADD(storage[5]);
		} else if (mtu > IP_UDP_OVERHEAD) {
			ADD("--datagram"); ADD(storage[6]);
		}
	}
	ADD("--cpu"); ADD("3");
	argv[n] = NULL;
#undef ADD
	if (transport_out)
		*transport_out = (use_export && use_send) ? "split" : use_export ? "export" : "send";
	return n;
}

static int parse_int(const char *s, long lo, long hi, int *out)
{
	char *end = NULL;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (end == s || *end != '\0' || errno == ERANGE || v < lo || v > hi)
		return -1;
	*out = (int)v;
	return 0;
}

static int parse_double(const char *s, double lo, double hi, double *out)
{
	char *end = NULL;
	double v;

	errno = 0;
	v = strtod(s, &end);
	if (end == s || *end != '\0' || errno == ERANGE || !(v >= lo && v <= hi))
		return -1;
	*out = v;
	return 0;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: w1700k-sdrd [--device DEV] [--load PATH] [--eeprom FILE] [--stream-bin PATH]\n"
		"       [--iface IF] [--src-ip IP] [--dst-ip IP] [--dst-mac MAC] [--port N] [--ports N]\n"
		"       [--band 0|1|2] [--lo HZ] [--rate 40|80|160|320] [--filter 20|40|80|160|320]\n"
		"       [--packing auto|raw|half|full|split|16|14|8|7] [--piece BYTES] [--gain auto|agc|LNA,LPF]\n"
		"       [--status FILE] [--state FILE] [--hold FILE] [--dry-run]\n");
	return 2;
}

static int parse_args(int argc, char **argv, struct sdr_opts *o)
{
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;

		if (!strcmp(a, "--dry-run")) {
			o->dry_run = 1;
			continue;
		}
		if (!v)
			return -1;
		if (!strcmp(a, "--device")) {
			o->device = v;
		} else if (!strcmp(a, "--load")) {
			o->load_bin = v;
		} else if (!strcmp(a, "--eeprom")) {
			o->eeprom_path = v;
		} else if (!strcmp(a, "--stream-bin")) {
			o->stream_bin = v;
		} else if (!strcmp(a, "--iface")) {
			size_t ilen = strlen(v);

			if (ilen < 1 || ilen > 15)
				return -1;
			for (size_t k = 0; k < ilen; k++) {
				unsigned char ch = (unsigned char)v[k];
				if (!isalnum(ch) && ch != '_' && ch != '-' && ch != '.')
					return -1;
			}
			o->iface = v;
		} else if (!strcmp(a, "--src-ip")) {
			struct in_addr addr;

			if (inet_pton(AF_INET, v, &addr) != 1)
				return -1;
			o->src_ip = v;
		} else if (!strcmp(a, "--dst-ip")) {
			struct in_addr addr;

			if (inet_pton(AF_INET, v, &addr) != 1)
				return -1;
			o->dst_ip = v;
		} else if (!strcmp(a, "--dst-mac")) {
			if (*v && !parse_mac(v))
				return -1;
			o->dst_mac = *v ? v : NULL;
		} else if (!strcmp(a, "--port")) {
			if (parse_int(v, 1, 65535, &o->port))
				return -1;
		} else if (!strcmp(a, "--ports")) {
			if (parse_int(v, 1, 64, &o->ports))
				return -1;
		} else if (!strcmp(a, "--band")) {
			if (parse_int(v, 0, 2, &o->band))
				return -1;
		} else if (!strcmp(a, "--lo")) {
			double hz = 0;

			if (parse_double(v, 2.0e9, 8.0e9, &hz))
				return -1;
			o->lo_hz = (uint64_t)llround(hz);
			o->lo_given = 1;
		} else if (!strcmp(a, "--rate")) {
			int r = 0;

			if (parse_int(v, 40, 320, &r) || (r != 40 && r != 80 && r != 160 && r != 320))
				return -1;
			o->rate_msps = r;
		} else if (!strcmp(a, "--filter")) {
			int fl = 0;

			if (parse_int(v, 20, 320, &fl) ||
			    (fl != 20 && fl != 40 && fl != 80 && fl != 160 && fl != 320))
				return -1;
			o->filter_mhz = fl;
		} else if (!strcmp(a, "--packing")) {
			if (strcmp(v, "auto") && strcmp(v, "raw") && strcmp(v, "half") && strcmp(v, "full") &&
			    strcmp(v, "split") && !packing_is_reduced(v))
				return -1;
			o->packing = v;
		} else if (!strcmp(a, "--piece")) {
			if (*v && (parse_int(v, 256, 8192, &o->piece)))
				return -1;
		} else if (!strcmp(a, "--gain")) {
			if (!strcmp(v, "auto") || !strcmp(v, "agc")) {
				o->agc = 1;
			} else {
				int lna = 0, lpf = 0;
				char extra = 0;

				if (sscanf(v, "%d,%d%c", &lna, &lpf, &extra) != 2 ||
				    lna < 0 || lna > 4 || lpf < 0 || lpf > 9)
					return -1;
				o->agc = 0;
				o->lna = lna;
				o->lpf = lpf;
			}
		} else if (!strcmp(a, "--status")) {
			o->status_path = v;
		} else if (!strcmp(a, "--state")) {
			o->state_path = v;
		} else if (!strcmp(a, "--hold")) {
			o->hold_path = v;
		} else {
			say("unknown option: %s", a);
			return -1;
		}
		i++;
	}
	if (!o->lo_given)
		o->lo_hz = default_lo_hz(o->band);
	if (o->band == 0 && (o->lo_hz < 2070000000ull || o->lo_hz > 2750000000ull)) {
		say("band 0 LO must be in 2070-2750 MHz");
		return -1;
	}
	if (o->band > 0 && (o->lo_hz < 4640000000ull || o->lo_hz > 8000000000ull)) {
		say("band %d LO must be in 4640-8000 MHz", o->band);
		return -1;
	}
	if (!o->filter_mhz)
		o->filter_mhz = o->rate_msps;
	return 0;
}

static int run_session(const struct sdr_opts *o)
{
	int link_mbps = 10000, mtu = 9216;

	read_link_info(o->iface, &link_mbps, &mtu);

	char perr[256] = "";
	const char *packing = choose_packing(o->packing, o->rate_msps, link_mbps, o->piece, mtu, perr, sizeof(perr));

	if (!packing) {
		say("%s", perr);
		write_status(o, "error", "", "", link_mbps, mtu, perr);
		return 1;
	}

	char mac_buf[32] = "";
	const char *dst_mac = o->dst_mac;

	write_status(o, "loading", packing, "", link_mbps, mtu, "");
	if (run_load(o->load_bin) != 0) {
		say("firmware load failed (%s load)", o->load_bin);
		write_status(o, "error", packing, "", link_mbps, mtu, "firmware load failed");
		return 1;
	}

	uint8_t eeprom[RADIO_EEPROM_BYTES];

	if (read_eeprom(o->eeprom_path, eeprom) != 0) {
		say("cannot read calibration EEPROM %s", o->eeprom_path);
		write_status(o, "error", packing, "", link_mbps, mtu, "cannot read calibration EEPROM");
		return 1;
	}

	int fd = open(o->device, O_RDWR | O_CLOEXEC);
	struct w1700k_sdr_info info = { 0 };

	if (fd < 0 || ioctl(fd, W1700K_SDR_GET_INFO, &info) < 0 || info.abi_version != W1700K_SDR_ABI_VERSION) {
		say("%s: %s", o->device, strerror(errno));
		if (fd >= 0)
			close(fd);
		write_status(o, "error", packing, "", link_mbps, mtu, "cannot open radio device");
		return 1;
	}

	const struct radio_io io = { .ctl = dev_ctl, .nap = dev_nap, .ctx = &fd };
	struct radio_err rerr = { "" };
	int locked[3] = { 0, 0, 0 };

	if (bring_up_all_bands(&io, o, eeprom, locked, &rerr) != 0) {
		say("radio bring-up failed: %s", rerr.text);
		close(fd);
		write_status(o, "error", packing, "", link_mbps, mtu, rerr.text);
		return 1;
	}

	if (!dst_mac && (!uses_sender(packing, o->piece) || !strcmp(packing, "split"))) {
		if (resolve_dst_mac(o->src_ip, o->dst_ip, o->iface, mac_buf, sizeof(mac_buf)))
			dst_mac = mac_buf;
		else
			say("ARP for %s unresolved on %s; using kernel UDP sockets (--send)", o->dst_ip, o->iface);
	}

	char *sargv[40];
	char stor[8][32];
	const char *transport = "";

	if (build_stream_argv(o, packing, dst_mac, mtu, sargv, 40, stor, &transport) < 0) {
		say("cannot build mt7996-stream command for packing %s (MAC unresolved?)", packing);
		close(fd);
		write_status(o, "error", packing, "", link_mbps, mtu, "destination MAC unresolved for split packing");
		return 1;
	}

	const uint32_t sargs[4] = { fw_packing_code(packing), 0, 0, 0 };
	uint32_t sreq = 0, sres = 0;

	if (radio_post(&io, RADIO_OP_STREAM, sargs, &sreq, &rerr) != 0) {
		say("RADIO_OP_STREAM post failed: %s", rerr.text);
		close(fd);
		write_status(o, "error", packing, transport, link_mbps, mtu, rerr.text);
		return 1;
	}
	usleep(50000);
	{
		int ack = radio_acked(&io, sreq, &sres, &rerr);

		if (ack != 0) {
			if (ack > 0)
				snprintf(rerr.text, sizeof(rerr.text), "WM refused stream (result %#x)", sres);
			say("%s", rerr.text);
			close(fd);
			write_status(o, "error", packing, transport, link_mbps, mtu, rerr.text);
			return 1;
		}
	}

	pid_t spid = fork();

	if (spid < 0) {
		say("fork failed: %s", strerror(errno));
		close(fd);
		write_status(o, "error", packing, transport, link_mbps, mtu, "fork failed");
		return 1;
	}
	if (spid == 0) {
		setpgid(0, 0);
		signal(SIGPIPE, SIG_DFL);
		int dn = open("/dev/null", O_RDONLY);

		if (dn >= 0) {
			if (dn != STDIN_FILENO) {
				dup2(dn, STDIN_FILENO);
				close(dn);
			}
		}
		execv(o->stream_bin, sargv);
		_exit(127);
	}
	(void)setpgid(spid, spid);

	/* Wait up to 10 s for the WM producer to take the go word (reads as 0). */
	int started = 0;

	for (int waited = 0; waited < 10000 && !stopping; waited += 100) {
		int st = 0;

		if (waitpid(spid, &st, WNOHANG) == spid) {
			spid = -1;
			break;
		}
		uint32_t word = 1;

		if (!io.ctl(io.ctx, NULL, NULL, 0, MT7996_PROBE_WM_GO, &word, 1) && word == 0) {
			started = 1;
			break;
		}
		usleep(100000);
	}

	if (!started) {
		say("WM producer did not start");
		if (spid > 0) {
			kill(spid, SIGINT);
			for (int i = 0; i < 50; i++) {
				int st = 0;

				if (waitpid(spid, &st, WNOHANG) == spid) {
					spid = -1;
					break;
				}
				usleep(100000);
			}
			if (spid > 0) {
				kill(-spid, SIGKILL);
				while (waitpid(spid, NULL, 0) < 0 && errno == EINTR)
					;
			}
		}
		for (int w = 0; w < 6000 && radio_acked(&io, sreq, &sres, &rerr) == 0; w += 100)
			usleep(100000);
		close(fd);
		write_status(o, "error", packing, transport, link_mbps, mtu, "producer did not take go word");
		return 1;
	}

	publish_state(o, packing, link_mbps, locked);
	write_status(o, "streaming", packing, transport, link_mbps, mtu, "");
	say("streaming band %d (%.3f MHz, %d Msps, packing=%s via %s) -> %s:%d",
	    o->band, (double)o->lo_hz / 1e6, o->rate_msps, packing, transport, o->dst_ip, o->port);

	int child_exited = 0;

	while (!stopping) {
		int st = 0;
		pid_t w = waitpid(spid, &st, WNOHANG);

		if (w == spid) {
			child_exited = 1;
			spid = -1;
			break;
		}
		usleep(200000);
	}

	if (child_exited && !stopping && !state_owned_by_sdr(o->state_path)) {
		/* A host w1700k controller took over control (stopped or restarted the stream):
		 * yield cleanly and put ourselves on hold so we do not fight the host. */
		say("host controller took over the radio; yielding");
		write_file_atomic(o->hold_path, "");
		if (o->status_path)
			unlink(o->status_path);
		close(fd);
		return 0;
	}

	if (spid > 0) {
		kill(spid, SIGINT);
		for (int i = 0; i < 100; i++) {
			int st = 0;

			if (waitpid(spid, &st, WNOHANG) == spid) {
				spid = -1;
				break;
			}
			usleep(100000);
		}
		if (spid > 0) {
			kill(-spid, SIGKILL);
			while (waitpid(spid, NULL, 0) < 0 && errno == EINTR)
				;
		}
	}

	/* Wait for WM STREAM ack so the radio is cleanly back at rest. */
	for (int w = 0; w < 6000 && radio_acked(&io, sreq, &sres, &rerr) == 0; w += 100)
		usleep(100000);
	close(fd);

	if (state_owned_by_sdr(o->state_path))
		unlink(o->state_path);
	if (stopping) {
		if (o->status_path)
			unlink(o->status_path);
		return 0;
	}
	write_status(o, "error", packing, transport, link_mbps, mtu, "stream ended unexpectedly");
	return 1;
}

int main(int argc, char **argv)
{
	struct sdr_opts o = {
		.device = "/dev/w1700k-sdr",
		.load_bin = "/usr/sbin/w1700k-sniffer",
		.eeprom_path = "/run/w1700k-sniffer/eeprom.bin",
		.stream_bin = "/usr/sbin/mt7996-stream",
		.iface = "eth1",
		.src_ip = "10.77.0.1",
		.dst_ip = "10.77.0.10",
		.packing = "auto",
		.status_path = "/run/w1700k-sdr/status.json",
		.state_path = "/tmp/w1700k-state.json",
		.hold_path = "/run/w1700k-sdr/hold",
		.port = 7700,
		.ports = 8,
		.band = 1,
		.rate_msps = 160,
		.agc = 1,
	};

	if (parse_args(argc, argv, &o))
		return usage();

	struct sigaction sa = { .sa_handler = on_signal };

	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	if (o.dry_run) {
		int link_mbps = 10000, mtu = 9216;
		char perr[256] = "";

		read_link_info(o.iface, &link_mbps, &mtu);
		const char *packing = choose_packing(o.packing, o.rate_msps, link_mbps, o.piece, mtu, perr, sizeof(perr));

		if (!packing) {
			say("%s", perr);
			return 1;
		}
		const char *dst_mac = o.dst_mac ? o.dst_mac : "02:00:00:00:00:01";
		char *sargv[40];
		char stor[8][32];
		const char *tr = "";
		int n = build_stream_argv(&o, packing, dst_mac, mtu, sargv, 40, stor, &tr);

		if (n < 0)
			return 1;
		printf("{\"band\":%d,\"lo_hz\":%llu,\"rate_msps\":%d,\"filter_mhz\":%d,"
		       "\"packing\":\"%s\",\"transport\":\"%s\",\"argv\":[",
		       o.band, (unsigned long long)o.lo_hz, o.rate_msps, o.filter_mhz, packing, tr);
		for (int i = 0; i < n; i++) {
			char esc[128];

			json_escape(sargv[i], esc, sizeof(esc));
			printf("%s\"%s\"", i ? "," : "", esc);
		}
		printf("]}\n");
		return 0;
	}

	/* Retry with backoff (5..30 s) on hardware/network failures instead of exiting into an
	 * unthrottled init respawn loop, keeping status.json ("error") visible in Control Hub. */
	int wait_s = 5;

	for (;;) {
		int rc = run_session(&o);

		if (rc == 0 || stopping)
			break;
		say("retrying in %d s", wait_s);
		for (int i = 0; i < wait_s * 10 && !stopping; i++)
			usleep(100000);
		if (stopping)
			break;
		wait_s = wait_s < 30 ? wait_s * 2 : 30;
	}
	if (o.status_path)
		unlink(o.status_path);
	return 0;
}
