// SPDX-License-Identifier: MIT
/*
 * w1700k-hubd [--listen ADDRESS] [--port N] [--state FILE] [--status FILE] [--port-file FILE]
 *             [--sniffer-script PATH] [--sniffer-run DIR] [--sniffer-port N]
 *             [--elrs-script PATH]    [--elrs-run DIR]    [--elrs-port N]
 *             [--esb-script PATH]     [--esb-run DIR]     [--esb-pcap-port N] [--esb-http-port N]
 *             [--droneid-script PATH] [--droneid-run DIR] [--droneid-port N]
 *             [--sdr-script PATH]     [--sdr-run DIR]     [--sdr-port N]
 *
 * Lightweight single-thread poll() HTTP/1.1 control hub for the W1700K SDR unit.
 * Never opens /dev/w1700k-sdr: stays running permanently so the operator can launch/stop
 * any of the four on-unit sniffers (802.11 Wi-Fi, ExpressLRS, nRF24/ESB, DJI DroneID)
 * or the Wideband SDR UDP IQ stream (w1700k-sdr / mt7996-stream), inspect live status,
 * and jump straight into each daemon's Web SPA.
 *
 * Control scripts execute asynchronously inside the poll() loop (with process-group
 * isolation and bounded timeouts) so GET / and GET /api/services stay responsive and
 * SIGTERM shuts down cleanly at all times.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern const unsigned char hub_web_index_html[];
extern const size_t hub_web_index_html_len;

#define HTTP_CLIENTS_MAX 32
#define TICK_MS 50
#define REBIND_MS 1000
#define REQ_TIMEOUT_MS 5000
#define RESP_TIMEOUT_MS 15000
#define REQ_BUF_MAX 4096
#define SVC_JSON_MAX 131072
#define RESP_BUF_MAX 524288
#define SCRIPT_TIMEOUT_MS 35000
#define CPU_SAMPLE_MS 5000
#define CPU_INIT_MS 1000
#define MAX_CPUS 16
#define NUM_SERVICES 10

enum svc_idx {
	SVC_SNIFFER = 0,
	SVC_SIGWATCH = 1,
	SVC_GPSVIEW = 2,
	SVC_SPECTRUM = 3,
	SVC_ELRS = 4,
	SVC_ESB = 5,
	SVC_ESB_VIDEO = 6,
	SVC_DRONEID = 7,
	SVC_SDR = 8,
	SVC_TX = 9
};

struct service_cfg {
	const char *id;
	const char *name;
	const char *daemon;
	const char *description;
	const char *script;
	const char *run_dir;
	int spa_port;		/* 0 if daemon has no on-unit web SPA */
	int pcap_port;		/* PCAP-over-IP port (or UDP IQ port for SDR) */
};

struct hub_cfg {
	const char *listen;
	int port;
	const char *state_file;
	const char *status_file;
	const char *port_file;
	const char *gps_script;
	const char *efr32_script;
	struct service_cfg svcs[NUM_SERVICES];
};

enum client_mode {
	CLI_REQ = 0,
	CLI_WAIT_ACTION,
	CLI_RESP
};

struct http_client {
	int fd;
	enum client_mode mode;
	char req[REQ_BUF_MAX];
	size_t req_len;
	uint64_t mode_start_ms;
	uint8_t *resp_heap;
	const uint8_t *resp_ptr;
	size_t resp_len, resp_sent;
};

/* Non-blocking child-script job driven by the main poll() loop. */
struct action_job {
	int active;
	int client_idx;
	int is_all;
	int is_gps;
	int is_efr32;		/* 1 when running w1700k-efr32 on|off [--keep] */
	int svc_idx;		/* single service index, or current index in all-stop */
	const char *cmd;	/* "start", "stop", "on", or "off" */
	const char *arg2;	/* optional second arg (e.g. "--keep" for w1700k-gps) */
	pid_t pid;
	int pipe_fd;
	uint64_t step_deadline_ms;
	int any_fail;
	char step_out[1024];
	size_t step_used;
	char agg_out[1024];
	size_t agg_used;
};

struct gps_hw_state {
	int available;
	int valid;
	uint64_t last_sample_ms;
	char gps[16];
	char start[16];
	char port[16];
};

struct cpu_ticks {
	uint64_t total;
	uint64_t idle;
};

struct cpu_meter {
	int have_prev;
	int ready;
	int ncpus;
	uint64_t last_sample_ms;
	struct cpu_ticks prev_all;
	struct cpu_ticks prev_core[MAX_CPUS];
	double total_pct;
	double core_pct[MAX_CPUS];
	double load1;
	int have_load;
};

struct hub_server {
	struct hub_cfg cfg;
	struct sockaddr_in addr;
	int listener;
	int bound_port;
	struct http_client clients[HTTP_CLIENTS_MAX];
	struct action_job job;
	struct cpu_meter cpu;
	struct gps_hw_state gps_hw;
	struct gps_hw_state efr32_hw;
	uint64_t requests;
	char *radio_buf;
	char *svc_buf;
	char *resp_buf;
};

struct sb {
	char *buf;
	size_t cap;
	size_t len;
	int truncated;
};

static volatile sig_atomic_t stopping;

static void on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
}

static void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("w1700k-hubd: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

/* ---- overflow-safe string builder ------------------------------------------------------------ */

static void sb_init(struct sb *sb, char *buf, size_t cap)
{
	sb->buf = buf;
	sb->cap = cap;
	sb->len = 0;
	sb->truncated = 0;
	if (cap > 0)
		buf[0] = '\0';
}

static void sb_puts(struct sb *sb, const char *s)
{
	if (!s || sb->cap == 0)
		return;
	while (*s) {
		if (sb->len + 1 >= sb->cap) {
			sb->truncated = 1;
			break;
		}
		sb->buf[sb->len++] = *s++;
	}
	sb->buf[sb->len] = '\0';
}

static void sb_printf(struct sb *sb, const char *fmt, ...)
{
	va_list ap;

	if (sb->cap == 0 || sb->len + 1 >= sb->cap) {
		sb->truncated = 1;
		return;
	}
	va_start(ap, fmt);
	int r = vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
	va_end(ap);
	if (r < 0) {
		sb->truncated = 1;
		return;
	}
	if ((size_t)r >= sb->cap - sb->len) {
		sb->len = sb->cap - 1;
		sb->buf[sb->len] = '\0';
		sb->truncated = 1;
	} else {
		sb->len += (size_t)r;
	}
}

static void sb_put_json_str(struct sb *sb, const char *s)
{
	sb_puts(sb, "\"");
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		if (*p == '"' || *p == '\\')
			sb_printf(sb, "\\%c", (char)*p);
		else if (*p == '\n')
			sb_puts(sb, "\\n");
		else if (*p == '\r')
			sb_puts(sb, "\\r");
		else if (*p == '\t')
			sb_puts(sb, "\\t");
		else if (*p < 0x20 || *p == 0x7f)
			sb_printf(sb, "\\u%04x", (unsigned)*p);
		else if (sb->len + 1 < sb->cap) {
			sb->buf[sb->len++] = (char)*p;
			sb->buf[sb->len] = '\0';
		} else {
			sb->truncated = 1;
		}
	}
	sb_puts(sb, "\"");
}

/* ---- top-level JSON extractor (string/depth aware) ------------------------------------------- */

static const char *json_find_val(const char *body, const char *key)
{
	if (!body || !key)
		return NULL;
	size_t klen = strlen(key);
	const char *p = body;

	while (*p && isspace((unsigned char)*p))
		p++;
	if (*p != '{')
		return NULL;
	int depth = 0;

	while (*p) {
		if (*p == '"') {
			const char *s = p + 1;
			const char *e = s;

			while (*e && *e != '"') {
				if (*e == '\\' && e[1])
					e += 2;
				else
					e++;
			}
			if (*e != '"')
				return NULL;
			const char *after = e + 1;

			while (*after && isspace((unsigned char)*after))
				after++;
			if (depth == 1 && *after == ':' && (size_t)(e - s) == klen && memcmp(s, key, klen) == 0) {
				after++;
				while (*after && isspace((unsigned char)*after))
					after++;
				return after;
			}
			p = e + 1;
			continue;
		}
		if (*p == '{' || *p == '[')
			depth++;
		else if (*p == '}' || *p == ']') {
			depth--;
			if (depth <= 0)
				break;
		}
		p++;
	}
	return NULL;
}

static int json_get_str(const char *body, const char *key, char *out, size_t cap)
{
	const char *p = json_find_val(body, key);

	if (!p || *p != '"' || cap == 0)
		return 0;
	p++;
	size_t i = 0;

	while (*p && *p != '"' && i + 1 < cap) {
		if (*p == '\\')
			return 0;	/* disallow escapes in strict enum/identifier fields */
		out[i++] = *p++;
	}
	out[i] = '\0';
	return *p == '"';
}

static int json_get_i64(const char *body, const char *key, int64_t *out)
{
	const char *p = json_find_val(body, key);

	if (!p)
		return 0;
	if (*p == 'n')
		return 0;	/* null */
	if (*p != '-' && !isdigit((unsigned char)*p))
		return 0;
	char *end = NULL;

	errno = 0;
	long long v = strtoll(p, &end, 10);

	if (end == p || errno == ERANGE)
		return 0;
	if (*end && !isspace((unsigned char)*end) && *end != ',' && *end != '}')
		return 0;
	*out = (int64_t)v;
	return 1;
}

static int json_get_bool(const char *body, const char *key, int *out)
{
	const char *p = json_find_val(body, key);

	if (!p)
		return 0;
	if (!strncmp(p, "true", 4) && (!p[4] || isspace((unsigned char)p[4]) || p[4] == ',' || p[4] == '}')) {
		*out = 1;
		return 1;
	}
	if (!strncmp(p, "false", 5) && (!p[5] || isspace((unsigned char)p[5]) || p[5] == ',' || p[5] == '}')) {
		*out = 0;
		return 1;
	}
	return 0;
}

/* Query `w1700k-gps status` or `w1700k-efr32 status` (cached 5s, forced after control actions). */
static void hw_switch_poll(const char *script, const char *key_prefix, struct gps_hw_state *g, int force)
{
	uint64_t now = now_ms();
	size_t klen = strlen(key_prefix);

	if (!script || access(script, X_OK) != 0) {
		g->available = 0;
		g->valid = 0;
		return;
	}
	if (!force && g->valid && now - g->last_sample_ms < 5000u)
		return;

	g->last_sample_ms = now;
	g->available = 1;

	int pfd[2];

	if (pipe2(pfd, O_CLOEXEC) != 0)
		return;
	pid_t pid = fork();

	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return;
	}
	if (pid == 0) {
		int dn = open("/dev/null", O_RDONLY);

		if (dn >= 0) {
			if (dn != STDIN_FILENO) {
				dup2(dn, STDIN_FILENO);
				close(dn);
			}
		}
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		char *argv[3] = { (char *)script, "status", NULL };

		execv(script, argv);
		_exit(127);
	}
	close(pfd[1]);
	char buf[256];
	size_t used = 0;

	while (used + 1 < sizeof(buf)) {
		ssize_t n = read(pfd[0], buf + used, sizeof(buf) - 1 - used);

		if (n <= 0)
			break;
		used += (size_t)n;
	}
	buf[used] = '\0';
	close(pfd[0]);
	int st = 0;

	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		g->available = 0;
		g->valid = 0;
		return;
	}
	snprintf(g->gps, sizeof(g->gps), "off");
	snprintf(g->start, sizeof(g->start), "off");
	snprintf(g->port, sizeof(g->port), "off");
	char *save = NULL;

	for (char *tok = strtok_r(buf, " \t\r\n", &save); tok; tok = strtok_r(NULL, " \t\r\n", &save)) {
		if (!strncmp(tok, key_prefix, klen))
			snprintf(g->gps, sizeof(g->gps), "%s", tok + klen);
		else if (!strncmp(tok, "start=", 6))
			snprintf(g->start, sizeof(g->start), "%s", tok + 6);
		else if (!strncmp(tok, "port=", 5))
			snprintf(g->port, sizeof(g->port), "%s", tok + 5);
	}
	g->valid = 1;
}

static void gps_hw_poll(struct hub_server *h, int force)
{
	hw_switch_poll(h->cfg.gps_script, "gps=", &h->gps_hw, force);
}

static void efr32_hw_poll(struct hub_server *h, int force)
{
	hw_switch_poll(h->cfg.efr32_script, "efr32=", &h->efr32_hw, force);
}

/* ---- /proc scanner (skipping zombies), JSON reader, atomic file writer ----------------------- */

static int pid_is_zombie(long pid)
{
	char path[64], buf[512];
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
	f = fopen(path, "r");
	if (!f)
		return 1;
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);

	fclose(f);
	buf[n] = '\0';
	const char *rp = strrchr(buf, ')');

	if (!rp || rp[1] != ' ' || !rp[2])
		return 1;
	return rp[2] == 'Z' || rp[2] == 'X' || rp[2] == 'x';
}

/* Scan /proc once and populate `out_running[0..count-1]` for each daemon basename in `names`. */
static void scan_running_procs(const char *const *names, int count, int *out_running)
{
	for (int i = 0; i < count; i++)
		out_running[i] = 0;
	DIR *dir = opendir("/proc");

	if (!dir)
		return;
	pid_t self = getpid();
	struct dirent *de;
	int remaining = count;

	while (remaining > 0 && (de = readdir(dir)) != NULL) {
		if (!isdigit((unsigned char)de->d_name[0]))
			continue;
		char *end = NULL;
		long pid = strtol(de->d_name, &end, 10);

		if (!end || *end != '\0' || pid <= 0 || (pid_t)pid == self)
			continue;
		char path[PATH_MAX], comm[64] = "", cmd[256] = "";
		const char *cmd_base = NULL;
		size_t comm_len = 0;
		FILE *f;

		snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
		f = fopen(path, "r");
		if (f) {
			if (fgets(comm, sizeof(comm), f)) {
				comm_len = strlen(comm);
				while (comm_len > 0 && (comm[comm_len - 1] == '\n' || comm[comm_len - 1] == '\r'))
					comm[--comm_len] = '\0';
			}
			fclose(f);
		}
		int need_cmdline = 0;

		for (int i = 0; i < count; i++) {
			if (out_running[i])
				continue;
			if (comm_len > 0 && strcmp(comm, names[i]) == 0)
				continue;
			if (comm_len == 0 || comm_len >= 15 || strncmp(comm, "qemu-", 5) == 0)
				need_cmdline = 1;
		}
		if (need_cmdline) {
			snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
			f = fopen(path, "rb");
			if (f) {
				size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);

				fclose(f);
				if (n > 0) {
					cmd[n] = '\0';
					const char *sl = strrchr(cmd, '/');

					cmd_base = sl ? sl + 1 : cmd;
				}
			}
		}
		int zchecked = 0, dead = 0;

		for (int i = 0; i < count; i++) {
			if (out_running[i])
				continue;
			if ((comm_len > 0 && strcmp(comm, names[i]) == 0) ||
			    (cmd_base && strcmp(cmd_base, names[i]) == 0)) {
				if (!zchecked) {
					dead = pid_is_zombie(pid);
					zchecked = 1;
				}
				if (!dead) {
					out_running[i] = 1;
					remaining--;
				}
			}
		}
	}
	closedir(dir);
}

/* Minimal structural JSON balance/string verifier so untrusted or truncated files can never
 * break /api/services JSON framing. Returns 1 if `buf[0..n-1]` is a balanced JSON object. */
static int json_object_balanced(const char *buf, size_t n)
{
	if (n < 2 || buf[0] != '{' || buf[n - 1] != '}')
		return 0;
	int depth = 0, in_str = 0, esc = 0;

	for (size_t i = 0; i < n; i++) {
		unsigned char ch = (unsigned char)buf[i];

		if (ch == 0)
			return 0;
		if (in_str) {
			if (esc)
				esc = 0;
			else if (ch == '\\')
				esc = 1;
			else if (ch == '"')
				in_str = 0;
			else if (ch < 0x20)
				return 0;
			continue;
		}
		if (ch == '"') {
			in_str = 1;
		} else if (ch == '{' || ch == '[') {
			depth++;
		} else if (ch == '}' || ch == ']') {
			depth--;
			if (depth < 0)
				return 0;
			if (depth == 0 && i + 1 != n)
				return 0;
		}
	}
	return depth == 0 && !in_str;
}

/* Read a complete JSON object file into `buf` (trimmed). Rejects truncated or malformed files. */
static int read_json_object_file(const char *path, char *buf, size_t cap)
{
	if (!path || cap < 4)
		return 0;
	FILE *f = fopen(path, "rb");

	if (!f)
		return 0;
	size_t n = fread(buf, 1, cap - 1, f);
	int extra = fgetc(f);
	int io_err = ferror(f);

	fclose(f);
	if (io_err || extra != EOF)
		return 0;	/* truncated or read error */
	if (memchr(buf, '\0', n) != NULL)
		return 0;	/* embedded NUL */
	buf[n] = '\0';
	while (n > 0 && isspace((unsigned char)buf[n - 1]))
		buf[--n] = '\0';
	size_t lead = 0;

	while (lead < n && isspace((unsigned char)buf[lead]))
		lead++;
	if (lead > 0) {
		n -= lead;
		memmove(buf, buf + lead, n + 1);
	}
	return json_object_balanced(buf, n);
}

static int file_exists(const char *dir, const char *name)
{
	char path[PATH_MAX];
	struct stat st;

	if (!dir || !name)
		return 0;
	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path))
		return 0;
	return stat(path, &st) == 0;
}

static int write_file_atomic(const char *path, const char *text)
{
	char tmp[PATH_MAX];
	FILE *f;
	int n;

	if (!path)
		return -1;
	n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	if (n < 0 || (size_t)n >= sizeof(tmp))
		return -1;
	f = fopen(tmp, "w");
	if (!f)
		return -1;
	int err = (fputs(text, f) == EOF) || ferror(f);
	int cerr = fclose(f);

	if (err || cerr != 0) {
		unlink(tmp);
		return -1;
	}
	return rename(tmp, path) == 0 ? 0 : -1;
}

static void write_hub_status(struct hub_server *h)
{
	if (!h->cfg.status_file)
		return;
	char sbuf[192];

	if (h->listener >= 0) {
		snprintf(sbuf, sizeof(sbuf), "{\"state\":\"listening\",\"listen\":\"%s:%d\"}\n",
			 h->cfg.listen, h->bound_port);
	} else {
		snprintf(sbuf, sizeof(sbuf), "{\"state\":\"binding\",\"listen\":\"%s:%d\"}\n",
			 h->cfg.listen, h->cfg.port);
	}
	write_file_atomic(h->cfg.status_file, sbuf);
}

/* ---- HTTP response helpers ------------------------------------------------------------------- */

static void close_client(struct hub_server *h, int idx)
{
	struct http_client *c = &h->clients[idx];

	if (h->job.active && h->job.client_idx == idx)
		h->job.client_idx = -1;
	free(c->resp_heap);
	c->resp_heap = NULL;
	close(c->fd);
	c->fd = -1;
}

static void set_response(struct http_client *c, int status, const char *status_text,
			 const char *ctype, const uint8_t *body, size_t body_len)
{
	char hdr[512];
	int hlen = snprintf(hdr, sizeof(hdr),
			    "HTTP/1.1 %d %s\r\n"
			    "Content-Type: %s\r\n"
			    "Content-Length: %zu\r\n"
			    "Cache-Control: no-cache\r\n"
			    "Access-Control-Allow-Origin: *\r\n"
			    "Connection: close\r\n\r\n",
			    status, status_text, ctype, body_len);

	if (hlen < 0 || (size_t)hlen >= sizeof(hdr)) {
		c->resp_ptr = NULL;
		c->resp_len = 0;
		c->mode = CLI_RESP;
		c->mode_start_ms = now_ms();
		return;
	}
	uint8_t *buf = malloc((size_t)hlen + body_len);

	if (!buf) {
		c->resp_ptr = NULL;
		c->resp_len = 0;
		c->mode = CLI_RESP;
		c->mode_start_ms = now_ms();
		return;
	}
	memcpy(buf, hdr, (size_t)hlen);
	if (body_len > 0)
		memcpy(buf + hlen, body, body_len);
	free(c->resp_heap);
	c->resp_heap = buf;
	c->resp_ptr = buf;
	c->resp_len = (size_t)hlen + body_len;
	c->resp_sent = 0;
	c->mode = CLI_RESP;
	c->mode_start_ms = now_ms();
}

/* ---- Async fork/execv control script state machine ------------------------------------------- */

static void job_append_agg(struct action_job *j, const char *svc_id, const char *msg)
{
	struct sb sb;

	sb.buf = j->agg_out;
	sb.cap = sizeof(j->agg_out);
	sb.len = j->agg_used;
	sb.truncated = 0;
	if (sb.len > 0)
		sb_puts(&sb, "; ");
	sb_printf(&sb, "%s: %s", svc_id, (msg && msg[0]) ? msg : "failed");
	j->agg_used = sb.len;
}

static void job_finish(struct hub_server *h)
{
	struct action_job *j = &h->job;
	int cidx = j->client_idx;

	j->active = 0;
	if (cidx < 0 || cidx >= HTTP_CLIENTS_MAX || h->clients[cidx].fd < 0)
		return;

	char resp[8192];
	struct sb sb;
	int rc = j->any_fail;
	const char *svc_name = j->is_gps ? "gps" : (j->is_efr32 ? "efr32" : (j->is_all ? "all" : h->cfg.svcs[j->svc_idx].id));
	const char *out_text = j->is_all ? j->agg_out : j->step_out;

	if (j->is_gps)
		gps_hw_poll(h, 1);
	else if (j->is_efr32)
		efr32_hw_poll(h, 1);

	sb_init(&sb, resp, sizeof(resp));
	sb_printf(&sb, "{\"ok\":%s,\"service\":", rc == 0 ? "true" : "false");
	sb_put_json_str(&sb, svc_name);
	sb_puts(&sb, ",\"action\":");
	sb_put_json_str(&sb, j->cmd);
	sb_printf(&sb, ",\"exit_code\":%d,\"output\":", rc);
	sb_put_json_str(&sb, out_text);
	sb_puts(&sb, "}\n");
	if (sb.truncated) {
		sb_init(&sb, resp, sizeof(resp));
		sb_printf(&sb, "{\"ok\":%s,\"service\":\"%s\",\"action\":\"%s\",\"exit_code\":%d,\"output\":\"(output truncated)\"}\n",
			  rc == 0 ? "true" : "false", svc_name, j->cmd, rc);
	}
	set_response(&h->clients[cidx], rc == 0 ? 200 : 500,
		     rc == 0 ? "OK" : "Internal Server Error",
		     "application/json", (const uint8_t *)sb.buf, sb.len);
}

static int job_spawn_step(struct hub_server *h)
{
	struct action_job *j = &h->job;

	j->step_out[0] = '\0';
	j->step_used = 0;
	j->pid = -1;
	j->pipe_fd = -1;

	while (j->is_all && j->svc_idx < NUM_SERVICES &&
	       access(h->cfg.svcs[j->svc_idx].script, X_OK) != 0)
		j->svc_idx++;
	if (j->is_all && j->svc_idx >= NUM_SERVICES) {
		job_finish(h);
		return 0;
	}

	const char *script = j->is_gps ? h->cfg.gps_script : (j->is_efr32 ? h->cfg.efr32_script : h->cfg.svcs[j->svc_idx].script);

	if (!script || access(script, X_OK) != 0) {
		snprintf(j->step_out, sizeof(j->step_out), "%s: %s", script ? script : "(null)", strerror(errno));
		j->any_fail = -1;
		if (j->is_all) {
			job_append_agg(j, h->cfg.svcs[j->svc_idx].id, j->step_out);
			j->svc_idx++;
			return job_spawn_step(h);
		}
		job_finish(h);
		return 0;
	}

	int pfd[2];

	if (pipe2(pfd, O_CLOEXEC) != 0) {
		snprintf(j->step_out, sizeof(j->step_out), "pipe: %s", strerror(errno));
		j->any_fail = -1;
		job_finish(h);
		return 0;
	}

	pid_t pid = fork();

	if (pid < 0) {
		int e = errno;

		close(pfd[0]);
		close(pfd[1]);
		snprintf(j->step_out, sizeof(j->step_out), "fork: %s", strerror(e));
		j->any_fail = -1;
		job_finish(h);
		return 0;
	}
	if (pid == 0) {
		setpgid(0, 0);
		signal(SIGPIPE, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		int devnull = open("/dev/null", O_RDONLY);

		if (devnull >= 0) {
			if (devnull != STDIN_FILENO) {
				dup2(devnull, STDIN_FILENO);
				close(devnull);
			}
		}
		if (pfd[1] != STDOUT_FILENO)
			dup2(pfd[1], STDOUT_FILENO);
		if (pfd[1] != STDERR_FILENO)
			dup2(pfd[1], STDERR_FILENO);
		if (pfd[0] > 2)
			close(pfd[0]);
		if (pfd[1] > 2)
			close(pfd[1]);
		char *argv[4] = { (char *)script, (char *)j->cmd, (char *)j->arg2, NULL };

		execv(script, argv);
		_exit(127);
	}
	(void)setpgid(pid, pid);
	close(pfd[1]);
	int fl = fcntl(pfd[0], F_GETFL, 0);

	if (fl >= 0)
		fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
	j->pid = pid;
	j->pipe_fd = pfd[0];
	j->step_deadline_ms = now_ms() + SCRIPT_TIMEOUT_MS;
	return 1;
}

static void job_drain_pipe(struct action_job *j)
{
	if (j->pipe_fd < 0)
		return;
	for (;;) {
		char tmp[256];
		ssize_t n = read(j->pipe_fd, tmp, sizeof(tmp));

		if (n > 0) {
			size_t room = sizeof(j->step_out) - 1 - j->step_used;
			size_t take = (size_t)n < room ? (size_t)n : room;

			if (take > 0) {
				memcpy(j->step_out + j->step_used, tmp, take);
				j->step_used += take;
				j->step_out[j->step_used] = '\0';
			}
		} else if (n == 0) {
			close(j->pipe_fd);
			j->pipe_fd = -1;
			break;
		} else {
			if (errno == EINTR)
				continue;
			break;	/* EAGAIN */
		}
	}
}

static void job_abort(struct hub_server *h)
{
	struct action_job *j = &h->job;

	if (!j->active)
		return;
	if (j->pid > 0) {
		kill(-j->pid, SIGKILL);
		int st = 0;

		while (waitpid(j->pid, &st, 0) < 0 && errno == EINTR)
			;
		j->pid = -1;
	}
	if (j->pipe_fd >= 0) {
		close(j->pipe_fd);
		j->pipe_fd = -1;
	}
	j->active = 0;
}

static void job_step(struct hub_server *h, uint64_t now)
{
	struct action_job *j = &h->job;

	if (!j->active || j->pid <= 0)
		return;
	job_drain_pipe(j);

	int status = 0;
	pid_t w = waitpid(j->pid, &status, WNOHANG);
	int rc = 0;
	int done = 0;

	if (w == j->pid) {
		job_drain_pipe(j);
		if (j->pipe_fd >= 0) {
			close(j->pipe_fd);
			j->pipe_fd = -1;
		}
		j->pid = -1;
		rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
		done = 1;
	} else if (now >= j->step_deadline_ms) {
		kill(-j->pid, SIGKILL);
		while (waitpid(j->pid, &status, 0) < 0 && errno == EINTR)
			;
		if (j->pipe_fd >= 0) {
			close(j->pipe_fd);
			j->pipe_fd = -1;
		}
		j->pid = -1;
		snprintf(j->step_out, sizeof(j->step_out), "timed out after %d ms", SCRIPT_TIMEOUT_MS);
		j->step_used = strlen(j->step_out);
		rc = -1;
		done = 1;
	}
	if (!done)
		return;

	while (j->step_used > 0 && (j->step_out[j->step_used - 1] == '\n' || j->step_out[j->step_used - 1] == '\r'))
		j->step_out[--j->step_used] = '\0';

	if (j->is_all) {
		if (rc != 0) {
			j->any_fail = rc;
			job_append_agg(j, h->cfg.svcs[j->svc_idx].id, j->step_out);
		}
		j->svc_idx++;
		job_spawn_step(h);
	} else {
		j->any_fail = rc;
		job_finish(h);
	}
}

/* ---- 5-second /proc/stat & /proc/loadavg CPU meter ------------------------------------------- */

static int parse_cpu_line(const char *p, struct cpu_ticks *out)
{
	unsigned long long v[10] = { 0 };
	int n = sscanf(p, "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
		       &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9]);

	if (n < 4)
		return 0;
	uint64_t total = 0;

	for (int i = 0; i < n; i++)
		total += (uint64_t)v[i];
	/* idle (v[3]) + iowait (v[4] if present) */
	uint64_t idle = (uint64_t)v[3] + (n >= 5 ? (uint64_t)v[4] : 0ull);

	out->total = total;
	out->idle = idle;
	return 1;
}

static double calc_cpu_pct(struct cpu_ticks prev, struct cpu_ticks cur)
{
	if (cur.total <= prev.total)
		return 0.0;
	uint64_t dt = cur.total - prev.total;
	uint64_t di = cur.idle >= prev.idle ? (cur.idle - prev.idle) : 0ull;

	if (di > dt)
		di = dt;
	double pct = 100.0 * (double)(dt - di) / (double)dt;

	if (pct < 0.0)
		pct = 0.0;
	if (pct > 100.0)
		pct = 100.0;
	return pct;
}

static void cpu_meter_sample(struct cpu_meter *m, uint64_t now)
{
	FILE *f = fopen("/proc/stat", "r");

	if (!f)
		return;
	struct cpu_ticks cur_all = { 0, 0 };
	struct cpu_ticks cur_core[MAX_CPUS];
	int have_all = 0, ncpus = 0;
	char line[256];

	memset(cur_core, 0, sizeof(cur_core));
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "cpu ", 4) == 0) {
			have_all = parse_cpu_line(line + 4, &cur_all);
		} else if (strncmp(line, "cpu", 3) == 0 && isdigit((unsigned char)line[3])) {
			char *end = NULL;
			long idx = strtol(line + 3, &end, 10);

			if (end && *end == ' ' && idx >= 0 && idx < MAX_CPUS &&
			    parse_cpu_line(end + 1, &cur_core[idx])) {
				if ((int)idx + 1 > ncpus)
					ncpus = (int)idx + 1;
			}
		} else if (have_all) {
			break;
		}
	}
	fclose(f);
	if (!have_all)
		return;

	FILE *lf = fopen("/proc/loadavg", "r");

	if (lf) {
		double l1 = 0.0;

		if (fscanf(lf, "%lf", &l1) == 1) {
			m->load1 = l1;
			m->have_load = 1;
		}
		fclose(lf);
	}

	if (m->have_prev) {
		m->total_pct = calc_cpu_pct(m->prev_all, cur_all);
		int lim = ncpus < m->ncpus ? ncpus : m->ncpus;

		for (int i = 0; i < lim; i++)
			m->core_pct[i] = calc_cpu_pct(m->prev_core[i], cur_core[i]);
		m->ready = 1;
	}
	m->prev_all = cur_all;
	for (int i = 0; i < ncpus; i++)
		m->prev_core[i] = cur_core[i];
	m->ncpus = ncpus;
	m->have_prev = 1;
	m->last_sample_ms = now;
}

static void cpu_meter_tick(struct cpu_meter *m, uint64_t now)
{
	uint64_t interval = m->ready ? CPU_SAMPLE_MS : CPU_INIT_MS;

	if (!m->have_prev || (now >= m->last_sample_ms && now - m->last_sample_ms >= interval))
		cpu_meter_sample(m, now);
}

/* ---- JSON status assembly -------------------------------------------------------------------- */

static int build_services_json(struct hub_server *h, char *buf, size_t cap)
{
	struct sb sb;
	char *radio_json = h->radio_buf;
	char *svc_json = h->svc_buf;

	if (!radio_json || !svc_json)
		return 0;
	int have_radio = read_json_object_file(h->cfg.state_file, radio_json, 16384);
	const char *pnames[NUM_SERVICES + 1];
	int prun[NUM_SERVICES + 1];

	for (int i = 0; i < NUM_SERVICES; i++)
		pnames[i] = h->cfg.svcs[i].daemon;
	pnames[NUM_SERVICES] = "mt7996-stream";
	scan_running_procs(pnames, NUM_SERVICES + 1, prun);

	int stream_proc = prun[NUM_SERVICES];
	int sdrd_proc = prun[SVC_SDR];
	int host_stream = stream_proc && !sdrd_proc;
	const char *active_id = NULL;

	sb_init(&sb, buf, cap);
	sb_printf(&sb, "{\"listen\":\"%s:%d\",\"busy\":%s,\"host_stream\":%s,\"radio\":%s,\"services\":[",
		  h->cfg.listen, h->bound_port, h->job.active ? "true" : "false",
		  host_stream ? "true" : "false", have_radio ? radio_json : "null");

	int emitted = 0;

	for (int i = 0; i < NUM_SERVICES; i++) {
		const struct service_cfg *sc = &h->cfg.svcs[i];
		/* Optional --with-tx service is omitted from RX-only images where w1700k-tx is absent. */
		if (i == SVC_TX && (!sc->script || access(sc->script, X_OK) != 0))
			continue;
		char status_path[PATH_MAX];
		int running = (i == SVC_SDR) ? (sdrd_proc || stream_proc) : prun[i];
		int held = file_exists(sc->run_dir, "hold");
		int wanted = file_exists(sc->run_dir, "wanted");
		int has_status = 0;
		char state[32] = "not running";

		snprintf(status_path, sizeof(status_path), "%s/status.json", sc->run_dir);
		if (running && read_json_object_file(status_path, svc_json, SVC_JSON_MAX))
			has_status = 1;

		if (running) {
			if (!has_status || !json_get_str(svc_json, "state", state, sizeof(state)))
				snprintf(state, sizeof(state), i == SVC_SDR ? "streaming" : "running");
			if (!active_id && i != SVC_ESB_VIDEO && i != SVC_SIGWATCH && i != SVC_GPSVIEW)
				active_id = sc->id;
		} else if (held) {
			snprintf(state, sizeof(state), "stopped");
		} else if (wanted) {
			snprintf(state, sizeof(state), "starting");
			if (!active_id && i != SVC_ESB_VIDEO && i != SVC_SIGWATCH && i != SVC_GPSVIEW)
				active_id = sc->id;
		} else {
			snprintf(state, sizeof(state), "not running");
		}

		if (emitted++ > 0)
			sb_puts(&sb, ",");
		sb_puts(&sb, "{\"id\":");
		sb_put_json_str(&sb, sc->id);
		sb_puts(&sb, ",\"name\":");
		sb_put_json_str(&sb, sc->name);
		sb_puts(&sb, ",\"daemon\":");
		sb_put_json_str(&sb, sc->daemon);
		sb_puts(&sb, ",\"description\":");
		sb_put_json_str(&sb, sc->description);
		sb_puts(&sb, ",\"state\":");
		sb_put_json_str(&sb, state);
		sb_printf(&sb, ",\"running\":%s,\"held\":%s,\"wanted\":%s,"
			  "\"spa_port\":%d,\"pcap_port\":%d,\"status\":%s",
			  running ? "true" : "false", held ? "true" : "false",
			  wanted ? "true" : "false", sc->spa_port, sc->pcap_port,
			  has_status ? svc_json : "null");
		if (i == SVC_TX) {
			char ov_mode[16] = "loopback";
			int ov_band = 0;
			char ov_path[PATH_MAX];

			snprintf(ov_path, sizeof(ov_path), "%s/override.conf", sc->run_dir);
			FILE *ovf = fopen(ov_path, "r");

			if (ovf) {
				char line[128];

				while (fgets(line, sizeof(line), ovf)) {
					if (strncmp(line, "TX_MODE=", 8) == 0) {
						char *v = line + 8;
						size_t n = strcspn(v, "\r\n \t");

						if (n == 8 && strncmp(v, "loopback", 8) == 0)
							snprintf(ov_mode, sizeof(ov_mode), "loopback");
						else if (n == 7 && strncmp(v, "digital", 7) == 0)
							snprintf(ov_mode, sizeof(ov_mode), "digital");
						else if (n == 7 && strncmp(v, "antenna", 7) == 0)
							snprintf(ov_mode, sizeof(ov_mode), "antenna");
					} else if (strncmp(line, "TX_BAND=", 8) == 0) {
						int b = atoi(line + 8);

						if (b >= 0 && b <= 2)
							ov_band = b;
					}
				}
				fclose(ovf);
			}
			sb_puts(&sb, ",\"tx_cfg\":{\"mode\":");
			sb_put_json_str(&sb, ov_mode);
			sb_printf(&sb, ",\"band\":%d}", ov_band);
		}
		sb_puts(&sb, "}");
	}

	sb_puts(&sb, "],\"active\":");
	if (active_id)
		sb_put_json_str(&sb, active_id);
	else
		sb_puts(&sb, "null");
	if (h->cpu.ready) {
		sb_printf(&sb, ",\"system\":{\"cpu_pct\":%.1f,\"ncpus\":%d,\"cores\":[",
			  h->cpu.total_pct, h->cpu.ncpus);
		for (int i = 0; i < h->cpu.ncpus; i++) {
			if (i > 0)
				sb_puts(&sb, ",");
			sb_printf(&sb, "%.1f", h->cpu.core_pct[i]);
		}
		sb_puts(&sb, "]");
		if (h->cpu.have_load)
			sb_printf(&sb, ",\"load1\":%.2f", h->cpu.load1);
		sb_printf(&sb, ",\"sample_s\":%d}", CPU_SAMPLE_MS / 1000);
	} else {
		sb_puts(&sb, ",\"system\":null");
	}
	gps_hw_poll(h, 0);
	if (h->gps_hw.available && h->gps_hw.valid) {
		sb_puts(&sb, ",\"gps_hw\":{\"available\":true,\"gps\":");
		sb_put_json_str(&sb, h->gps_hw.gps);
		sb_puts(&sb, ",\"start\":");
		sb_put_json_str(&sb, h->gps_hw.start);
		sb_puts(&sb, ",\"port\":");
		sb_put_json_str(&sb, h->gps_hw.port);
		sb_puts(&sb, "}");
	} else {
		sb_puts(&sb, ",\"gps_hw\":{\"available\":false}");
	}
	efr32_hw_poll(h, 0);
	if (h->efr32_hw.available && h->efr32_hw.valid) {
		sb_puts(&sb, ",\"efr32_hw\":{\"available\":true,\"efr32\":");
		sb_put_json_str(&sb, h->efr32_hw.gps);
		sb_puts(&sb, ",\"start\":");
		sb_put_json_str(&sb, h->efr32_hw.start);
		sb_puts(&sb, ",\"port\":");
		sb_put_json_str(&sb, h->efr32_hw.port);
		sb_puts(&sb, "}");
	} else {
		sb_puts(&sb, ",\"efr32_hw\":{\"available\":false}");
	}
	sb_printf(&sb, ",\"requests\":%llu}\n", (unsigned long long)h->requests);

	if (sb.truncated)
		return 0;
	return (int)sb.len;
}

/* ---- Optional validated SDR launch override writer ------------------------------------------- */

static int write_sdr_override(const char *run_dir, const char *body, char *err, size_t err_cap)
{
	int64_t band = -1, rate = -1, lo_hz = -1, piece = -1;
	char packing[16] = "", dst_ip[32] = "";
	int have_band = json_get_i64(body, "band", &band);
	int have_rate = json_get_i64(body, "rate", &rate);
	int have_lo = json_get_i64(body, "lo_hz", &lo_hz);
	int have_piece = json_get_i64(body, "piece", &piece);
	int have_pack = json_get_str(body, "packing", packing, sizeof(packing));
	int have_dst = json_get_str(body, "dst_ip", dst_ip, sizeof(dst_ip));
	char path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/override.conf", run_dir) >= (int)sizeof(path))
		return -1;
	if (!have_band && !have_rate && !have_lo && !have_piece && !have_pack && !have_dst) {
		unlink(path);
		return 0;
	}
	if (have_band && (band < 0 || band > 2)) {
		snprintf(err, err_cap, "band must be 0, 1, or 2");
		return -1;
	}
	if (have_rate && rate != 40 && rate != 80 && rate != 160 && rate != 320) {
		snprintf(err, err_cap, "rate must be 40, 80, 160, or 320");
		return -1;
	}
	if (have_lo) {
		if (lo_hz < 2070000000ll || lo_hz > 8000000000ll ||
		    (lo_hz > 2750000000ll && lo_hz < 4640000000ll)) {
			snprintf(err, err_cap, "lo_hz out of range (2070-2750 or 4640-8000 MHz)");
			return -1;
		}
		if (have_band && band == 0 && lo_hz > 2750000000ll) {
			snprintf(err, err_cap, "band 0 lo_hz must be in 2070-2750 MHz");
			return -1;
		}
		if (have_band && band > 0 && lo_hz < 4640000000ll) {
			snprintf(err, err_cap, "band %lld lo_hz must be in 4640-8000 MHz", (long long)band);
			return -1;
		}
	}
	if (have_piece && piece != 0 && (piece < 256 || piece > 8192)) {
		snprintf(err, err_cap, "piece must be 0 or 256..8192");
		return -1;
	}
	if (have_pack && strcmp(packing, "auto") && strcmp(packing, "raw") && strcmp(packing, "half") &&
	    strcmp(packing, "full") && strcmp(packing, "split") && strcmp(packing, "16") &&
	    strcmp(packing, "14") && strcmp(packing, "8") && strcmp(packing, "7")) {
		snprintf(err, err_cap, "invalid packing");
		return -1;
	}
	if (have_pack && have_rate) {
		int is_red = !strcmp(packing, "16") || !strcmp(packing, "14") ||
			     !strcmp(packing, "8") || !strcmp(packing, "7");
		if ((!strcmp(packing, "full") || is_red) && rate > 160) {
			snprintf(err, err_cap, "packing %s supports up to 160 Msps", packing);
			return -1;
		}
		if (!strcmp(packing, "split") && rate <= 160) {
			snprintf(err, err_cap, "packing split requires 320 Msps");
			return -1;
		}
	}
	if (have_pack && !strcmp(packing, "split") && have_piece && piece > 0) {
		snprintf(err, err_cap, "packing split requires whole slices (piece=0)");
		return -1;
	}
	if (have_dst) {
		struct in_addr a;

		if (inet_pton(AF_INET, dst_ip, &a) != 1) {
			snprintf(err, err_cap, "dst_ip must be a valid IPv4 address");
			return -1;
		}
	}

	mkdir(run_dir, 0755);
	char buf[512];
	struct sb sb;
	sb_init(&sb, buf, sizeof(buf));
	sb_puts(&sb, "# Generated by w1700k-hubd from validated API options\n");
	if (have_band)
		sb_printf(&sb, "SDR_BAND=%lld\n", (long long)band);
	if (have_rate)
		sb_printf(&sb, "SDR_RATE=%lld\n", (long long)rate);
	if (have_lo)
		sb_printf(&sb, "SDR_LO=%lld\n", (long long)lo_hz);
	else if (have_band)
		sb_puts(&sb, "SDR_LO=\n");
	if (have_pack)
		sb_printf(&sb, "SDR_PACKING=%s\n", packing);
	if (have_dst)
		sb_printf(&sb, "SDR_DST_IP=%s\n", dst_ip);
	if (have_piece) {
		if (piece == 0)
			sb_puts(&sb, "SDR_PIECE=\n");
		else
			sb_printf(&sb, "SDR_PIECE=%lld\n", (long long)piece);
	}
	if (write_file_atomic(path, sb.buf) != 0) {
		snprintf(err, err_cap, "cannot write override.conf");
		return -1;
	}
	return 0;
}

/* Validate and write TX runtime override.conf (in /run/w1700k-tx/ tmpfs — zero reboot,
 * automatically reverts to safe loopback default on reboot). */
static int write_tx_override(const char *run_dir, const char *body, char *err, size_t err_cap,
			     char *out_mode, size_t mode_cap, int *out_have_mode,
			     int *out_band, int *out_have_band)
{
	char mode[32] = "";
	int64_t band = 0;
	int have_mode = json_get_str(body, "mode", mode, sizeof(mode));
	int have_band = json_get_i64(body, "band", &band);
	char path[PATH_MAX];

	*out_have_mode = have_mode;
	*out_have_band = have_band;
	if (snprintf(path, sizeof(path), "%s/override.conf", run_dir) >= (int)sizeof(path))
		return -1;
	if (!have_mode && !have_band)
		return 0;

	if (have_mode && strcmp(mode, "loopback") != 0 && strcmp(mode, "digital") != 0 &&
	    strcmp(mode, "antenna") != 0) {
		snprintf(err, err_cap, "mode must be loopback, digital, or antenna");
		return -1;
	}
	if (have_band && (band < 0 || band > 2)) {
		snprintf(err, err_cap, "band must be 0, 1, or 2");
		return -1;
	}

	/* Preserve any existing unspecified field in override.conf */
	const char *cur_mode = "loopback";
	int cur_band = 0;
	FILE *rf = fopen(path, "r");

	if (rf) {
		char line[128];

		while (fgets(line, sizeof(line), rf)) {
			if (strncmp(line, "TX_MODE=", 8) == 0) {
				char *v = line + 8;
				size_t n = strcspn(v, "\r\n \t");

				if (n == 8 && strncmp(v, "loopback", 8) == 0)
					cur_mode = "loopback";
				else if (n == 7 && strncmp(v, "digital", 7) == 0)
					cur_mode = "digital";
				else if (n == 7 && strncmp(v, "antenna", 7) == 0)
					cur_mode = "antenna";
			} else if (strncmp(line, "TX_BAND=", 8) == 0) {
				int b = atoi(line + 8);

				if (b >= 0 && b <= 2)
					cur_band = b;
			}
		}
		fclose(rf);
	}
	if (have_mode) {
		if (strcmp(mode, "digital") == 0)
			cur_mode = "digital";
		else if (strcmp(mode, "antenna") == 0)
			cur_mode = "antenna";
		else
			cur_mode = "loopback";
	}
	if (have_band)
		cur_band = (int)band;

	mkdir(run_dir, 0755);
	char buf[256];
	struct sb sb;

	sb_init(&sb, buf, sizeof(buf));
	sb_puts(&sb, "# Generated by w1700k-hubd from validated TX options (tmpfs, no reboot)\n");
	sb_printf(&sb, "TX_MODE=%s\nTX_BAND=%d\n", cur_mode, cur_band);
	if (write_file_atomic(path, sb.buf) != 0) {
		snprintf(err, err_cap, "cannot write override.conf");
		return -1;
	}
	if (out_mode && mode_cap > 0)
		snprintf(out_mode, mode_cap, "%s", cur_mode);
	if (out_band)
		*out_band = cur_band;
	return 0;
}

/* Push live JSON {"cmd":"config",...} to a running w1700k-txd on 127.0.0.1:<ctl_port>.
 * Returns 0 on {"ok":true}, -1 if unreachable or rejected. */
static int tx_ctl_send_live(int ctl_port, const char *mode, int band, char *resp, size_t rcap)
{
	if (ctl_port <= 0 || ctl_port > 65535)
		return -1;
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	struct sockaddr_in sa;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)ctl_port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int r = connect(fd, (const struct sockaddr *)&sa, sizeof(sa));

	if (r < 0 && errno == EINPROGRESS) {
		struct pollfd pfd = { .fd = fd, .events = POLLOUT };

		r = poll(&pfd, 1, 1000);
		if (r > 0) {
			int so_err = 0;
			socklen_t slen = sizeof(so_err);

			if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0)
				r = -1;
			else
				r = 0;
		} else {
			r = -1;
		}
	}
	if (r != 0) {
		close(fd);
		return -1;
	}

	char msg[160];
	int mlen = snprintf(msg, sizeof(msg), "{\"cmd\":\"config\",\"mode\":\"%s\",\"band\":%d}\n", mode, band);

	if (mlen <= 0 || (size_t)mlen >= sizeof(msg)) {
		close(fd);
		return -1;
	}
	size_t sent = 0;

	while (sent < (size_t)mlen) {
		struct pollfd pfd = { .fd = fd, .events = POLLOUT };

		if (poll(&pfd, 1, 1000) <= 0) {
			close(fd);
			return -1;
		}
		ssize_t n = send(fd, msg + sent, (size_t)mlen - sent, MSG_NOSIGNAL);

		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		sent += (size_t)n;
	}

	size_t got = 0;

	if (resp && rcap > 0)
		resp[0] = '\0';
	while (got + 1 < rcap) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		if (poll(&pfd, 1, 1500) <= 0)
			break;
		ssize_t n = recv(fd, resp + got, rcap - 1 - got, 0);

		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			break;
		}
		got += (size_t)n;
		resp[got] = '\0';
		if (strchr(resp, '\n'))
			break;
	}
	close(fd);
	return (resp && strstr(resp, "\"ok\":true")) ? 0 : -1;
}

/* ---- HTTP/1.1 server ------------------------------------------------------------------------- */

static void listen_on(struct hub_server *h)
{
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), one = 1;

	if (fd < 0)
		return;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, (const struct sockaddr *)&h->addr, sizeof(h->addr)) || listen(fd, 16)) {
		close(fd);
		return;
	}
	struct sockaddr_in bound;
	socklen_t blen = sizeof(bound);

	if (getsockname(fd, (struct sockaddr *)&bound, &blen) == 0)
		h->bound_port = (int)ntohs(bound.sin_port);
	h->listener = fd;
	write_hub_status(h);
	if (h->cfg.port_file) {
		char pbuf[32];

		snprintf(pbuf, sizeof(pbuf), "%d\n", h->bound_port);
		write_file_atomic(h->cfg.port_file, pbuf);
	}
}

/* Parse Content-Length strictly: reject duplicates and Transfer-Encoding: chunked. */
static int parse_headers(const char *req, const char *hdr_end, size_t *out_len)
{
	*out_len = 0;
	int seen_cl = 0;
	const char *line = strstr(req, "\r\n");

	while (line && line < hdr_end) {
		line += 2;
		if (line >= hdr_end)
			break;
		const char *eol = strstr(line, "\r\n");

		if (!eol || eol > hdr_end)
			eol = hdr_end;
		size_t llen = (size_t)(eol - line);

		if (llen >= 18 && strncasecmp(line, "Transfer-Encoding:", 18) == 0)
			return -2;	/* chunked / transfer-encoding not supported */
		if (llen >= 15 && strncasecmp(line, "Content-Length:", 15) == 0) {
			if (seen_cl)
				return -1;	/* duplicate Content-Length */
			const char *v = line + 15;

			while (v < eol && (*v == ' ' || *v == '\t'))
				v++;
			if (v >= eol || !isdigit((unsigned char)*v))
				return -1;
			size_t val = 0;

			while (v < eol && isdigit((unsigned char)*v)) {
				if (val <= REQ_BUF_MAX)
					val = val * 10u + (size_t)(*v - '0');
				v++;
			}
			while (v < eol && (*v == ' ' || *v == '\t'))
				v++;
			if (v != eol)
				return -1;
			*out_len = val;
			seen_cl = 1;
		}
		line = eol;
	}
	return 0;
}

static void handle_action(struct hub_server *h, int cidx, const char *body)
{
	struct http_client *c = &h->clients[cidx];
	char svc[32] = "", action[32] = "";

	if (h->job.active) {
		const char *err = "{\"ok\":false,\"error\":\"another control action is already in progress\"}\n";

		set_response(c, 409, "Conflict", "application/json", (const uint8_t *)err, strlen(err));
		return;
	}
	if (!json_get_str(body, "service", svc, sizeof(svc)) ||
	    !json_get_str(body, "action", action, sizeof(action))) {
		const char *err = "{\"ok\":false,\"error\":\"expected JSON with service and action\"}\n";

		set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)err, strlen(err));
		return;
	}
	if (strcmp(svc, "gps") == 0) {
		int is_on = (strcmp(action, "on") == 0);
		int is_off = (strcmp(action, "off") == 0);
		int keep = 0;

		if (!is_on && !is_off) {
			const char *err = "{\"ok\":false,\"error\":\"action must be on or off for service=gps\"}\n";

			set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)err, strlen(err));
			return;
		}
		json_get_bool(body, "keep", &keep);
		memset(&h->job, 0, sizeof(h->job));
		h->job.active = 1;
		h->job.client_idx = cidx;
		h->job.is_gps = 1;
		h->job.cmd = is_on ? "on" : "off";
		h->job.arg2 = keep ? "--keep" : NULL;
		h->job.pid = -1;
		h->job.pipe_fd = -1;
		c->mode = CLI_WAIT_ACTION;
		c->mode_start_ms = now_ms();
		job_spawn_step(h);
		return;
	}
	if (strcmp(svc, "efr32") == 0) {
		int is_on = (strcmp(action, "on") == 0);
		int is_off = (strcmp(action, "off") == 0);
		int keep = 0;

		if (!is_on && !is_off) {
			const char *err = "{\"ok\":false,\"error\":\"action must be on or off for service=efr32\"}\n";

			set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)err, strlen(err));
			return;
		}
		json_get_bool(body, "keep", &keep);
		memset(&h->job, 0, sizeof(h->job));
		h->job.active = 1;
		h->job.client_idx = cidx;
		h->job.is_efr32 = 1;
		h->job.cmd = is_on ? "on" : "off";
		h->job.arg2 = keep ? "--keep" : NULL;
		h->job.pid = -1;
		h->job.pipe_fd = -1;
		c->mode = CLI_WAIT_ACTION;
		c->mode_start_ms = now_ms();
		job_spawn_step(h);
		return;
	}

	int is_start = (strcmp(action, "start") == 0);
	int is_stop = (strcmp(action, "stop") == 0);
	int is_config = (strcmp(action, "config") == 0);

	if (!is_start && !is_stop && !(is_config && strcmp(svc, "tx") == 0)) {
		const char *err = "{\"ok\":false,\"error\":\"action must be start or stop\"}\n";

		set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)err, strlen(err));
		return;
	}

	if (strcmp(svc, "all") == 0) {
		if (!is_stop) {
			const char *err = "{\"ok\":false,\"error\":\"only action=stop is valid for service=all\"}\n";

			set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)err, strlen(err));
			return;
		}
		memset(&h->job, 0, sizeof(h->job));
		h->job.active = 1;
		h->job.client_idx = cidx;
		h->job.is_all = 1;
		h->job.svc_idx = 0;
		h->job.cmd = "stop";
		h->job.pid = -1;
		h->job.pipe_fd = -1;
		c->mode = CLI_WAIT_ACTION;
		c->mode_start_ms = now_ms();
		job_spawn_step(h);
		return;
	}

	int idx = -1;

	for (int i = 0; i < NUM_SERVICES; i++) {
		if (strcmp(svc, h->cfg.svcs[i].id) == 0) {
			idx = i;
			break;
		}
	}
	if (idx < 0) {
		const char *err = "{\"ok\":false,\"error\":\"unknown service (expected sniffer, sigwatch, gpsview, spectrum, elrs, esb, esb-video, droneid, sdr, tx, or all)\"}\n";

		set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)err, strlen(err));
		return;
	}
	if (idx == SVC_TX && (!h->cfg.svcs[SVC_TX].script || access(h->cfg.svcs[SVC_TX].script, X_OK) != 0)) {
		const char *err = "{\"ok\":false,\"error\":\"tx service is not installed (build with --with-tx)\"}\n";

		set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)err, strlen(err));
		return;
	}

	if (idx == SVC_SDR && is_start) {
		char oerr[128] = "";

		if (write_sdr_override(h->cfg.svcs[SVC_SDR].run_dir, body, oerr, sizeof(oerr)) != 0) {
			char resp[256];
			struct sb sb;

			sb_init(&sb, resp, sizeof(resp));
			sb_puts(&sb, "{\"ok\":false,\"error\":");
			sb_put_json_str(&sb, oerr[0] ? oerr : "invalid SDR options");
			sb_puts(&sb, "}\n");
			set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)sb.buf, sb.len);
			return;
		}
	}

	if (idx == SVC_TX && (is_start || is_config)) {
		char oerr[128] = "", tx_mode[32] = "loopback";
		int tx_band = 0, have_mode = 0, have_band = 0;

		if (write_tx_override(h->cfg.svcs[SVC_TX].run_dir, body, oerr, sizeof(oerr),
				      tx_mode, sizeof(tx_mode), &have_mode, &tx_band, &have_band) != 0) {
			char resp[256];
			struct sb sb;

			sb_init(&sb, resp, sizeof(resp));
			sb_puts(&sb, "{\"ok\":false,\"error\":");
			sb_put_json_str(&sb, oerr[0] ? oerr : "invalid TX options");
			sb_puts(&sb, "}\n");
			set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)sb.buf, sb.len);
			return;
		}
		if (is_config) {
			if (!have_mode && !have_band) {
				const char *err = "{\"ok\":false,\"error\":\"tx config requires mode and/or band\"}\n";

				set_response(c, 400, "Bad Request", "application/json", (const uint8_t *)err, strlen(err));
				return;
			}
			char ctl_resp[256] = "";
			int live = (tx_ctl_send_live(h->cfg.svcs[SVC_TX].spa_port, tx_mode, tx_band,
						     ctl_resp, sizeof(ctl_resp)) == 0);
			char resp[320];
			struct sb sb;

			sb_init(&sb, resp, sizeof(resp));
			sb_puts(&sb, "{\"ok\":true,\"service\":\"tx\",\"action\":\"config\",\"live\":");
			sb_puts(&sb, live ? "true" : "false");
			sb_puts(&sb, ",\"mode\":");
			sb_put_json_str(&sb, tx_mode);
			sb_printf(&sb, ",\"band\":%d}\n", tx_band);
			set_response(c, 200, "OK", "application/json", (const uint8_t *)sb.buf, sb.len);
			return;
		}
	}

	memset(&h->job, 0, sizeof(h->job));
	h->job.active = 1;
	h->job.client_idx = cidx;
	h->job.is_all = 0;
	h->job.svc_idx = idx;
	h->job.cmd = is_start ? "start" : "stop";
	h->job.pid = -1;
	h->job.pipe_fd = -1;
	c->mode = CLI_WAIT_ACTION;
	c->mode_start_ms = now_ms();
	job_spawn_step(h);
}

static void handle_request(struct hub_server *h, int cidx)
{
	struct http_client *c = &h->clients[cidx];
	char method[16] = "", path[256] = "";
	const char *hdr_end = strstr(c->req, "\r\n\r\n");

	if (!hdr_end)
		return;
	if (sscanf(c->req, "%15s %255s", method, path) != 2) {
		set_response(c, 400, "Bad Request", "text/plain", (const uint8_t *)"bad request\n", 12);
		return;
	}
	char *q = strchr(path, '?');

	if (q)
		*q = '\0';
	h->requests++;

	if (!strcmp(method, "OPTIONS")) {
		const char *resp =
			"HTTP/1.1 204 No Content\r\n"
			"Access-Control-Allow-Origin: *\r\n"
			"Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
			"Access-Control-Allow-Headers: Content-Type\r\n"
			"Connection: close\r\n\r\n";
		size_t rlen = strlen(resp);
		uint8_t *buf = malloc(rlen);

		free(c->resp_heap);
		c->resp_heap = buf;
		c->resp_ptr = buf;
		c->resp_len = buf ? rlen : 0;
		c->resp_sent = 0;
		if (buf)
			memcpy(buf, resp, rlen);
		c->mode = CLI_RESP;
		c->mode_start_ms = now_ms();
		return;
	}

	if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
		set_response(c, 200, "OK", "text/html; charset=utf-8", hub_web_index_html, hub_web_index_html_len);
		return;
	}

	if (!strcmp(method, "GET") && (!strcmp(path, "/api/services") || !strcmp(path, "/api/status"))) {
		char *body = h->resp_buf;
		int blen = 0;

		if (body)
			blen = build_services_json(h, body, RESP_BUF_MAX);
		if (body && blen > 0) {
			set_response(c, 200, "OK", "application/json", (const uint8_t *)body, (size_t)blen);
		} else {
			const char *err = "{\"error\":\"status payload overflow\"}\n";

			set_response(c, 500, "Internal Server Error", "application/json",
				     (const uint8_t *)err, strlen(err));
		}
		return;
	}

	if (!strcmp(method, "POST") && !strcmp(path, "/api/action")) {
		handle_action(h, cidx, hdr_end + 4);
		return;
	}

	const char *nf = "{\"error\":\"not found\"}\n";

	set_response(c, 404, "Not Found", "application/json", (const uint8_t *)nf, strlen(nf));
}

static short step_client(struct hub_server *h, int cidx, uint64_t now)
{
	struct http_client *c = &h->clients[cidx];

	if (c->mode == CLI_REQ) {
		if (now >= c->mode_start_ms && now - c->mode_start_ms >= REQ_TIMEOUT_MS) {
			close_client(h, cidx);
			return 0;
		}
		ssize_t n = recv(c->fd, c->req + c->req_len, sizeof(c->req) - 1 - c->req_len, 0);

		if (n > 0) {
			c->req_len += (size_t)n;
			c->req[c->req_len] = '\0';
			const char *hdr_end = strstr(c->req, "\r\n\r\n");

			if (hdr_end) {
				size_t content_len = 0;
				size_t hdr_len = (size_t)((hdr_end + 4) - c->req);
				size_t have_body = c->req_len - hdr_len;
				int hrc = parse_headers(c->req, hdr_end, &content_len);

				if (hrc == -2) {
					set_response(c, 501, "Not Implemented", "text/plain",
						     (const uint8_t *)"transfer-encoding not supported\n", 32);
				} else if (hrc < 0) {
					set_response(c, 400, "Bad Request", "text/plain",
						     (const uint8_t *)"bad content-length\n", 19);
				} else if (content_len > sizeof(c->req) - 1 - hdr_len) {
					set_response(c, 413, "Payload Too Large", "text/plain",
						     (const uint8_t *)"too large\n", 10);
				} else if (have_body >= content_len) {
					/* NUL-terminate strictly at Content-Length boundary (no pipelined bleed). */
					c->req[hdr_len + content_len] = '\0';
					handle_request(h, cidx);
				}
			} else if (c->req_len >= sizeof(c->req) - 1) {
				set_response(c, 413, "Payload Too Large", "text/plain",
					     (const uint8_t *)"too large\n", 10);
			}
		} else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
			close_client(h, cidx);
			return 0;
		}
	}

	if (c->mode == CLI_WAIT_ACTION)
		return 0;	/* waiting for async job_step(); don't poll POLLIN/POLLOUT */

	if (c->mode == CLI_RESP) {
		if (now >= c->mode_start_ms && now - c->mode_start_ms >= RESP_TIMEOUT_MS) {
			close_client(h, cidx);
			return 0;
		}
		while (c->resp_sent < c->resp_len) {
			ssize_t n = send(c->fd, c->resp_ptr + c->resp_sent, c->resp_len - c->resp_sent, MSG_NOSIGNAL);

			if (n <= 0) {
				if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
					return POLLOUT;
				close_client(h, cidx);
				return 0;
			}
			c->resp_sent += (size_t)n;
		}
		close_client(h, cidx);
		return 0;
	}
	return POLLIN;
}

static void accept_clients(struct hub_server *h)
{
	for (;;) {
		int fd = accept4(h->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		int one = 1;
		struct http_client *c = NULL;

		if (fd < 0)
			return;
		for (int i = 0; i < HTTP_CLIENTS_MAX && !c; i++)
			if (h->clients[i].fd < 0)
				c = &h->clients[i];
		if (!c) {
			close(fd);
			continue;
		}
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		memset(c, 0, sizeof(*c));
		c->fd = fd;
		c->mode = CLI_REQ;
		c->mode_start_ms = now_ms();
	}
}

/* ---- CLI parsing & main ---------------------------------------------------------------------- */

static int parse_port(const char *opt, const char *v, int *out)
{
	char *end = NULL;
	long x;

	errno = 0;
	x = strtol(v, &end, 10);
	if (end == v || *end != '\0' || errno == ERANGE || x < 0 || x > 65535) {
		say("%s: expected port in [0, 65535]", opt);
		return -1;
	}
	*out = (int)x;
	return 0;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: w1700k-hubd [--listen ADDRESS] [--port N] [--state FILE] [--status FILE] [--port-file FILE]\n"
		"       [--sniffer-script PATH] [--sniffer-run DIR] [--sniffer-port N]\n"
		"       [--sigwatch-script PATH] [--sigwatch-run DIR] [--sigwatch-port N]\n"
		"       [--gps-script PATH] [--efr32-script PATH] [--gpsview-script PATH] [--gpsview-run DIR] [--gpsview-port N] [--gpsview-raw-port N]\n"
		"       [--elrs-script PATH] [--elrs-run DIR] [--elrs-port N]\n"
		"       [--esb-script PATH] [--esb-run DIR] [--esb-pcap-port N] [--esb-http-port N]\n"
		"       [--esb-video-script PATH] [--esb-video-run DIR] [--esb-video-port N]\n"
		"       [--droneid-script PATH] [--droneid-run DIR] [--droneid-port N]\n"
"       [--spectrum-script PATH] [--spectrum-run DIR] [--spectrum-port N]\n"
		"       [--sdr-script PATH] [--sdr-run DIR] [--sdr-port N]\n"
		"       [--tx-script PATH] [--tx-run DIR] [--tx-iq-port N] [--tx-ctl-port N]\n");
	return 2;
}

static int parse_args(int argc, char **argv, struct hub_cfg *c)
{
	for (int i = 1; i < argc; i += 2) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;

		if (!v)
			return -1;
		if (!strcmp(a, "--listen")) {
			struct in_addr addr;

			if (inet_pton(AF_INET, v, &addr) != 1) {
				say("--listen: invalid IPv4 address '%s'", v);
				return -1;
			}
			c->listen = v;
		} else if (!strcmp(a, "--port")) {
			if (parse_port(a, v, &c->port))
				return -1;
		} else if (!strcmp(a, "--state")) {
			c->state_file = v;
		} else if (!strcmp(a, "--status")) {
			c->status_file = v;
		} else if (!strcmp(a, "--port-file")) {
			c->port_file = v;
		} else if (!strcmp(a, "--gps-script")) {
			c->gps_script = v;
		} else if (!strcmp(a, "--efr32-script")) {
			c->efr32_script = v;
		} else if (!strcmp(a, "--sniffer-script")) {
			c->svcs[SVC_SNIFFER].script = v;
		} else if (!strcmp(a, "--sniffer-run")) {
			c->svcs[SVC_SNIFFER].run_dir = v;
		} else if (!strcmp(a, "--sniffer-port")) {
			if (parse_port(a, v, &c->svcs[SVC_SNIFFER].pcap_port))
				return -1;
		} else if (!strcmp(a, "--sigwatch-script")) {
			c->svcs[SVC_SIGWATCH].script = v;
		} else if (!strcmp(a, "--sigwatch-run")) {
			c->svcs[SVC_SIGWATCH].run_dir = v;
		} else if (!strcmp(a, "--sigwatch-port")) {
			if (parse_port(a, v, &c->svcs[SVC_SIGWATCH].spa_port))
				return -1;
		} else if (!strcmp(a, "--gpsview-script")) {
			c->svcs[SVC_GPSVIEW].script = v;
		} else if (!strcmp(a, "--gpsview-run")) {
			c->svcs[SVC_GPSVIEW].run_dir = v;
		} else if (!strcmp(a, "--gpsview-port")) {
			if (parse_port(a, v, &c->svcs[SVC_GPSVIEW].spa_port))
				return -1;
		} else if (!strcmp(a, "--gpsview-raw-port")) {
			if (parse_port(a, v, &c->svcs[SVC_GPSVIEW].pcap_port))
				return -1;
		} else if (!strcmp(a, "--elrs-script")) {
			c->svcs[SVC_ELRS].script = v;
		} else if (!strcmp(a, "--elrs-run")) {
			c->svcs[SVC_ELRS].run_dir = v;
		} else if (!strcmp(a, "--elrs-port")) {
			if (parse_port(a, v, &c->svcs[SVC_ELRS].spa_port))
				return -1;
		} else if (!strcmp(a, "--esb-script")) {
			c->svcs[SVC_ESB].script = v;
		} else if (!strcmp(a, "--esb-run")) {
			c->svcs[SVC_ESB].run_dir = v;
		} else if (!strcmp(a, "--esb-pcap-port")) {
			if (parse_port(a, v, &c->svcs[SVC_ESB].pcap_port))
				return -1;
		} else if (!strcmp(a, "--esb-http-port")) {
			if (parse_port(a, v, &c->svcs[SVC_ESB].spa_port))
				return -1;
		} else if (!strcmp(a, "--esb-video-script")) {
			c->svcs[SVC_ESB_VIDEO].script = v;
		} else if (!strcmp(a, "--esb-video-run")) {
			c->svcs[SVC_ESB_VIDEO].run_dir = v;
		} else if (!strcmp(a, "--esb-video-port")) {
			if (parse_port(a, v, &c->svcs[SVC_ESB_VIDEO].spa_port))
				return -1;
		} else if (!strcmp(a, "--droneid-script")) {
			c->svcs[SVC_DRONEID].script = v;
		} else if (!strcmp(a, "--droneid-run")) {
			c->svcs[SVC_DRONEID].run_dir = v;
		} else if (!strcmp(a, "--droneid-port")) {
			if (parse_port(a, v, &c->svcs[SVC_DRONEID].spa_port))
				return -1;
		} else if (!strcmp(a, "--spectrum-script")) {
			c->svcs[SVC_SPECTRUM].script = v;
		} else if (!strcmp(a, "--spectrum-run")) {
			c->svcs[SVC_SPECTRUM].run_dir = v;
		} else if (!strcmp(a, "--spectrum-port")) {
			if (parse_port(a, v, &c->svcs[SVC_SPECTRUM].spa_port))
				return -1;
		} else if (!strcmp(a, "--sdr-script")) {
			c->svcs[SVC_SDR].script = v;
		} else if (!strcmp(a, "--sdr-run")) {
			c->svcs[SVC_SDR].run_dir = v;
		} else if (!strcmp(a, "--sdr-port")) {
			if (parse_port(a, v, &c->svcs[SVC_SDR].pcap_port))
				return -1;
		} else if (!strcmp(a, "--tx-script")) {
			c->svcs[SVC_TX].script = v;
		} else if (!strcmp(a, "--tx-run")) {
			c->svcs[SVC_TX].run_dir = v;
		} else if (!strcmp(a, "--tx-iq-port")) {
			if (parse_port(a, v, &c->svcs[SVC_TX].pcap_port))
				return -1;
		} else if (!strcmp(a, "--tx-ctl-port")) {
			if (parse_port(a, v, &c->svcs[SVC_TX].spa_port))
				return -1;
		} else {
			say("unknown option: %s", a);
			return -1;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct hub_server h;

	memset(&h, 0, sizeof(h));
	h.listener = -1;
	h.job.pid = -1;
	h.job.pipe_fd = -1;
	h.job.client_idx = -1;
	h.cfg = (struct hub_cfg){
		.listen = "10.77.0.1",
		.port = 80,
		.state_file = "/tmp/w1700k-state.json",
		.gps_script = "/usr/sbin/w1700k-gps",
		.efr32_script = "/usr/sbin/w1700k-efr32",
		.svcs = {
			[SVC_SNIFFER] = {
				.id = "sniffer",
				.name = "Tri-Band 802.11 Wi-Fi Sniffer",
				.daemon = "w1700k-sniffd",
				.description = "Simultaneous tri-band capture: 2.4 GHz wideband IQ (ch 1-13, 802.11b/g/n 20 MHz 1SS, no hopping) + 5 GHz (UNII-1/2A/2C/3) & 6 GHz (15 PSC) HW MAC mgmt sweep (802.11a/n/ac/ax/be) over GPS-tagged PCAPng-over-IP",
				.script = "/usr/sbin/w1700k-sniffer",
				.run_dir = "/run/w1700k-sniffer",
				.spa_port = 0,
				.pcap_port = 57012,
			},
			[SVC_SIGWATCH] = {
				.id = "sigwatch",
				.name = "Counter-Surveillance (SigWatch)",
				.daemon = "w1700k-sigwatchd",
				.description = "Unified tri-band Wi-Fi + passive EFR32MG21 BLE detector (Flock/ALPR, Axon/LE, Ray-Ban Meta, AirTag/DULT, ASTM F3411 Drone Remote ID, skimmers, RF attacks) with decaying threat score & Live Scope SPA (companion to w1700k-sniffd)",
				.script = "/usr/sbin/w1700k-sigwatch",
				.run_dir = "/run/w1700k-sigwatch",
				.spa_port = 57018,
				.pcap_port = 0,
			},
			[SVC_GPSVIEW] = {
				.id = "gpsview",
				.name = "GNSS / GPS Viewer (WAAS & RTK)",
				.daemon = "w1700k-gpsd",
				.description = "Live AG3352 GNSS telemetry SPA (polar skyplot, C/N0, DOP/GST 1σ, weighted static survey, NMEA console). Defaults to WAAS/SBAS ON; live RTK RTCM3 MSM4/MSM7/Base stream on :57020 while running (auto-resets on stop) + clean NMEA mirror on 127.0.0.1:57021",
				.script = "/usr/sbin/w1700k-gpsview",
				.run_dir = "/run/w1700k-gpsview",
				.spa_port = 57019,
				.pcap_port = 57020,
			},
			[SVC_SPECTRUM] = {
				.id = "spectrum",
				.name = "Spectrum Analyzer (2.4 / 5 / 6 GHz)",
				.daemon = "w1700k-specd",
				.description = "Low-CPU multi-band ICAP0 snapshot spectrum analyzer & scrolling waterfall SPA (selectable 2.4 / 5 / 6 GHz bands, Wi-Fi channel guides, peak hold, occupancy %; ~0% CPU with no viewers)",
				.script = "/usr/sbin/w1700k-spectrum",
				.run_dir = "/run/w1700k-spectrum",
				.spa_port = 57022,
				.pcap_port = 0,
			},
			[SVC_ELRS] = {
				.id = "elrs",
				.name = "ExpressLRS 2.4 GHz",
				.daemon = "w1700k-elrsd",
				.description = "Passive LoRa & FLRC FHSS tracker, CRSF/MAVLink telemetry",
				.script = "/usr/sbin/w1700k-elrs",
				.run_dir = "/run/w1700k-elrs",
				.spa_port = 57013,
				.pcap_port = 0,
			},
			[SVC_ESB] = {
				.id = "esb",
				.name = "nRF24 / ESB / XN297",
				.daemon = "w1700k-esbd",
				.description = "126-channel 2.4 GHz GFSK Enhanced ShockBurst & XN297 sniffer",
				.script = "/usr/sbin/w1700k-esb",
				.run_dir = "/run/w1700k-esb",
				.spa_port = 57015,
				.pcap_port = 57014,
			},
			[SVC_ESB_VIDEO] = {
				.id = "esb-video",
				.name = "ESB Video Monitor",
				.daemon = "w1700k-esb-videod",
				.description = "Live 2.4 GHz nRF24/ESB 4:2:0 JPEG video decoder & FHSS monitor (optional companion to w1700k-esbd)",
				.script = "/usr/sbin/w1700k-esb-video",
				.run_dir = "/run/w1700k-esb-video",
				.spa_port = 57017,
				.pcap_port = 0,
			},
			[SVC_DRONEID] = {
				.id = "droneid",
				.name = "DJI OcuSync DroneID",
				.daemon = "w1700k-droneidd",
				.description = "Passive OcuSync OFDM/Turbo RemoteID telemetry & RF classifier",
				.script = "/usr/sbin/w1700k-droneid",
				.run_dir = "/run/w1700k-droneid",
				.spa_port = 57016,
				.pcap_port = 0,
			},
			[SVC_SDR] = {
				.id = "sdr",
				.name = "Wideband SDR IQ Stream",
				.daemon = "w1700k-sdrd",
				.description = "Raw 2.4 / 5 / 6 GHz wideband UDP IQ export (40–320 Msps) for w1700k-stream, w1700k-spectrum, sdr-recv & SoapySDR",
				.script = "/usr/sbin/w1700k-sdr",
				.run_dir = "/run/w1700k-sdr",
				.spa_port = 0,
				.pcap_port = 7700,
			},
			[SVC_TX] = {
				.id = "tx",
				.name = "Full-Duplex 3-Band TX SDR",
				.daemon = "w1700k-txd",
				.description = "Arbitrary-IQ 2.4 / 5 / 6 GHz TX server (TCP/UDP :7701 IQ, TCP :7702 JSON) for GNU Radio & SoapySDR; defaults strictly to on-die loopback (ePA OFF)",
				.script = "/usr/sbin/w1700k-tx",
				.run_dir = "/run/w1700k-tx",
				.spa_port = 7702,
				.pcap_port = 7701,
			},
		},
	};

	if (parse_args(argc, argv, &h.cfg))
		return usage();

	h.addr.sin_family = AF_INET;
	h.addr.sin_port = htons((uint16_t)h.cfg.port);
	if (inet_pton(AF_INET, h.cfg.listen, &h.addr.sin_addr) != 1)
		return usage();
	h.bound_port = h.cfg.port;
	for (int i = 0; i < HTTP_CLIENTS_MAX; i++)
		h.clients[i].fd = -1;
	h.radio_buf = malloc(16384);
	h.svc_buf = malloc(SVC_JSON_MAX);
	h.resp_buf = malloc(RESP_BUF_MAX);
	if (!h.radio_buf || !h.svc_buf || !h.resp_buf) {
		free(h.radio_buf);
		free(h.svc_buf);
		free(h.resp_buf);
		return 1;
	}

	struct sigaction sa = { .sa_handler = on_signal };

	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	listen_on(&h);
	if (h.listener < 0)
		write_hub_status(&h);

	uint64_t last_bind_ms = now_ms();

	cpu_meter_sample(&h.cpu, last_bind_ms);

	while (!stopping) {
		struct pollfd fds[HTTP_CLIENTS_MAX + 2];
		int n = 0;
		uint64_t now = now_ms();

		cpu_meter_tick(&h.cpu, now);

		if (h.listener < 0 && now - last_bind_ms >= REBIND_MS) {
			listen_on(&h);
			last_bind_ms = now;
		}
		if (h.job.active)
			job_step(&h, now);
		if (h.listener >= 0)
			fds[n++] = (struct pollfd){ .fd = h.listener, .events = POLLIN };
		if (h.job.active && h.job.pipe_fd >= 0)
			fds[n++] = (struct pollfd){ .fd = h.job.pipe_fd, .events = POLLIN };
		for (int i = 0; i < HTTP_CLIENTS_MAX; i++) {
			struct http_client *c = &h.clients[i];

			if (c->fd < 0)
				continue;
			short ev = step_client(&h, i, now);

			if (c->fd >= 0 && ev)
				fds[n++] = (struct pollfd){ .fd = c->fd, .events = ev };
		}
		poll(fds, (nfds_t)n, TICK_MS);
		if (h.listener >= 0)
			accept_clients(&h);
	}

	job_abort(&h);
	for (int i = 0; i < HTTP_CLIENTS_MAX; i++)
		if (h.clients[i].fd >= 0)
			close_client(&h, i);
	if (h.listener >= 0)
		close(h.listener);
	if (h.cfg.status_file)
		unlink(h.cfg.status_file);
	if (h.cfg.port_file)
		unlink(h.cfg.port_file);
	free(h.radio_buf);
	free(h.svc_buf);
	free(h.resp_buf);
	return 0;
}
