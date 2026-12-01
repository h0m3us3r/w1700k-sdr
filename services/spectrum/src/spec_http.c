// SPDX-License-Identifier: MIT
/*
 * Compact non-blocking poll() HTTP/1.1 + SSE server for w1700k-specd.
 * Zero external dependencies; embeds services/spectrum/web/index.html.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "spectrum.h"

extern const unsigned char spec_web_index_html[];
extern const size_t spec_web_index_html_len;

#define HTTP_MAX_CLIENTS   16
#define HTTP_REQ_MAX       4096
#define HTTP_SSE_BUF_CAP   65536
#define HTTP_FRAME_MSG_CAP 8192
#define HTTP_FRAME_B64_CAP 4096
#define HTTP_JSON_BUF_CAP  16384
#define HTTP_PING_MS       15000

struct http_client {
	int fd;
	int is_sse;
	int use_b64;
	char req[HTTP_REQ_MAX];
	size_t req_len;
	const uint8_t *static_ptr;
	uint8_t *heap_buf;
	size_t out_len;
	size_t out_sent;
	char *sse_buf;
	size_t sse_len;
	uint64_t last_tx_ms;
};

struct spec_http {
	int listen_fd;
	int bound_port;
	int wake_pipe[2];
	spec_status_cb on_status;
	spec_control_cb on_control;
	void *cb_ctx;
	pthread_mutex_t lock;
	pthread_mutex_t fmt_lock;
	struct http_client cli[HTTP_MAX_CLIENTS];
	int sse_count;
	char *frame_buf;
	char *frame_buf_b64;
};

static uint64_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void set_nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL, 0);

	if (fl >= 0)
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void close_client_locked(struct spec_http *s, int idx)
{
	struct http_client *c = &s->cli[idx];

	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	if (c->is_sse) {
		c->is_sse = 0;
		if (__atomic_load_n(&s->sse_count, __ATOMIC_RELAXED) > 0)
			__atomic_sub_fetch(&s->sse_count, 1, __ATOMIC_RELAXED);
	}
	free(c->heap_buf);
	free(c->sse_buf);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

struct spec_http *spec_http_new(const char *listen_ip, int port,
				spec_status_cb on_status, spec_control_cb on_control, void *cb_ctx)
{
	struct spec_http *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->listen_fd = -1;
	s->wake_pipe[0] = s->wake_pipe[1] = -1;
	s->on_status = on_status;
	s->on_control = on_control;
	s->cb_ctx = cb_ctx;
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->fmt_lock, NULL);
	for (int i = 0; i < HTTP_MAX_CLIENTS; i++)
		s->cli[i].fd = -1;
	s->frame_buf = malloc(HTTP_FRAME_MSG_CAP);
	s->frame_buf_b64 = malloc(HTTP_FRAME_B64_CAP);
	if (!s->frame_buf || !s->frame_buf_b64)
		goto fail;
	if (pipe(s->wake_pipe) == 0) {
		set_nonblock(s->wake_pipe[0]);
		set_nonblock(s->wake_pipe[1]);
	}

	int fd = socket(AF_INET, SOCK_STREAM, 0);

	if (fd < 0)
		goto fail;
	int one = 1;

	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	set_nonblock(fd);

	struct sockaddr_in sa;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (!listen_ip || !*listen_ip || !strcmp(listen_ip, "0.0.0.0")) {
		sa.sin_addr.s_addr = htonl(INADDR_ANY);
	} else if (inet_pton(AF_INET, listen_ip, &sa.sin_addr) != 1) {
		close(fd);
		goto fail;
	}
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 16) < 0) {
		close(fd);
		goto fail;
	}
	socklen_t slen = sizeof(sa);

	if (getsockname(fd, (struct sockaddr *)&sa, &slen) == 0)
		s->bound_port = ntohs(sa.sin_port);
	else
		s->bound_port = port;
	s->listen_fd = fd;
	return s;

fail:
	spec_http_free(s);
	return NULL;
}

void spec_http_free(struct spec_http *s)
{
	if (!s)
		return;
	pthread_mutex_lock(&s->lock);
	for (int i = 0; i < HTTP_MAX_CLIENTS; i++)
		close_client_locked(s, i);
	pthread_mutex_unlock(&s->lock);
	if (s->listen_fd >= 0)
		close(s->listen_fd);
	if (s->wake_pipe[0] >= 0)
		close(s->wake_pipe[0]);
	if (s->wake_pipe[1] >= 0)
		close(s->wake_pipe[1]);
	pthread_mutex_destroy(&s->fmt_lock);
	pthread_mutex_destroy(&s->lock);
	free(s->frame_buf_b64);
	free(s->frame_buf);
	free(s);
}

int spec_http_bound_port(const struct spec_http *s)
{
	return s ? s->bound_port : 0;
}

int spec_http_client_count(const struct spec_http *s)
{
	if (!s)
		return 0;
	return __atomic_load_n(&s->sse_count, __ATOMIC_RELAXED);
}

static void queue_static_resp(struct http_client *c, int code, const char *status,
			      const char *ctype, const void *body, size_t body_len)
{
	char hdr[512];
	int hlen = snprintf(hdr, sizeof(hdr),
			    "HTTP/1.1 %d %s\r\n"
			    "Content-Type: %s\r\n"
			    "Content-Length: %zu\r\n"
			    "Cache-Control: no-store\r\n"
			    "Access-Control-Allow-Origin: *\r\n"
			    "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
			    "Access-Control-Allow-Headers: Content-Type\r\n"
			    "Connection: close\r\n\r\n",
			    code, status, ctype, body_len);
	if (hlen < 0 || (size_t)hlen >= sizeof(hdr))
		return;
	uint8_t *buf = malloc((size_t)hlen + body_len);

	if (!buf)
		return;
	memcpy(buf, hdr, (size_t)hlen);
	if (body_len && body)
		memcpy(buf + hlen, body, body_len);
	free(c->heap_buf);
	c->heap_buf = buf;
	c->static_ptr = buf;
	c->out_len = (size_t)hlen + body_len;
	c->out_sent = 0;
}

static void sse_append_locked(struct http_client *c, const char *data, size_t len, uint64_t now)
{
	if (!c->sse_buf || !len)
		return;
	/* If client is backed up, drop queued old frames so waterfall stays live. */
	if (c->sse_len + len > HTTP_SSE_BUF_CAP)
		c->sse_len = 0;
	if (len <= HTTP_SSE_BUF_CAP) {
		memcpy(c->sse_buf + c->sse_len, data, len);
		c->sse_len += len;
		c->last_tx_ms = now;
	}
}

static size_t encode_b64(const uint8_t *in, size_t n, char *out, size_t cap)
{
	static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t o = 0;

	for (size_t i = 0; i < n && o + 4 < cap; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16;

		if (i + 1 < n)
			v |= (uint32_t)in[i + 1] << 8;
		if (i + 2 < n)
			v |= (uint32_t)in[i + 2];
		out[o++] = tbl[(v >> 18) & 63u];
		out[o++] = tbl[(v >> 12) & 63u];
		out[o++] = (i + 1 < n) ? tbl[(v >> 6) & 63u] : '=';
		out[o++] = (i + 2 < n) ? tbl[v & 63u] : '=';
	}
	return o;
}

void spec_http_broadcast_frame(struct spec_http *s, const struct spec_frame *f)
{
	if (!s || !f || !s->frame_buf || !s->frame_buf_b64 || spec_http_client_count(s) == 0)
		return;
	int want_json = 0, want_b64 = 0;

	pthread_mutex_lock(&s->lock);
	for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
		if (s->cli[i].fd >= 0 && s->cli[i].is_sse) {
			if (s->cli[i].use_b64)
				want_b64 = 1;
			else
				want_json = 1;
		}
	}
	pthread_mutex_unlock(&s->lock);
	if (!want_json && !want_b64)
		return;

	pthread_mutex_lock(&s->fmt_lock);
	size_t total_json = 0, total_b64 = 0;

	if (want_b64) {
		char *msg = s->frame_buf_b64;
		int hlen = snprintf(msg, HTTP_FRAME_B64_CAP,
				    "event: frame\ndata: {\"band\":%u,\"seq\":%llu,\"ts_ms\":%llu,"
				    "\"start_mhz\":%.2f,\"stop_mhz\":%.2f,\"bins\":%u,\"fft_n\":%u,\"perf\":%d,"
				    "\"min_db\":%.1f,\"step_db\":%.1f,"
				    "\"peak_db\":%.1f,\"floor_db\":%.1f,\"occ_pct\":%.1f,\"sweep_ms\":%.1f,\"b64\":\"",
				    f->band, (unsigned long long)f->seq, (unsigned long long)f->ts_ms,
				    f->start_mhz, f->stop_mhz, f->bins, f->fft_n, f->perf,
				    (double)SPEC_MIN_DB, (double)SPEC_STEP_DB,
				    (double)f->peak_db, (double)f->floor_db, (double)f->occ_pct, (double)f->sweep_ms);
		if (hlen > 0 && (size_t)hlen < HTTP_FRAME_B64_CAP - 32) {
			size_t pos = (size_t)hlen;

			pos += encode_b64(f->q, f->bins, msg + pos, HTTP_FRAME_B64_CAP - pos - 8);
			if (pos + 6 < HTTP_FRAME_B64_CAP) {
				memcpy(msg + pos, "\"}\n\n", 4);
				total_b64 = pos + 4;
			}
		}
	}

	if (want_json) {
		char *msg = s->frame_buf;
		int hlen = snprintf(msg, HTTP_FRAME_MSG_CAP,
				    "event: frame\ndata: {\"band\":%u,\"seq\":%llu,\"ts_ms\":%llu,"
				    "\"start_mhz\":%.2f,\"stop_mhz\":%.2f,\"bins\":%u,\"fft_n\":%u,\"perf\":%d,"
				    "\"min_db\":%.1f,\"step_db\":%.1f,"
				    "\"peak_db\":%.1f,\"floor_db\":%.1f,\"occ_pct\":%.1f,\"sweep_ms\":%.1f,\"q\":[",
				    f->band, (unsigned long long)f->seq, (unsigned long long)f->ts_ms,
				    f->start_mhz, f->stop_mhz, f->bins, f->fft_n, f->perf,
				    (double)SPEC_MIN_DB, (double)SPEC_STEP_DB,
				    (double)f->peak_db, (double)f->floor_db, (double)f->occ_pct, (double)f->sweep_ms);
		if (hlen > 0 && (size_t)hlen < HTTP_FRAME_MSG_CAP - 32) {
			size_t pos = (size_t)hlen;

			for (uint32_t i = 0; i < f->bins && pos + 8 < HTTP_FRAME_MSG_CAP; i++) {
				if (i)
					msg[pos++] = ',';
				unsigned int q = f->q[i];

				if (q >= 100u) {
					msg[pos++] = (char)('0' + q / 100u);
					q %= 100u;
					msg[pos++] = (char)('0' + q / 10u);
					msg[pos++] = (char)('0' + q % 10u);
				} else if (q >= 10u) {
					msg[pos++] = (char)('0' + q / 10u);
					msg[pos++] = (char)('0' + q % 10u);
				} else {
					msg[pos++] = (char)('0' + q);
				}
			}
			if (pos + 5 < HTTP_FRAME_MSG_CAP) {
				memcpy(msg + pos, "]}\n\n", 4);
				total_json = pos + 4;
			}
		}
	}

	uint64_t now = mono_ms();

	pthread_mutex_lock(&s->lock);
	for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
		if (s->cli[i].fd >= 0 && s->cli[i].is_sse) {
			if (s->cli[i].use_b64 && total_b64)
				sse_append_locked(&s->cli[i], s->frame_buf_b64, total_b64, now);
			else if (!s->cli[i].use_b64 && total_json)
				sse_append_locked(&s->cli[i], s->frame_buf, total_json, now);
		}
	}
	pthread_mutex_unlock(&s->lock);
	pthread_mutex_unlock(&s->fmt_lock);
	if (s->wake_pipe[1] >= 0) {
		char b = 1;

		(void)!write(s->wake_pipe[1], &b, 1);
	}
}

static void handle_request(struct spec_http *s, int idx)
{
	struct http_client *c = &s->cli[idx];
	char method[16] = "", path[128] = "";

	if (sscanf(c->req, "%15s %127s", method, path) != 2) {
		queue_static_resp(c, 400, "Bad Request", "text/plain", "bad request\n", 12);
		return;
	}
	char *q = strchr(path, '?');
	const char *query = "";

	if (q) {
		*q = '\0';
		query = q + 1;
	}
	if (!strcmp(method, "OPTIONS")) {
		queue_static_resp(c, 204, "No Content", "text/plain", "", 0);
		return;
	}
	if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
		queue_static_resp(c, 200, "OK", "text/html; charset=utf-8",
				  spec_web_index_html, spec_web_index_html_len);
		return;
	}
	if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
		char body[HTTP_JSON_BUF_CAP];
		int n = s->on_status ? s->on_status(s->cb_ctx, body, sizeof(body)) : -1;

		if (n > 0)
			queue_static_resp(c, 200, "OK", "application/json", body, (size_t)n);
		else
			queue_static_resp(c, 500, "Internal Server Error", "application/json",
					  "{\"error\":\"status failed\"}\n", 26);
		return;
	}
	if (!strcmp(method, "GET") && !strcmp(path, "/events")) {
		static const char sse_hdr[] =
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: text/event-stream\r\n"
			"Cache-Control: no-cache\r\n"
			"Access-Control-Allow-Origin: *\r\n"
			"Connection: keep-alive\r\n\r\n"
			": connected\n\n";
		char *sse_buf = malloc(HTTP_SSE_BUF_CAP);
		pthread_mutex_lock(&s->lock);
		if (!sse_buf) {
			close_client_locked(s, idx);
			pthread_mutex_unlock(&s->lock);
			return;
		}
		c->sse_buf = sse_buf;
		c->sse_len = 0;
		c->use_b64 = strstr(query, "fmt=b64") != NULL;
		c->last_tx_ms = mono_ms();
		sse_append_locked(c, sse_hdr, sizeof(sse_hdr) - 1, c->last_tx_ms);
		c->is_sse = 1;
		__atomic_add_fetch(&s->sse_count, 1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&s->lock);
		return;
	}
	if (!strcmp(method, "POST") && !strcmp(path, "/api/control")) {
		const char *body = strstr(c->req, "\r\n\r\n");

		body = body ? body + 4 : "";
		char resp[1024];
		int rc = s->on_control ? s->on_control(s->cb_ctx, body, resp, sizeof(resp)) : -1;

		if (rc == 0)
			queue_static_resp(c, 200, "OK", "application/json", resp, strlen(resp));
		else
			queue_static_resp(c, 400, "Bad Request", "application/json",
					  resp[0] ? resp : "{\"ok\":false}\n",
					  resp[0] ? strlen(resp) : 13);
		return;
	}
	queue_static_resp(c, 404, "Not Found", "application/json", "{\"error\":\"not found\"}\n", 22);
}

static size_t parse_content_length(const char *req, const char *hdr_end)
{
	const char *p = req;

	while (p < hdr_end) {
		const char *eol = strstr(p, "\r\n");

		if (!eol || eol > hdr_end)
			break;
		if (strncasecmp(p, "Content-Length:", 15) == 0)
			return (size_t)strtoul(p + 15, NULL, 10);
		p = eol + 2;
	}
	return 0;
}

int spec_http_poll(struct spec_http *s, int timeout_ms)
{
	struct pollfd pfds[HTTP_MAX_CLIENTS + 2];
	int map_idx[HTTP_MAX_CLIENTS + 2];
	int nfds = 0;

	if (!s || s->listen_fd < 0)
		return -1;
	pfds[nfds].fd = s->listen_fd;
	pfds[nfds].events = POLLIN;
	map_idx[nfds++] = -1;
	if (s->wake_pipe[0] >= 0) {
		pfds[nfds].fd = s->wake_pipe[0];
		pfds[nfds].events = POLLIN;
		map_idx[nfds++] = -2;
	}

	pthread_mutex_lock(&s->lock);
	uint64_t now = mono_ms();

	for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
		struct http_client *c = &s->cli[i];

		if (c->fd < 0)
			continue;
		if (c->is_sse && c->sse_len == 0 && now - c->last_tx_ms >= HTTP_PING_MS)
			sse_append_locked(c, ": ping\n\n", 8, now);
		short ev = POLLIN;

		if ((!c->is_sse && c->out_sent < c->out_len) || (c->is_sse && c->sse_len > 0))
			ev |= POLLOUT;
		pfds[nfds].fd = c->fd;
		pfds[nfds].events = ev;
		map_idx[nfds++] = i;
	}
	pthread_mutex_unlock(&s->lock);

	int rc = poll(pfds, (nfds_t)nfds, timeout_ms);

	if (rc <= 0)
		return rc;

	pthread_mutex_lock(&s->lock);
	for (int k = 0; k < nfds; k++) {
		if (!pfds[k].revents)
			continue;
		int idx = map_idx[k];

		if (idx == -2) {
			char drain[64];

			while (read(s->wake_pipe[0], drain, sizeof(drain)) > 0)
				;
			continue;
		}
		if (idx == -1) {
			for (;;) {
				int cfd = accept(s->listen_fd, NULL, NULL);

				if (cfd < 0)
					break;
				int slot = -1;

				for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
					if (s->cli[i].fd < 0) {
						slot = i;
						break;
					}
				}
				if (slot < 0) {
					close(cfd);
					continue;
				}
				int one = 1;

				setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
				set_nonblock(cfd);
				memset(&s->cli[slot], 0, sizeof(s->cli[slot]));
				s->cli[slot].fd = cfd;
			}
			continue;
		}
		struct http_client *c = &s->cli[idx];

		if (c->fd < 0)
			continue;
		if (pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			close_client_locked(s, idx);
			continue;
		}
		if (pfds[k].revents & POLLIN) {
			if (c->is_sse) {
				char sink[64];
				ssize_t n = recv(c->fd, sink, sizeof(sink), 0);

				if (n <= 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
					close_client_locked(s, idx);
					continue;
				}
			} else if (c->out_len == 0) {
				ssize_t n = recv(c->fd, c->req + c->req_len, sizeof(c->req) - 1 - c->req_len, 0);

				if (n <= 0) {
					if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
						close_client_locked(s, idx);
					continue;
				}
				c->req_len += (size_t)n;
				c->req[c->req_len] = '\0';
				const char *hdr_end = strstr(c->req, "\r\n\r\n");

				if (hdr_end) {
					size_t clen = parse_content_length(c->req, hdr_end);
					size_t hlen = (size_t)((hdr_end + 4) - c->req);

					if (clen > sizeof(c->req) - 1 - hlen) {
						queue_static_resp(c, 413, "Payload Too Large", "text/plain",
								  "too large\n", 10);
					} else if (c->req_len >= hlen + clen) {
						c->req[hlen + clen] = '\0';
						/* Release lock while invoking status/control callbacks. */
						pthread_mutex_unlock(&s->lock);
						handle_request(s, idx);
						pthread_mutex_lock(&s->lock);
						if (c->fd < 0)
							continue;
					}
				} else if (c->req_len >= sizeof(c->req) - 1) {
					queue_static_resp(c, 413, "Payload Too Large", "text/plain", "too large\n", 10);
				}
			}
		}
		if (c->fd >= 0 && ((pfds[k].revents & POLLOUT) || c->out_len > 0 || c->sse_len > 0)) {
			if (c->is_sse && c->sse_len > 0) {
				ssize_t n = send(c->fd, c->sse_buf, c->sse_len, MSG_NOSIGNAL);

				if (n > 0) {
					if ((size_t)n < c->sse_len)
						memmove(c->sse_buf, c->sse_buf + n, c->sse_len - (size_t)n);
					c->sse_len -= (size_t)n;
				} else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
					close_client_locked(s, idx);
				}
			} else if (!c->is_sse && c->out_sent < c->out_len) {
				ssize_t n = send(c->fd, c->static_ptr + c->out_sent,
						 c->out_len - c->out_sent, MSG_NOSIGNAL);

				if (n > 0) {
					c->out_sent += (size_t)n;
					if (c->out_sent >= c->out_len)
						close_client_locked(s, idx);
				} else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
					close_client_locked(s, idx);
				}
			}
		}
	}
	pthread_mutex_unlock(&s->lock);
	return rc;
}
