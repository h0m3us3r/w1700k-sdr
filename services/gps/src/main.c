/* SPDX-License-Identifier: MIT
 * w1700k-gpsd: Full GNSS / GPS Viewer, WAAS/SBAS & RTCM3/RTK control daemon.
 *
 *   - Opens /dev/ttyS2 (921600 8N1) with flock(), defaults volatilely to WAAS ON
 *     ($PAIR410,1 + $PAIR400,2) and RTCM3 OFF.
 *   - Allows live switching (zero reboot) between WAAS, Standard L1, RTK MSM4,
 *     RTK MSM7, and RTK Base (MSM7 + 1005) + 1/2/5/10 Hz fix rate while running.
 *   - On exit, automatically disables RTCM3 raw output and restores WAAS ON so
 *     RTK binary output is strictly active only while this service runs.
 *   - Serves rich SPA + JSON + SSE on HTTP :57019, raw NMEA+RTCM3 TCP on :57020
 *     (for RTKLIB tcpcli://), and clean NMEA-only TCP on 127.0.0.1:57021 so
 *     on-unit sniffers can share GPS simultaneously.
 */
#define _GNU_SOURCE
#include "gpsd.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#if defined(__has_include) && __has_include(<linux/serial.h>)
#include <linux/serial.h>
#define HAVE_SERIAL_TYPE 1
#endif

#define MAX_HTTP_CLIENTS 16
#define MAX_TCP_CLIENTS  8
#define PAIR_Q_MAX       32
#define JSON_CAP         65536
#define REQ_MAX          4096

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* ---- Safe string builder ---- */
struct sb {
	char *buf;
	size_t cap;
	size_t len;
};

static void sb_init(struct sb *s, char *buf, size_t cap)
{
	s->buf = buf;
	s->cap = cap;
	s->len = 0;
	if (cap > 0)
		buf[0] = '\0';
}

static void sb_puts(struct sb *s, const char *str)
{
	if (!str || s->len + 1 >= s->cap)
		return;
	size_t n = strlen(str);
	size_t avail = s->cap - 1 - s->len;

	if (n > avail)
		n = avail;
	memcpy(s->buf + s->len, str, n);
	s->len += n;
	s->buf[s->len] = '\0';
}

static void sb_printf(struct sb *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(struct sb *s, const char *fmt, ...)
{
	if (s->len + 1 >= s->cap)
		return;
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintf(s->buf + s->len, s->cap - s->len, fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if ((size_t)n >= s->cap - s->len)
		s->len = s->cap - 1;
	else
		s->len += (size_t)n;
}

static void sb_json_str(struct sb *s, const char *str)
{
	sb_puts(s, "\"");
	if (str) {
		for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
			if (*p == '"' || *p == '\\') {
				char esc[3] = { '\\', (char)*p, '\0' };
				sb_puts(s, esc);
			} else if (*p == '\n') {
				sb_puts(s, "\\n");
			} else if (*p == '\r') {
				sb_puts(s, "\\r");
			} else if (*p == '\t') {
				sb_puts(s, "\\t");
			} else if (*p >= 0x20 && *p < 0x7f) {
				char ch[2] = { (char)*p, '\0' };
				sb_puts(s, ch);
			}
		}
	}
	sb_puts(s, "\"");
}

static int json_get_str(const char *json, const char *key, char *out, size_t cap)
{
	char pat[64];

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(json, pat);

	if (!p)
		return 0;
	p = strchr(p + strlen(pat), ':');
	if (!p)
		return 0;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		p++;
	if (*p != '"')
		return 0;
	p++;
	size_t n = 0;

	while (*p && *p != '"' && n + 1 < cap) {
		if (*p == '\\' && p[1])
			p++;
		out[n++] = *p++;
	}
	out[n] = '\0';
	return *p == '"';
}

static int json_get_int(const char *json, const char *key, int *out)
{
	char pat[64];

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(json, pat);

	if (!p)
		return 0;
	p = strchr(p + strlen(pat), ':');
	if (!p)
		return 0;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		p++;
	if (*p != '-' && !isdigit((unsigned char)*p))
		return 0;
	char *end = NULL;
	long v = strtol(p, &end, 10);

	if (!end || end == p)
		return 0;
	*out = (int)v;
	return 1;
}

static void write_file_atomic(const char *path, const char *content)
{
	if (!path || !*path)
		return;
	char tmp[512];

	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
		return;
	FILE *f = fopen(tmp, "wb");

	if (!f)
		return;
	fwrite(content, 1, strlen(content), f);
	fclose(f);
	rename(tmp, path);
}

/* ---- PAIR Command Queue ---- */
struct pair_cmd {
	int cmd_id;
	char body[64];
	int tries;
	uint64_t last_tx_ms;
};

struct http_client {
	int fd;
	int is_sse;
	int is_rtcm_dl;
	uint64_t dl_end_ms;
	char req[REQ_MAX];
	size_t req_len;
	char *resp;
	size_t resp_len;
	size_t resp_sent;
	int owns_resp;
	uint64_t last_ms;
};

struct gpsd_app {
	char listen_ip[64];
	int http_port;
	int raw_port;
	int nmea_port;
	char dev_path[256];
	long baud;
	char status_path[256];
	char port_file[256];

	int uart_fd;
	int uart_writable;
	char port_state[32];
	char port_error[512];
	uint64_t last_open_try_ms;
	uint64_t uart_rx_bytes;
	uint64_t uart_tx_bytes;

	int http_listen_fd;
	int raw_listen_fd;
	int nmea_listen_fd;
	int bound_http_port;

	struct http_client http[MAX_HTTP_CLIENTS];
	int raw_fds[MAX_TCP_CLIENTS];
	int nmea_fds[MAX_TCP_CLIENTS];

	struct pair_cmd pq[PAIR_Q_MAX];
	int pq_head;
	int pq_count;
	uint64_t pq_hold_until_ms;

	struct gnss_state st;
	char *json_buf;
	uint64_t last_status_ms;
	uint64_t last_sse_ms;
};

static size_t format_pair_pkt(const char *body, char *out, size_t cap)
{
	uint8_t x = 0;

	for (const char *p = body; *p; p++)
		x ^= (uint8_t)*p;
	int n = snprintf(out, cap, "\r\n$%s*%02X\r\n", body, x);

	return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

static void pair_queue_push(struct gpsd_app *app, int cmd_id, const char *body)
{
	if (app->pq_count >= PAIR_Q_MAX)
		return;
	int idx = (app->pq_head + app->pq_count) % PAIR_Q_MAX;

	app->pq[idx].cmd_id = cmd_id;
	snprintf(app->pq[idx].body, sizeof(app->pq[idx].body), "%s", body);
	app->pq[idx].tries = 0;
	app->pq[idx].last_tx_ms = 0;
	app->pq_count++;
}

static void pair_queue_pop(struct gpsd_app *app)
{
	if (app->pq_count <= 0)
		return;
	app->pq_head = (app->pq_head + 1) % PAIR_Q_MAX;
	app->pq_count--;
}

static void pair_queue_tick(struct gpsd_app *app, uint64_t now);

static void pair_queue_on_ack(void *ctx, int cmd_id, int result)
{
	struct gpsd_app *app = (struct gpsd_app *)ctx;

	if (result == 1 && cmd_id != 4)
		return; /* 1 = command processing; wait for final 0/err (except PAIR004 hot start) */
	if (cmd_id == 392 && result != 0) {
		app->st.jam_scanning = 0;
		app->st.jam_err = 1;
	}
	if (app->pq_count > 0 && app->pq[app->pq_head].cmd_id == cmd_id) {
		pair_queue_pop(app);
		if (cmd_id == 4) {
			/* Allow ~900 ms for AG3352 hot-start before re-applying mode & AGC */
			app->pq_hold_until_ms = now_ms() + 900;
			return;
		}
		/* Immediately dispatch next command while the AG3352 UART is awake! */
		if (app->pq_count > 0)
			pair_queue_tick(app, now_ms());
	}
}

static void pair_queue_append_mode(struct gpsd_app *app, enum gps_op_mode mode, int rate_ms)
{
	switch (mode) {
	case GPS_MODE_STANDARD:
		pair_queue_push(app, 862, "PAIR862,0,0,1135");
		pair_queue_push(app, 430, "PAIR430,0");
		pair_queue_push(app, 432, "PAIR432,-1");
		pair_queue_push(app, 434, "PAIR434,0");
		pair_queue_push(app, 436, "PAIR436,0");
		pair_queue_push(app, 410, "PAIR410,0");
		pair_queue_push(app, 400, "PAIR400,0");
		break;
	case GPS_MODE_RTK_MSM4:
		pair_queue_push(app, 410, "PAIR410,1");
		pair_queue_push(app, 400, "PAIR400,2");
		pair_queue_push(app, 430, "PAIR430,1");
		pair_queue_push(app, 432, "PAIR432,0");
		pair_queue_push(app, 434, "PAIR434,0");
		pair_queue_push(app, 436, "PAIR436,1");
		pair_queue_push(app, 862, "PAIR862,0,0,1151");
		break;
	case GPS_MODE_RTK_MSM7:
		pair_queue_push(app, 410, "PAIR410,1");
		pair_queue_push(app, 400, "PAIR400,2");
		pair_queue_push(app, 430, "PAIR430,1");
		pair_queue_push(app, 432, "PAIR432,1");
		pair_queue_push(app, 434, "PAIR434,0");
		pair_queue_push(app, 436, "PAIR436,1");
		pair_queue_push(app, 862, "PAIR862,0,0,1151");
		break;
	case GPS_MODE_RTK_BASE:
		pair_queue_push(app, 410, "PAIR410,1");
		pair_queue_push(app, 400, "PAIR400,2");
		pair_queue_push(app, 430, "PAIR430,1");
		pair_queue_push(app, 432, "PAIR432,1");
		pair_queue_push(app, 434, "PAIR434,1");
		pair_queue_push(app, 436, "PAIR436,1");
		pair_queue_push(app, 862, "PAIR862,0,0,1151");
		break;
	case GPS_MODE_WAAS:
	default:
		pair_queue_push(app, 862, "PAIR862,0,0,1135");
		pair_queue_push(app, 430, "PAIR430,0");
		pair_queue_push(app, 432, "PAIR432,-1");
		pair_queue_push(app, 434, "PAIR434,0");
		pair_queue_push(app, 436, "PAIR436,0");
		pair_queue_push(app, 410, "PAIR410,1");
		pair_queue_push(app, 400, "PAIR400,2");
		break;
	}
	char rcmd[32];

	snprintf(rcmd, sizeof(rcmd), "PAIR050,%d", rate_ms);
	pair_queue_push(app, 50, rcmd);
	/* Read back hardware confirmation */
	pair_queue_push(app, 411, "PAIR411");
	pair_queue_push(app, 401, "PAIR401");
	pair_queue_push(app, 433, "PAIR433");
	pair_queue_push(app, 435, "PAIR435");
	pair_queue_push(app, 437, "PAIR437");
	pair_queue_push(app, 51, "PAIR051");
	pair_queue_push(app, 75, "PAIR075");
	pair_queue_push(app, 357, "PAIR357,1");
}

static void pair_queue_apply_mode(struct gpsd_app *app, enum gps_op_mode mode, int rate_ms)
{
	app->st.mode = mode;
	app->st.rate_ms = rate_ms;
	/* Clear pending queue so operator switches take immediate effect */
	app->pq_head = 0;
	app->pq_count = 0;
	app->pq_hold_until_ms = 0;
	pair_queue_append_mode(app, mode, rate_ms);
}

/* Exit $PAIR392 scan cleanly via hot-start ($PAIR004) and restore active mode + 1 Hz AGC */
static void pair_queue_exit_jam_scan(struct gpsd_app *app, uint64_t now)
{
	app->pq_head = 0;
	app->pq_count = 0;
	app->pq_hold_until_ms = 0;
	pair_queue_push(app, 4, "PAIR004");
	pair_queue_append_mode(app, app->st.mode, app->st.rate_ms);
	pair_queue_tick(app, now);
}

static void on_jam_done(void *ctx)
{
	struct gpsd_app *app = (struct gpsd_app *)ctx;

	pair_queue_exit_jam_scan(app, now_ms());
}

static void pair_queue_query_info(struct gpsd_app *app)
{
	pair_queue_push(app, 21, "PAIR021");
	pair_queue_push(app, 67, "PAIR067");
	pair_queue_push(app, 865, "PAIR865,0,0");
	pair_queue_push(app, 411, "PAIR411");
	pair_queue_push(app, 401, "PAIR401");
	pair_queue_push(app, 433, "PAIR433");
	pair_queue_push(app, 435, "PAIR435");
	pair_queue_push(app, 437, "PAIR437");
	pair_queue_push(app, 51, "PAIR051");
	pair_queue_push(app, 75, "PAIR075");
	pair_queue_push(app, 357, "PAIR357,1");
}

static void pair_queue_tick(struct gpsd_app *app, uint64_t now)
{
	if (app->uart_fd < 0 || !app->uart_writable || app->pq_count <= 0)
		return;
	if (app->pq_hold_until_ms && now < app->pq_hold_until_ms)
		return;
	app->pq_hold_until_ms = 0;
	struct pair_cmd *c = &app->pq[app->pq_head];

	if (c->tries > 0 && now < c->last_tx_ms + 180)
		return;
	if (c->tries >= 25) {
		/* Give up on this command after ~4.5s and advance */
		pair_queue_pop(app);
		return;
	}
	char pkt[96];
	size_t n = format_pair_pkt(c->body, pkt, sizeof(pkt));

	if (n > 0) {
		ssize_t w = write(app->uart_fd, pkt, n);

		if (w > 0)
			app->uart_tx_bytes += (uint64_t)w;
	}
	c->tries++;
	c->last_tx_ms = now;
}

/* Restore WAAS ON and RTCM3 OFF on clean shutdown so RTK raw stream stops with the service. */
static void pair_restore_safe_on_exit(struct gpsd_app *app)
{
	if (app->uart_fd < 0 || !app->uart_writable)
		return;
	if (app->st.jam_scanning) {
		char pkt[32];
		size_t n = format_pair_pkt("PAIR004", pkt, sizeof(pkt));
		if (n > 0) {
			for (int r = 0; r < 2; r++) {
				ssize_t ignored = write(app->uart_fd, pkt, n);
				(void)ignored;
				usleep(50000);
			}
			usleep(500000);
		}
	}
	static const char *const cleanup[] = {
		"PAIR357,0", "PAIR074,1",
		"PAIR862,0,0,1135", "PAIR430,0", "PAIR432,-1", "PAIR434,0", "PAIR436,0",
		"PAIR410,1", "PAIR400,2", "PAIR050,1000",
	};
	for (int rep = 0; rep < 3; rep++) {
		for (size_t i = 0; i < sizeof(cleanup) / sizeof(cleanup[0]); i++) {
			char pkt[96];
			size_t n = format_pair_pkt(cleanup[i], pkt, sizeof(pkt));

			if (n > 0) {
				ssize_t ignored = write(app->uart_fd, pkt, n);
				(void)ignored;
			}
			usleep(35000);
		}
	}
}

/* ---- TCP broadcast helpers ---- */
static int tcp_listen(const char *ip, int port, int *bound_port)
{
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	int one = 1;

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (!ip || !*ip || !strcmp(ip, "0.0.0.0"))
		sa.sin_addr.s_addr = htonl(INADDR_ANY);
	else if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) {
		close(fd);
		return -1;
	}
	if (bind(fd, (const struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 8) < 0) {
		close(fd);
		return -1;
	}
	if (bound_port) {
		struct sockaddr_in b;
		socklen_t bl = sizeof(b);

		if (getsockname(fd, (struct sockaddr *)&b, &bl) == 0)
			*bound_port = (int)ntohs(b.sin_port);
	}
	return fd;
}

static void broadcast_fds(int *fds, int max_n, const void *buf, size_t len)
{
	for (int i = 0; i < max_n; i++) {
		if (fds[i] < 0)
			continue;
		ssize_t n = send(fds[i], buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);

		if ((n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) ||
		    (n >= 0 && (size_t)n != len)) {
			close(fds[i]);
			fds[i] = -1;
		}
	}
}

static void on_clean_nmea(void *ctx, const char *line, size_t len)
{
	struct gpsd_app *app = (struct gpsd_app *)ctx;
	char buf[300];

	if (len + 3 > sizeof(buf))
		return;
	memcpy(buf, line, len);
	buf[len] = '\r';
	buf[len + 1] = '\n';
	broadcast_fds(app->nmea_fds, MAX_TCP_CLIENTS, buf, len + 2);
}

static void close_http_client(struct http_client *c);

static void on_rtcm_frame(void *ctx, const uint8_t *frame, size_t len)
{
	struct gpsd_app *app = (struct gpsd_app *)ctx;

	for (int i = 0; i < MAX_HTTP_CLIENTS; i++) {
		struct http_client *c = &app->http[i];

		if (c->fd < 0 || !c->is_rtcm_dl || c->resp_sent < c->resp_len)
			continue;
		ssize_t w = send(c->fd, frame, len, MSG_NOSIGNAL | MSG_DONTWAIT);

		if ((w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) ||
		    (w >= 0 && (size_t)w != len))
			close_http_client(c);
	}
}

static int count_open_fds(const int *fds, int max_n)
{
	int n = 0;

	for (int i = 0; i < max_n; i++)
		if (fds[i] >= 0)
			n++;
	return n;
}

static int count_sse_clients(const struct gpsd_app *app)
{
	int n = 0;

	for (int i = 0; i < MAX_HTTP_CLIENTS; i++)
		if (app->http[i].fd >= 0 && app->http[i].is_sse)
			n++;
	return n;
}

/* ---- UART open ---- */
static void try_open_uart(struct gpsd_app *app, uint64_t now)
{
	if (app->uart_fd >= 0)
		return;
	if (app->last_open_try_ms && now < app->last_open_try_ms + 2000)
		return;
	app->last_open_try_ms = now;

	speed_t sp = app->baud == 115200 ? B115200 : app->baud == 230400 ? B230400 :
		     app->baud == 460800 ? B460800 : app->baud == 921600 ? B921600 : B0;
	if (sp == B0) {
		snprintf(app->port_state, sizeof(app->port_state), "error");
		snprintf(app->port_error, sizeof(app->port_error), "unsupported baud %ld", app->baud);
		return;
	}
	int writable = 0;
	int fd = open(app->dev_path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

	if (fd >= 0) {
		writable = 1;
	} else {
		fd = open(app->dev_path, O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) {
			snprintf(app->port_state, sizeof(app->port_state), "off");
			snprintf(app->port_error, sizeof(app->port_error),
				 "cannot open %s (%s) — enable GPS via Hub / w1700k-gps on --keep and reboot",
				 app->dev_path, strerror(errno));
			return;
		}
	}
	struct stat st;

	if (fstat(fd, &st) != 0 || (!S_ISCHR(st.st_mode) && !S_ISFIFO(st.st_mode))) {
		close(fd);
		snprintf(app->port_state, sizeof(app->port_state), "error");
		snprintf(app->port_error, sizeof(app->port_error), "%s is not a serial device or FIFO", app->dev_path);
		return;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		int e = errno;

		close(fd);
		snprintf(app->port_state, sizeof(app->port_state), e == EWOULDBLOCK ? "busy" : "error");
		if (e == EWOULDBLOCK)
			snprintf(app->port_error, sizeof(app->port_error),
				 "%s is locked by another service (stop Wi-Fi Sniffer, then start Sniffer after GPS Viewer to share GPS live)",
				 app->dev_path);
		else
			snprintf(app->port_error, sizeof(app->port_error), "flock %s: %s", app->dev_path, strerror(e));
		return;
	}
	if (isatty(fd)) {
#ifdef HAVE_SERIAL_TYPE
		struct serial_struct serial;

		if (!ioctl(fd, TIOCGSERIAL, &serial) && serial.type == PORT_UNKNOWN) {
			close(fd);
			snprintf(app->port_state, sizeof(app->port_state), "off");
			snprintf(app->port_error, sizeof(app->port_error),
				 "%s is disabled in device tree — enable GPS (w1700k-gps on --keep) and reboot",
				 app->dev_path);
			return;
		}
#endif
		struct termios tio;

		if (tcgetattr(fd, &tio) == 0) {
			cfmakeraw(&tio);
			tio.c_cflag &= ~(tcflag_t)(CSTOPB | CRTSCTS | PARENB);
			tio.c_cflag |= CLOCAL | CREAD;
			tio.c_cc[VMIN] = 1;
			tio.c_cc[VTIME] = 0;
			cfsetispeed(&tio, sp);
			cfsetospeed(&tio, sp);
			tcsetattr(fd, TCSANOW, &tio);
			tcflush(fd, TCIFLUSH);
		}
	}
	app->uart_fd = fd;
	app->uart_writable = writable;
	snprintf(app->port_state, sizeof(app->port_state), "connected");
	app->port_error[0] = '\0';

	/* Query receiver info & apply default WAAS (or configured mode) */
	pair_queue_apply_mode(app, app->st.mode, app->st.rate_ms);
	pair_queue_push(app, 21, "PAIR021");
	pair_queue_push(app, 67, "PAIR067");
	pair_queue_push(app, 865, "PAIR865,0,0");
}

/* ---- JSON Assembly ---- */
static const char *rf_status_name(const struct gnss_state *st, uint64_t now)
{
	if (st->jam_scanning)
		return "scanning";
	if (st->jam_bin_count > 0 && st->jam_peak_db >= 18.0)
		return "jamming";
	if (st->jam_bin_count > 0 && st->jam_peak_db >= 14.0)
		return "elevated";
	if (st->agc_valid && now <= st->agc_last_ms + 5000) {
		if (st->agc_lock == 0 || (st->agc_lna == 0 && st->agc_pga == 0))
			return "elevated";
		return "clean";
	}
	if (st->jam_bin_count > 0)
		return "clean";
	return "unknown";
}
static const char *fix_quality_name(int q, int dims)
{
	switch (q) {
	case 1: return dims >= 3 ? "GPS 3D" : "GPS 2D";
	case 2: return "WAAS / SBAS";
	case 4: return "RTK Fix";
	case 5: return "RTK Float";
	default: return "No Fix";
	}
}

static size_t build_full_json(struct gpsd_app *app, char *buf, size_t cap, uint64_t now)
{
	struct gnss_state *st = &app->st;
	struct sb sb;

	gnss_prune_sats(st, now);

	int sats_in_view = 0, sats_tracked = 0, sats_used = 0, max_snr = 0;
	int c_view[6] = { 0 }, c_used[6] = { 0 }; /* GP, GL, GA, GB, GQ, other */

	for (int i = 0; i < GPSD_MAX_SATS; i++) {
		if (!st->sats[i].active)
			continue;
		sats_in_view++;
		if (st->sats[i].snr > 0) {
			sats_tracked++;
			if (st->sats[i].snr > max_snr)
				max_snr = st->sats[i].snr;
		}
		if (st->sats[i].used)
			sats_used++;
		int ci = !strcmp(st->sats[i].talker, "GP") ? 0 :
			 !strcmp(st->sats[i].talker, "GL") ? 1 :
			 !strcmp(st->sats[i].talker, "GA") ? 2 :
			 (!strcmp(st->sats[i].talker, "GB") || !strcmp(st->sats[i].talker, "BD")) ? 3 :
			 !strcmp(st->sats[i].talker, "GQ") ? 4 : 5;
		c_view[ci]++;
		if (st->sats[i].used)
			c_used[ci]++;
	}
	int used_disp = st->sats_used_gga > sats_used ? st->sats_used_gga : sats_used;

	sb_init(&sb, buf, cap);
	sb_puts(&sb, "{\"state\":");
	sb_json_str(&sb, app->uart_fd >= 0 ? (st->have_fix ? "fix" : "searching") : app->port_state);
	sb_puts(&sb, ",\"port\":{\"device\":");
	sb_json_str(&sb, app->dev_path);
	sb_printf(&sb, ",\"baud\":%ld,\"state\":", app->baud);
	sb_json_str(&sb, app->port_state);
	sb_puts(&sb, ",\"error\":");
	sb_json_str(&sb, app->port_error);
	sb_printf(&sb, ",\"rx_bytes\":%llu,\"tx_bytes\":%llu,\"raw_port\":%d,\"nmea_port\":%d,"
		  "\"raw_clients\":%d,\"nmea_clients\":%d,\"sse_clients\":%d}",
		  (unsigned long long)app->uart_rx_bytes, (unsigned long long)app->uart_tx_bytes,
		  app->raw_port, app->nmea_port,
		  count_open_fds(app->raw_fds, MAX_TCP_CLIENTS),
		  count_open_fds(app->nmea_fds, MAX_TCP_CLIENTS),
		  count_sse_clients(app));

	/* Fix & position */
	sb_printf(&sb, ",\"fix\":{\"valid\":%s,\"quality\":%d,\"quality_label\":",
		  st->have_fix ? "true" : "false", st->fix_quality);
	sb_json_str(&sb, fix_quality_name(st->fix_quality, st->fix_dims));
	sb_printf(&sb, ",\"dims\":%d,\"differential\":%s,\"lat\":%.7f,\"lon\":%.7f,"
		  "\"alt_msl\":%.3f,\"geoid_sep\":%.3f,\"alt_ellip\":%.3f,"
		  "\"have_alt\":%s,\"have_geoid\":%s,\"utc_time\":",
		  st->fix_dims,
		  (st->fix_quality == 2 || st->fix_quality == 4 || st->fix_quality == 5) ? "true" : "false",
		  st->lat, st->lon, st->alt_msl, st->geoid_sep, st->alt_msl + st->geoid_sep,
		  st->have_alt ? "true" : "false", st->have_geoid ? "true" : "false");
	sb_json_str(&sb, st->utc_time);
	sb_puts(&sb, ",\"utc_date\":");
	sb_json_str(&sb, st->utc_date);
	sb_printf(&sb, ",\"have_clock_off\":%s,\"clock_off_ms\":%lld,\"age_ms\":%lld}",
		  st->have_clock_off ? "true" : "false", (long long)st->clock_off_ms,
		  st->last_fix_ms ? (long long)(now - st->last_fix_ms) : -1ll);

	/* Precision & kinematics */
	sb_printf(&sb, ",\"dop\":{\"pdop\":%.2f,\"hdop\":%.2f,\"vdop\":%.2f}", st->pdop, st->hdop, st->vdop);
	sb_printf(&sb, ",\"gst\":{\"valid\":%s,\"rms\":%.3f,\"maj\":%.3f,\"min\":%.3f,\"orient\":%.1f,"
		  "\"lat_sd\":%.3f,\"lon_sd\":%.3f,\"alt_sd\":%.3f}",
		  st->have_gst ? "true" : "false", st->gst_rms, st->gst_maj, st->gst_min, st->gst_orient,
		  st->gst_lat_sd, st->gst_lon_sd, st->gst_alt_sd);
	sb_printf(&sb, ",\"epe\":{\"valid\":%s,\"h\":%.2f,\"v\":%.2f}",
		  st->have_epe ? "true" : "false", st->epe_h, st->epe_v);
	sb_printf(&sb, ",\"kin\":{\"speed_ms\":%.3f,\"speed_kmh\":%.2f,\"speed_kn\":%.2f,"
		  "\"course_true\":%.1f,\"course_mag\":%.1f,\"have_course\":%s}",
		  st->speed_ms, st->speed_kmh, st->speed_knots, st->course_true, st->course_mag,
		  st->have_course ? "true" : "false");

	/* Hardware & mode */
	sb_puts(&sb, ",\"control\":{\"mode\":");
	sb_json_str(&sb, gps_mode_name(st->mode));
	sb_printf(&sb, ",\"rate_ms\":%d,\"pending_cmds\":%d,\"fw_version\":", st->rate_ms, app->pq_count);
	sb_json_str(&sb, st->fw_version);
	sb_puts(&sb, ",\"fw_band\":");
	sb_json_str(&sb, st->fw_band);
	sb_puts(&sb, ",\"fw_nav\":");
	sb_json_str(&sb, st->fw_nav);
	sb_printf(&sb, ",\"hw_rate_ms\":%d,\"hw_sbas\":%d,\"hw_dgps\":%d,\"hw_rtcm_mode\":%d,"
		  "\"hw_rtcm_1005\":%d,\"hw_rtcm_ephem\":%d,\"hw_baud\":%d,\"hw_aic\":%d,"
		  "\"constellations\":[%d,%d,%d,%d,%d,%d]}",
		  st->hw_rate_ms, st->hw_sbas, st->hw_dgps, st->hw_rtcm_mode,
		  st->hw_rtcm_1005, st->hw_rtcm_ephem, st->hw_baud, st->hw_aic,
		  st->constellations[0], st->constellations[1], st->constellations[2],
		  st->constellations[3], st->constellations[4], st->constellations[5]);

	/* RF Interference / AGC & Jamming Spectrum */
	int agc_avg = (st->agc_adc[0] + st->agc_adc[1] + st->agc_adc[2] + st->agc_adc[3]) / 4;
	sb_puts(&sb, ",\"rf\":{\"status\":");
	sb_json_str(&sb, rf_status_name(st, now));
	sb_printf(&sb, ",\"aic\":%d,\"agc\":{\"valid\":%s,\"tick\":%u,"
		  "\"adc\":[%d,%d,%d,%d],\"avg\":%d,\"lna\":%d,\"pga\":%d,\"lock\":%d,"
		  "\"age_ms\":%lld,\"hist\":[",
		  st->hw_aic,
		  st->agc_valid ? "true" : "false",
		  (unsigned)st->agc_tick,
		  st->agc_adc[0], st->agc_adc[1], st->agc_adc[2], st->agc_adc[3],
		  agc_avg, st->agc_lna, st->agc_pga, st->agc_lock,
		  st->agc_last_ms ? (long long)(now - st->agc_last_ms) : -1ll);
	int astart = (st->agc_hist_head - st->agc_hist_count + GPSD_AGC_HIST) % GPSD_AGC_HIST;
	for (int i = 0; i < st->agc_hist_count; i++) {
		int idx = (astart + i) % GPSD_AGC_HIST;
		if (i > 0) sb_puts(&sb, ",");
		sb_printf(&sb, "%u", (unsigned)st->agc_hist[idx]);
	}
	sb_printf(&sb, "]},\"jam\":{\"scanning\":%s,\"err\":%s,\"band\":%d,"
		  "\"start_hz\":%llu,\"step_hz\":%u,\"bw_hz\":%u,"
		  "\"sweeps_done\":%d,\"sweeps_total\":%d,"
		  "\"floor\":%u,\"peak\":%u,\"peak_mhz\":%.4f,\"peak_db\":%.2f,"
		  "\"age_ms\":%lld,\"bins\":[",
		  st->jam_scanning ? "true" : "false",
		  st->jam_err ? "true" : "false",
		  st->jam_band,
		  (unsigned long long)st->jam_start_hz,
		  (unsigned)st->jam_step_hz,
		  (unsigned)st->jam_bw_hz,
		  st->jam_sweeps_done, st->jam_sweeps_total,
		  (unsigned)st->jam_floor, (unsigned)st->jam_peak,
		  st->jam_peak_mhz, st->jam_peak_db,
		  st->jam_last_ms ? (long long)(now - st->jam_last_ms) : -1ll);
	if (st->jam_bin_count > 0) {
		for (int i = 0; i < GPSD_JAM_BINS; i++) {
			if (i > 0) sb_puts(&sb, ",");
			sb_printf(&sb, "%u", (unsigned)st->jam_bins[i]);
		}
	}
	sb_puts(&sb, "]}}");

	/* Static survey */
	double cos_lat = cos(st->survey_lat * (3.14159265358979323846 / 180.0));
	double span_n = (st->survey_lat_max - st->survey_lat_min) * 111319.5;
	double span_e = (st->survey_lon_max - st->survey_lon_min) * 111319.5 * cos_lat;

	sb_printf(&sb, ",\"survey\":{\"count\":%llu,\"lat\":%.7f,\"lon\":%.7f,\"alt\":%.3f,"
		  "\"span_n_m\":%.3f,\"span_e_m\":%.3f,\"pts\":[",
		  (unsigned long long)st->survey_count, st->survey_lat, st->survey_lon, st->survey_alt,
		  span_n, span_e);
	int sstart = (st->survey_pt_head - st->survey_pt_count + GPSD_SURVEY_PTS) % GPSD_SURVEY_PTS;

	for (int i = 0; i < st->survey_pt_count; i++) {
		int idx = (sstart + i) % GPSD_SURVEY_PTS;

		if (i > 0) sb_puts(&sb, ",");
		sb_printf(&sb, "[%.3f,%.3f]", st->survey_pts[idx].de_m, st->survey_pts[idx].dn_m);
	}
	sb_puts(&sb, "]}");

	/* RTCM3 telemetry */
	sb_printf(&sb, ",\"rtcm\":{\"frames\":%llu,\"bytes\":%llu,\"bad_crc\":%llu,\"types\":[",
		  (unsigned long long)st->rtcm_frames, (unsigned long long)st->rtcm_bytes,
		  (unsigned long long)st->rtcm_bad_crc);
	int r_em = 0;

	for (int i = 0; i < GPSD_MAX_RTCM_TYPES; i++) {
		if (!st->rtcm_types[i].used)
			continue;
		if (r_em++ > 0) sb_puts(&sb, ",");
		sb_printf(&sb, "{\"type\":%u,\"name\":", st->rtcm_types[i].msg_type);
		sb_json_str(&sb, rtcm_msg_name(st->rtcm_types[i].msg_type));
		sb_printf(&sb, ",\"count\":%llu,\"last_len\":%u}",
			  (unsigned long long)st->rtcm_types[i].count, st->rtcm_types[i].last_len);
	}
	sb_puts(&sb, "]}");

	/* Satellite summary + full list */
	sb_printf(&sb, ",\"sats_summary\":{\"used\":%d,\"tracked\":%d,\"in_view\":%d,\"max_snr\":%d,"
		  "\"by_const\":{\"GP\":[%d,%d],\"GL\":[%d,%d],\"GA\":[%d,%d],\"GB\":[%d,%d],\"GQ\":[%d,%d]}}",
		  used_disp, sats_tracked, sats_in_view, max_snr,
		  c_used[0], c_view[0], c_used[1], c_view[1], c_used[2], c_view[2],
		  c_used[3], c_view[3], c_used[4], c_view[4]);

	sb_puts(&sb, ",\"sats\":[");
	int s_em = 0;

	for (int i = 0; i < GPSD_MAX_SATS; i++) {
		if (!st->sats[i].active)
			continue;
		if (s_em++ > 0) sb_puts(&sb, ",");
		sb_puts(&sb, "{\"c\":");
		sb_json_str(&sb, st->sats[i].talker);
		sb_printf(&sb, ",\"prn\":%d,\"sig\":", st->sats[i].prn);
		sb_json_str(&sb, nmea_sig_name(st->sats[i].talker, st->sats[i].sig_id));
		sb_printf(&sb, ",\"el\":%d,\"az\":%d,\"snr\":%d,\"used\":%s}",
			  st->sats[i].elev, st->sats[i].azim, st->sats[i].snr,
			  st->sats[i].used ? "true" : "false");
	}
	sb_puts(&sb, "]");

	/* NMEA counts & raw tail */
	sb_printf(&sb, ",\"nmea\":{\"total\":%llu,\"bad\":%llu,"
		  "\"counts\":{\"GGA\":%llu,\"RMC\":%llu,\"GSA\":%llu,\"GSV\":%llu,"
		  "\"GST\":%llu,\"VTG\":%llu,\"ZDA\":%llu,\"GLL\":%llu,\"EPE\":%llu,\"PAIR\":%llu},\"tail\":[",
		  (unsigned long long)st->nmea_sentences, (unsigned long long)st->nmea_bad_csum,
		  (unsigned long long)st->cnt_gga, (unsigned long long)st->cnt_rmc,
		  (unsigned long long)st->cnt_gsa, (unsigned long long)st->cnt_gsv,
		  (unsigned long long)st->cnt_gst, (unsigned long long)st->cnt_vtg,
		  (unsigned long long)st->cnt_zda, (unsigned long long)st->cnt_gll,
		  (unsigned long long)st->cnt_epe, (unsigned long long)st->cnt_pair);
	int rstart = (st->raw_tail_head - st->raw_tail_count + GPSD_RAW_TAIL) % GPSD_RAW_TAIL;

	for (int i = 0; i < st->raw_tail_count; i++) {
		int idx = (rstart + i) % GPSD_RAW_TAIL;

		if (i > 0) sb_puts(&sb, ",");
		sb_json_str(&sb, st->raw_tail[idx]);
	}
	sb_puts(&sb, "]}}\n");
	return sb.len;
}

static void write_hub_status_file(struct gpsd_app *app, uint64_t now)
{
	if (!app->status_path[0])
		return;
	struct gnss_state *st = &app->st;
	int sats_view = 0, max_snr = 0;

	gnss_prune_sats(st, now);
	for (int i = 0; i < GPSD_MAX_SATS; i++) {
		if (!st->sats[i].active) continue;
		sats_view++;
		if (st->sats[i].snr > max_snr) max_snr = st->sats[i].snr;
	}
	char buf[768];
	struct sb sb;

	sb_init(&sb, buf, sizeof(buf));
	sb_puts(&sb, "{\"state\":");
	sb_json_str(&sb, app->uart_fd >= 0 ? (st->have_fix ? "fix" : "searching") : app->port_state);
	sb_puts(&sb, ",\"mode\":");
	sb_json_str(&sb, gps_mode_name(st->mode));
	sb_printf(&sb, ",\"fix_quality\":%d,\"fix_dims\":%d,\"differential\":%s,"
		  "\"sats_used\":%d,\"sats_in_view\":%d,\"max_snr\":%d,\"hdop\":%.2f,"
		  "\"hw_sbas\":%d,\"hw_rtcm_mode\":%d,\"hw_aic\":%d,\"rf_status\":",
		  st->fix_quality, st->fix_dims,
		  (st->fix_quality == 2 || st->fix_quality == 4 || st->fix_quality == 5) ? "true" : "false",
		  st->sats_used_gga, sats_view, max_snr, st->hdop,
		  st->hw_sbas, st->hw_rtcm_mode, st->hw_aic);
	sb_json_str(&sb, rf_status_name(st, now));
	sb_printf(&sb, ",\"rtcm_frames\":%llu,"
		  "\"raw_clients\":%d,\"nmea_clients\":%d,\"sentences\":%llu,\"error\":",
		  (unsigned long long)st->rtcm_frames,
		  count_open_fds(app->raw_fds, MAX_TCP_CLIENTS),
		  count_open_fds(app->nmea_fds, MAX_TCP_CLIENTS),
		  (unsigned long long)st->nmea_sentences);
	sb_json_str(&sb, app->port_error);
	sb_puts(&sb, "}\n");
	write_file_atomic(app->status_path, sb.buf);
}

/* ---- HTTP / SSE ---- */
static void close_http_client(struct http_client *c)
{
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	if (c->owns_resp && c->resp)
		free(c->resp);
	c->resp = NULL;
	c->resp_len = c->resp_sent = 0;
	c->owns_resp = 0;
	c->is_sse = 0;
	c->is_rtcm_dl = 0;
	c->dl_end_ms = 0;
	c->req_len = 0;
}

static void set_http_resp(struct http_client *c, int code, const char *status,
			  const char *ctype, const void *body, size_t blen)
{
	char hdr[384];
	int hlen = snprintf(hdr, sizeof(hdr),
			    "HTTP/1.1 %d %s\r\n"
			    "Content-Type: %s\r\n"
			    "Content-Length: %zu\r\n"
			    "Cache-Control: no-store\r\n"
			    "Access-Control-Allow-Origin: *\r\n"
			    "Connection: close\r\n\r\n",
			    code, status, ctype, blen);
	if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
		close_http_client(c);
		return;
	}
	char *buf = malloc((size_t)hlen + blen);

	if (!buf) {
		close_http_client(c);
		return;
	}
	memcpy(buf, hdr, (size_t)hlen);
	if (blen > 0 && body)
		memcpy(buf + hlen, body, blen);
	c->resp = buf;
	c->resp_len = (size_t)hlen + blen;
	c->resp_sent = 0;
	c->owns_resp = 1;
}

static void handle_http_request(struct gpsd_app *app, struct http_client *c, uint64_t now)
{
	char method[16] = "", path[128] = "";

	if (sscanf(c->req, "%15s %127s", method, path) != 2) {
		set_http_resp(c, 400, "Bad Request", "text/plain", "bad request\n", 12);
		return;
	}
	char *q = strchr(path, '?');
	const char *qs = "";

	if (q) {
		*q = '\0';
		qs = q + 1;
	}

	if (!strcmp(method, "OPTIONS")) {
		const char *r =
			"HTTP/1.1 204 No Content\r\n"
			"Access-Control-Allow-Origin: *\r\n"
			"Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
			"Access-Control-Allow-Headers: Content-Type\r\n"
			"Connection: close\r\n\r\n";
		char *copy = strdup(r);

		if (copy) {
			c->resp = copy;
			c->resp_len = strlen(copy);
			c->resp_sent = 0;
			c->owns_resp = 1;
		} else {
			close_http_client(c);
		}
		return;
	}
	if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
		set_http_resp(c, 200, "OK", "text/html; charset=utf-8",
			      gps_web_index_html, gps_web_index_html_len);
		return;
	}
	if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
		size_t n = build_full_json(app, app->json_buf, JSON_CAP, now);

		set_http_resp(c, 200, "OK", "application/json", app->json_buf, n);
		return;
	}
	if (!strcmp(method, "GET") && !strcmp(path, "/api/rtcm/download")) {
		long secs = 0;
		const char *sp = strstr(qs, "seconds=");

		if (sp)
			secs = strtol(sp + 8, NULL, 10);
		if (secs < 0)
			secs = 0;
		if (secs > 86400)
			secs = 86400;
		const char *hdr =
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: application/octet-stream\r\n"
			"Content-Disposition: attachment; filename=\"w1700k-gnss.rtcm3\"\r\n"
			"Cache-Control: no-store\r\n"
			"Access-Control-Allow-Origin: *\r\n"
			"Connection: close\r\n\r\n";
		char *copy = strdup(hdr);

		if (!copy) {
			close_http_client(c);
			return;
		}
		c->resp = copy;
		c->resp_len = strlen(copy);
		c->resp_sent = 0;
		c->owns_resp = 1;
		c->is_rtcm_dl = 1;
		c->dl_end_ms = secs > 0 ? (now + (uint64_t)secs * 1000ull) : 0;
		return;
	}
	if (!strcmp(method, "GET") && !strcmp(path, "/events")) {
		const char *hdr =
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: text/event-stream\r\n"
			"Cache-Control: no-cache\r\n"
			"Access-Control-Allow-Origin: *\r\n"
			"Connection: keep-alive\r\n\r\n";
		size_t n = build_full_json(app, app->json_buf, JSON_CAP, now);
		size_t hlen = strlen(hdr);
		char *buf = malloc(hlen + 6 + n + 2);

		if (!buf) {
			close_http_client(c);
			return;
		}
		memcpy(buf, hdr, hlen);
		memcpy(buf + hlen, "data: ", 6);
		memcpy(buf + hlen + 6, app->json_buf, n);
		buf[hlen + 6 + n] = '\n';
		c->resp = buf;
		c->resp_len = hlen + 6 + n + 1;
		c->resp_sent = 0;
		c->owns_resp = 1;
		c->is_sse = 1;
		return;
	}
	if (!strcmp(method, "POST") && !strcmp(path, "/api/control")) {
		const char *body = strstr(c->req, "\r\n\r\n");

		body = body ? body + 4 : "";
		char mode_s[32] = "", action[32] = "";
		int rate_ms = app->st.rate_ms;
		int changed = 0;
		enum gps_op_mode next_mode = app->st.mode;

		if (json_get_str(body, "action", action, sizeof(action))) {
			if (!strcmp(action, "reset_survey")) {
				gnss_reset_survey(&app->st);
				const char *ok = "{\"ok\":true,\"action\":\"reset_survey\"}\n";

				set_http_resp(c, 200, "OK", "application/json", ok, strlen(ok));
				return;
			}
			if (!strcmp(action, "refresh_info")) {
				pair_queue_query_info(app);
				const char *ok = "{\"ok\":true,\"action\":\"refresh_info\"}\n";

				set_http_resp(c, 200, "OK", "application/json", ok, strlen(ok));
				return;
			}
			if (!strcmp(action, "jam_scan")) {
				int band = 0;

				json_get_int(body, "band", &band);
				if (band < 0 || band > 2) {
					const char *err = "{\"ok\":false,\"error\":\"band must be 0 (GPS L1), 1 (GLO G1), or 2 (BDS B1I)\"}\n";

					set_http_resp(c, 400, "Bad Request", "application/json", err, strlen(err));
					return;
				}
				memset(app->st.jam_bins, 0, sizeof(app->st.jam_bins));
				app->st.jam_bin_count = 0;
				app->st.jam_band = band;
				app->st.jam_sweeps_done = 0;
				app->st.jam_sweeps_total = 10;
				app->st.jam_floor = 0;
				app->st.jam_peak = 0;
				app->st.jam_peak_mhz = 0.0;
				app->st.jam_peak_db = 0.0;
				app->st.jam_scanning = 1;
				app->st.jam_err = 0;
				app->st.jam_req_ms = now;
				char jcmd[32];

				app->pq_head = 0;
				app->pq_count = 0;
				app->pq_hold_until_ms = 0;
				snprintf(jcmd, sizeof(jcmd), "PAIR392,%d,1,0,2", band);
				pair_queue_push(app, 392, jcmd);
				pair_queue_tick(app, now);
				char out[128];

				snprintf(out, sizeof(out), "{\"ok\":true,\"action\":\"jam_scan\",\"band\":%d}\n", band);
				set_http_resp(c, 200, "OK", "application/json", out, strlen(out));
				return;
			}
			const char *err = "{\"ok\":false,\"error\":\"unknown action\"}\n";

			set_http_resp(c, 400, "Bad Request", "application/json", err, strlen(err));
			return;
		}
		int aic_in = -1;

		if (json_get_int(body, "aic", &aic_in)) {
			if (aic_in != 0 && aic_in != 1) {
				const char *err = "{\"ok\":false,\"error\":\"aic must be 0 or 1\"}\n";

				set_http_resp(c, 400, "Bad Request", "application/json", err, strlen(err));
				return;
			}
			char acmd[24];

			snprintf(acmd, sizeof(acmd), "PAIR074,%d", aic_in);
			pair_queue_push(app, 74, acmd);
			pair_queue_push(app, 75, "PAIR075");
			char out[96];

			snprintf(out, sizeof(out), "{\"ok\":true,\"aic\":%d}\n", aic_in);
			set_http_resp(c, 200, "OK", "application/json", out, strlen(out));
			return;
		}
		if (json_get_str(body, "mode", mode_s, sizeof(mode_s))) {
			if (gps_mode_parse(mode_s, &next_mode) != 0) {
				const char *err = "{\"ok\":false,\"error\":\"mode must be waas, standard, rtk_msm4, rtk_msm7, or rtk_base\"}\n";

				set_http_resp(c, 400, "Bad Request", "application/json", err, strlen(err));
				return;
			}
			changed = 1;
		}
		int r_in = 0;

		if (json_get_int(body, "rate_ms", &r_in)) {
			if (r_in != 100 && r_in != 200 && r_in != 500 && r_in != 1000) {
				const char *err = "{\"ok\":false,\"error\":\"rate_ms must be 100, 200, 500, or 1000\"}\n";

				set_http_resp(c, 400, "Bad Request", "application/json", err, strlen(err));
				return;
			}
			rate_ms = r_in;
			changed = 1;
		}
		if (!changed) {
			const char *err = "{\"ok\":false,\"error\":\"expected mode, rate_ms, or action\"}\n";

			set_http_resp(c, 400, "Bad Request", "application/json", err, strlen(err));
			return;
		}
		pair_queue_apply_mode(app, next_mode, rate_ms);
		write_hub_status_file(app, now);
		char out[192];

		snprintf(out, sizeof(out), "{\"ok\":true,\"mode\":\"%s\",\"rate_ms\":%d}\n",
			 gps_mode_name(app->st.mode), app->st.rate_ms);
		set_http_resp(c, 200, "OK", "application/json", out, strlen(out));
		return;
	}
	set_http_resp(c, 404, "Not Found", "text/plain", "not found\n", 10);
}

static void push_sse_all(struct gpsd_app *app, uint64_t now)
{
	if (count_sse_clients(app) <= 0)
		return;
	size_t n = build_full_json(app, app->json_buf, JSON_CAP, now);
	size_t flen = 6 + n + 1;
	char *frame = malloc(flen);

	if (!frame)
		return;
	memcpy(frame, "data: ", 6);
	memcpy(frame + 6, app->json_buf, n);
	frame[6 + n] = '\n';
	for (int i = 0; i < MAX_HTTP_CLIENTS; i++) {
		struct http_client *c = &app->http[i];

		if (c->fd < 0 || !c->is_sse || c->resp_sent < c->resp_len)
			continue;
		ssize_t w = send(c->fd, frame, flen, MSG_NOSIGNAL | MSG_DONTWAIT);

		if ((w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) ||
		    (w >= 0 && (size_t)w != flen))
			close_http_client(c);
	}
	free(frame);
}

static void usage(void)
{
	fprintf(stderr,
		"usage: w1700k-gpsd [--listen IP] [--port 57019] [--raw-port 57020] [--nmea-port 57021]\n"
		"                   [--device /dev/ttyS2] [--baud 921600]\n"
		"                   [--mode waas|standard|rtk_msm4|rtk_msm7|rtk_base] [--rate-ms 1000]\n"
		"                   [--status PATH] [--port-file PATH]\n");
}

int main(int argc, char **argv)
{
	struct gpsd_app *app = calloc(1, sizeof(*app));

	if (!app)
		return 1;
	snprintf(app->listen_ip, sizeof(app->listen_ip), "127.0.0.1");
	app->http_port = 57019;
	app->raw_port = 57020;
	app->nmea_port = 57021;
	snprintf(app->dev_path, sizeof(app->dev_path), "/dev/ttyS2");
	app->baud = 921600;
	app->uart_fd = -1;
	app->http_listen_fd = app->raw_listen_fd = app->nmea_listen_fd = -1;
	snprintf(app->port_state, sizeof(app->port_state), "starting");
	for (int i = 0; i < MAX_HTTP_CLIENTS; i++)
		app->http[i].fd = -1;
	for (int i = 0; i < MAX_TCP_CLIENTS; i++)
		app->raw_fds[i] = app->nmea_fds[i] = -1;

	gnss_init(&app->st);
	app->st.on_nmea = on_clean_nmea;
	app->st.on_ack = pair_queue_on_ack;
	app->st.on_rtcm = on_rtcm_frame;
	app->st.on_jam_done = on_jam_done;
	app->st.cb_ctx = app;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--listen") && i + 1 < argc) {
			snprintf(app->listen_ip, sizeof(app->listen_ip), "%s", argv[++i]);
		} else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
			app->http_port = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--raw-port") && i + 1 < argc) {
			app->raw_port = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--nmea-port") && i + 1 < argc) {
			app->nmea_port = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--device") && i + 1 < argc) {
			snprintf(app->dev_path, sizeof(app->dev_path), "%s", argv[++i]);
		} else if (!strcmp(argv[i], "--baud") && i + 1 < argc) {
			app->baud = strtol(argv[++i], NULL, 10);
		} else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
			if (gps_mode_parse(argv[++i], &app->st.mode) != 0) {
				usage();
				free(app);
				return 2;
			}
		} else if (!strcmp(argv[i], "--rate-ms") && i + 1 < argc) {
			int r = atoi(argv[++i]);

			if (r != 100 && r != 200 && r != 500 && r != 1000) {
				usage();
				free(app);
				return 2;
			}
			app->st.rate_ms = r;
		} else if (!strcmp(argv[i], "--status") && i + 1 < argc) {
			snprintf(app->status_path, sizeof(app->status_path), "%s", argv[++i]);
		} else if (!strcmp(argv[i], "--port-file") && i + 1 < argc) {
			snprintf(app->port_file, sizeof(app->port_file), "%s", argv[++i]);
		} else {
			usage();
			free(app);
			return 2;
		}
	}

	if (app->http_port < 0 || app->http_port > 65535 || app->raw_port < 0 || app->raw_port > 65535 ||
	    app->nmea_port < 0 || app->nmea_port > 65535) {
		usage();
		free(app);
		return 2;
	}

	app->json_buf = malloc(JSON_CAP);
	if (!app->json_buf) {
		free(app);
		return 1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	app->http_listen_fd = tcp_listen(app->listen_ip, app->http_port, &app->bound_http_port);
	if (app->http_listen_fd < 0 && errno != EADDRNOTAVAIL) {
		fprintf(stderr, "w1700k-gpsd: cannot bind HTTP %s:%d: %s\n",
			app->listen_ip, app->http_port, strerror(errno));
		free(app->json_buf);
		free(app);
		return 1;
	}
	uint64_t last_bind_ms = now_ms();
	if (app->raw_port > 0)
		app->raw_listen_fd = tcp_listen(app->listen_ip, app->raw_port, NULL);
	if (app->nmea_port > 0)
		app->nmea_listen_fd = tcp_listen("127.0.0.1", app->nmea_port, NULL);

	if (app->http_listen_fd >= 0 && app->port_file[0]) {
		char pbuf[32];

		snprintf(pbuf, sizeof(pbuf), "%d\n", app->bound_http_port);
		write_file_atomic(app->port_file, pbuf);
	}

	try_open_uart(app, now_ms());
	write_hub_status_file(app, now_ms());

	while (!g_stop) {
		uint64_t now = now_ms();

		if (now - last_bind_ms >= 1000u) {
			last_bind_ms = now;
			if (app->http_listen_fd < 0) {
				app->http_listen_fd = tcp_listen(app->listen_ip, app->http_port, &app->bound_http_port);
				if (app->http_listen_fd >= 0 && app->port_file[0]) {
					char pbuf[32];
					snprintf(pbuf, sizeof(pbuf), "%d\n", app->bound_http_port);
					write_file_atomic(app->port_file, pbuf);
				}
			}
			if (app->raw_port > 0 && app->raw_listen_fd < 0)
				app->raw_listen_fd = tcp_listen(app->listen_ip, app->raw_port, NULL);
			if (app->nmea_port > 0 && app->nmea_listen_fd < 0)
				app->nmea_listen_fd = tcp_listen("127.0.0.1", app->nmea_port, NULL);
		}
		for (int i = 0; i < MAX_HTTP_CLIENTS; i++) {
			if (app->http[i].fd >= 0 && !app->http[i].is_sse && !app->http[i].is_rtcm_dl &&
			    now - app->http[i].last_ms > 5000u)
				close_http_client(&app->http[i]);
		}
		try_open_uart(app, now);
		pair_queue_tick(app, now);

		struct pollfd pfds[4 + MAX_HTTP_CLIENTS];
		int pmap[4 + MAX_HTTP_CLIENTS];
		int nfds = 0;

		if (app->uart_fd >= 0) {
			pfds[nfds] = (struct pollfd){ .fd = app->uart_fd, .events = POLLIN };
			pmap[nfds++] = -1;
		}
		if (app->http_listen_fd >= 0) {
			pfds[nfds] = (struct pollfd){ .fd = app->http_listen_fd, .events = POLLIN };
			pmap[nfds++] = -2;
		}
		if (app->raw_listen_fd >= 0) {
			pfds[nfds] = (struct pollfd){ .fd = app->raw_listen_fd, .events = POLLIN };
			pmap[nfds++] = -3;
		}
		if (app->nmea_listen_fd >= 0) {
			pfds[nfds] = (struct pollfd){ .fd = app->nmea_listen_fd, .events = POLLIN };
			pmap[nfds++] = -4;
		}
		for (int i = 0; i < MAX_HTTP_CLIENTS; i++) {
			if (app->http[i].fd < 0)
				continue;
			short ev = 0;

			if (app->http[i].resp_sent < app->http[i].resp_len)
				ev |= POLLOUT;
			else if (!app->http[i].is_sse)
				ev |= POLLIN;
			else
				ev |= POLLIN; /* detect SSE client disconnect */
			pfds[nfds] = (struct pollfd){ .fd = app->http[i].fd, .events = ev };
			pmap[nfds++] = i;
		}

		int pr = poll(pfds, (nfds_t)nfds, 120);

		now = now_ms();
		if (pr > 0) {
			for (int k = 0; k < nfds; k++) {
				if (!pfds[k].revents)
					continue;
				int tag = pmap[k];

				if (tag == -1) {
					uint8_t buf[2048];
					ssize_t n = read(app->uart_fd, buf, sizeof(buf));

					if (n > 0) {
						app->uart_rx_bytes += (uint64_t)n;
						broadcast_fds(app->raw_fds, MAX_TCP_CLIENTS, buf, (size_t)n);
						gnss_feed(&app->st, buf, (size_t)n, now);
					} else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
						close(app->uart_fd);
						app->uart_fd = -1;
						snprintf(app->port_state, sizeof(app->port_state), "disconnected");
					}
				} else if (tag == -2) {
					int cfd = accept4(app->http_listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

					if (cfd >= 0) {
						int placed = 0;

						for (int i = 0; i < MAX_HTTP_CLIENTS; i++) {
							if (app->http[i].fd < 0) {
								app->http[i].fd = cfd;
								app->http[i].last_ms = now;
								placed = 1;
								break;
							}
						}
						if (!placed)
							close(cfd);
					}
				} else if (tag == -3 || tag == -4) {
					int lfd = (tag == -3) ? app->raw_listen_fd : app->nmea_listen_fd;
					int *arr = (tag == -3) ? app->raw_fds : app->nmea_fds;
					int cfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

					if (cfd >= 0) {
						int one = 1;
						int placed = 0;

						setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
						for (int i = 0; i < MAX_TCP_CLIENTS; i++) {
							if (arr[i] < 0) {
								arr[i] = cfd;
								placed = 1;
								break;
							}
						}
						if (!placed)
							close(cfd);
					}
				} else if (tag >= 0) {
					struct http_client *c = &app->http[tag];

					if (pfds[k].revents & (POLLERR | POLLHUP)) {
						close_http_client(c);
						continue;
					}
					if ((pfds[k].revents & POLLIN) && (c->is_sse || c->is_rtcm_dl)) {
						char tmp[64];
						ssize_t n = recv(c->fd, tmp, sizeof(tmp), 0);

						if (n <= 0) {
							close_http_client(c);
							continue;
						}
					} else if ((pfds[k].revents & POLLIN) && c->resp_len == 0) {
						ssize_t n = recv(c->fd, c->req + c->req_len,
								 sizeof(c->req) - 1 - c->req_len, 0);
						if (n <= 0) {
							close_http_client(c);
							continue;
						}
						c->req_len += (size_t)n;
						c->req[c->req_len] = '\0';
						c->last_ms = now;
						const char *hdr_end = strstr(c->req, "\r\n\r\n");

						if (hdr_end) {
							size_t cl = 0;
							const char *clp = strcasestr(c->req, "\r\nContent-Length:");

							if (clp && clp < hdr_end)
								cl = (size_t)strtoul(clp + 17, NULL, 10);
							size_t have_body = c->req_len - (size_t)(hdr_end + 4 - c->req);

							if (have_body >= cl || c->req_len + 1 >= sizeof(c->req))
								handle_http_request(app, c, now);
						}
					}
					if ((pfds[k].revents & POLLOUT) && c->resp_sent < c->resp_len) {
						ssize_t n = send(c->fd, c->resp + c->resp_sent,
								 c->resp_len - c->resp_sent, MSG_NOSIGNAL);
						if (n < 0) {
							if (errno != EAGAIN && errno != EINTR)
								close_http_client(c);
						} else {
							c->resp_sent += (size_t)n;
							if (c->resp_sent >= c->resp_len) {
								if (c->is_sse || c->is_rtcm_dl) {
									if (c->owns_resp)
										free(c->resp);
									c->resp = NULL;
									c->resp_len = c->resp_sent = 0;
									c->owns_resp = 0;
								} else {
									close_http_client(c);
								}
							}
						}
					}
				}
			}
		}

		for (int i = 0; i < MAX_HTTP_CLIENTS; i++) {
			struct http_client *c = &app->http[i];

			if (c->fd >= 0 && c->is_rtcm_dl && c->dl_end_ms > 0 && now >= c->dl_end_ms)
				close_http_client(c);
		}

		if (app->st.jam_scanning && app->st.jam_req_ms > 0 && now > app->st.jam_req_ms + 25000) {
			int had_sweeps = app->st.jam_sweeps_done > 0;
			app->st.jam_scanning = 0;
			app->st.jam_err = !had_sweeps;
			if (had_sweeps)
				pair_queue_exit_jam_scan(app, now);
		}
		if (now >= app->last_sse_ms + 500) {
			app->last_sse_ms = now;
			push_sse_all(app, now);
		}
		if (now >= app->last_status_ms + 1000) {
			app->last_status_ms = now;
			write_hub_status_file(app, now);
		}
	}

	/* Cleanly turn off RTCM3 raw output and restore WAAS ON on exit! */
	pair_restore_safe_on_exit(app);

	if (app->uart_fd >= 0) close(app->uart_fd);
	if (app->http_listen_fd >= 0) close(app->http_listen_fd);
	if (app->raw_listen_fd >= 0) close(app->raw_listen_fd);
	if (app->nmea_listen_fd >= 0) close(app->nmea_listen_fd);
	for (int i = 0; i < MAX_HTTP_CLIENTS; i++) close_http_client(&app->http[i]);
	for (int i = 0; i < MAX_TCP_CLIENTS; i++) {
		if (app->raw_fds[i] >= 0) close(app->raw_fds[i]);
		if (app->nmea_fds[i] >= 0) close(app->nmea_fds[i]);
	}
	free(app->json_buf);
	free(app);
	return 0;
}
