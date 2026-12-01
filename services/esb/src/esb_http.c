// SPDX-License-Identifier: MIT
/* Self-contained single-thread poll() HTTP/1.1 + SSE server (esb.h).
 * Zero external libraries (no libmicrohttpd, no mongoose).
 *
 * Routes:
 *   GET  /             embedded SPA (compiled in from esb/web/index.html)
 *   GET  /events       text/event-stream JSON packet/device events
 *   GET  /api/status   JSON status snapshot
 *   GET  /api/devices  JSON confirmed device summary
 *   GET|POST /api/control  runtime controls (payloads, xn297, legacy, crc8, gain, clear)
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "esb.h"

#define HTTP_CLIENTS_MAX 32
#define TICK_MS 20
#define REBIND_MS 1000
#define KEEPALIVE_MS 15000
#define REQ_TIMEOUT_MS 5000
#define THREAD_STACK_BYTES (1u << 20)
#define REQ_BUF_MAX 4096
#define RESP_BUF_MAX 131072

enum client_mode {
	CLI_REQ = 0,
	CLI_RESP,
	CLI_SSE
};

struct http_client {
	int fd;
	enum client_mode mode;
	char req[REQ_BUF_MAX];
	size_t req_len;
	uint64_t req_start_ms;
	const uint8_t *resp_ptr;
	uint8_t *resp_heap;
	size_t resp_len, resp_sent;
	char sse_hdr[256];
	size_t sse_hdr_len, sse_hdr_sent;
	uint64_t ring_at;
	uint64_t last_send_ms;
};

struct esb_http {
	struct sockaddr_in addr;
	uint8_t *ring;
	size_t cap;
	_Atomic uint64_t end;
	pthread_mutex_t lock;
	pthread_t thread;
	int listener, started;
	atomic_int listening, stopping, bound_port, flush_ms;
	esb_json_fn on_status, on_devices;
	esb_control_fn on_control;
	void *ctx;
	struct http_client clients[HTTP_CLIENTS_MAX];
	_Atomic uint64_t requests, sse_accepted, sse_dropped, bytes_sent;
	atomic_int sse_connected;
};

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
}

struct esb_http *esb_http_new(const char *address, int port, size_t ring_bytes,
			      esb_json_fn on_status, esb_json_fn on_devices,
			      esb_control_fn on_control, void *ctx)
{
	struct esb_http *h = calloc(1, sizeof(*h));

	if (!h || ring_bytes < 4096 || (ring_bytes & (ring_bytes - 1)))
		goto fail;
	h->addr.sin_family = AF_INET;
	h->addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, address, &h->addr.sin_addr) != 1)
		goto fail;
	h->ring = malloc(ring_bytes);
	if (!h->ring)
		goto fail;
	h->cap = ring_bytes;
	h->listener = -1;
	h->on_status = on_status;
	h->on_devices = on_devices;
	h->on_control = on_control;
	h->ctx = ctx;
	atomic_store(&h->bound_port, port);
	pthread_mutex_init(&h->lock, NULL);
	for (int i = 0; i < HTTP_CLIENTS_MAX; i++)
		h->clients[i].fd = -1;
	return h;
fail:
	free(h);
	return NULL;
}

int esb_http_has_clients(const struct esb_http *h)
{
	return h ? (atomic_load_explicit(&h->sse_connected, memory_order_relaxed) > 0) : 0;
}

void esb_http_emit(struct esb_http *h, const char *json, size_t len)
{
	const char prefix[] = "data: ";
	const char suffix[] = "\n\n";
	size_t total = (sizeof(prefix) - 1) + len + (sizeof(suffix) - 1);

	if (!h || !len || total > h->cap / 2)
		return;
	pthread_mutex_lock(&h->lock);
	uint64_t end = atomic_load(&h->end);
	const uint8_t *parts[3] = { (const uint8_t *)prefix, (const uint8_t *)json, (const uint8_t *)suffix };
	size_t lens[3] = { sizeof(prefix) - 1, len, sizeof(suffix) - 1 };

	for (int p = 0; p < 3; p++) {
		size_t at = (size_t)(end & (h->cap - 1));
		size_t first = lens[p] < h->cap - at ? lens[p] : h->cap - at;

		memcpy(h->ring + at, parts[p], first);
		memcpy(h->ring, parts[p] + first, lens[p] - first);
		end += lens[p];
	}
	atomic_store(&h->end, end);
	pthread_mutex_unlock(&h->lock);
}

static void listen_on(struct esb_http *h)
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
		atomic_store(&h->bound_port, (int)ntohs(bound.sin_port));
	h->listener = fd;
	atomic_store(&h->listening, 1);
}

static void close_client(struct esb_http *h, struct http_client *c)
{
	if (c->mode == CLI_SSE)
		atomic_fetch_sub(&h->sse_connected, 1);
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
		return;
	}
	uint8_t *buf = malloc((size_t)hlen + body_len);

	if (!buf) {
		c->resp_ptr = NULL;
		c->resp_len = 0;
		c->mode = CLI_RESP;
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
}

static void serve_json_cb(struct http_client *c, esb_json_fn fn, void *ctx)
{
	char *body = malloc(RESP_BUF_MAX);
	int blen = 0;

	if (body && fn)
		blen = fn(ctx, body, RESP_BUF_MAX);
	else if (body)
		blen = snprintf(body, RESP_BUF_MAX, "{}");
	if (blen < 0)
		blen = 0;
	else if (blen >= RESP_BUF_MAX)
		blen = RESP_BUF_MAX - 1;
	set_response(c, 200, "OK", "application/json", (const uint8_t *)(body ? body : "{}"),
		     body ? (size_t)blen : 2);
	free(body);
}

static void handle_request(struct esb_http *h, struct http_client *c)
{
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
	atomic_fetch_add(&h->requests, 1);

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
		return;
	}

	if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
		set_response(c, 200, "OK", "text/html; charset=utf-8", esb_web_index_html, esb_web_index_html_len);
		return;
	}

	if (!strcmp(method, "GET") && !strcmp(path, "/events")) {
		int n = snprintf(c->sse_hdr, sizeof(c->sse_hdr),
				 "HTTP/1.1 200 OK\r\n"
				 "Content-Type: text/event-stream\r\n"
				 "Cache-Control: no-cache\r\n"
				 "Connection: keep-alive\r\n"
				 "Access-Control-Allow-Origin: *\r\n\r\n"
				 ": connected\n\n");

		c->sse_hdr_len = (n > 0 && (size_t)n < sizeof(c->sse_hdr)) ? (size_t)n : sizeof(c->sse_hdr) - 1;
		c->sse_hdr_sent = 0;
		c->ring_at = atomic_load(&h->end);
		c->last_send_ms = now_ms();
		c->mode = CLI_SSE;
		atomic_fetch_add(&h->sse_accepted, 1);
		atomic_fetch_add(&h->sse_connected, 1);
		return;
	}

	if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
		serve_json_cb(c, h->on_status, h->ctx);
		return;
	}

	if (!strcmp(method, "GET") && !strcmp(path, "/api/devices")) {
		serve_json_cb(c, h->on_devices, h->ctx);
		return;
	}

	if ((!strcmp(method, "POST") || !strcmp(method, "GET")) && !strcmp(path, "/api/control")) {
		const char *body_in = hdr_end + 4;
		char resp[2048] = "{\"ok\":false,\"error\":\"no handler\"}";
		int code = 500;

		if (h->on_control)
			code = h->on_control(h->ctx, method, body_in, resp, sizeof(resp));
		set_response(c, code, code == 200 ? "OK" : "Bad Request", "application/json",
			     (const uint8_t *)resp, strlen(resp));
		return;
	}

	const char *nf = "{\"error\":\"not found\"}\n";

	set_response(c, 404, "Not Found", "application/json", (const uint8_t *)nf, strlen(nf));
}

/* Parse Content-Length anchored to header line boundaries. Returns 0 if absent/valid, -1 if malformed. */
static int parse_content_length(const char *req, const char *hdr_end, size_t *out)
{
	*out = 0;
	const char *line = strstr(req, "\r\n");

	while (line && line < hdr_end) {
		line += 2;
		if (line >= hdr_end)
			break;
		const char *eol = strstr(line, "\r\n");

		if (!eol || eol > hdr_end)
			eol = hdr_end;
		if ((size_t)(eol - line) >= 15 && strncasecmp(line, "Content-Length:", 15) == 0) {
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
			*out = val;
			return 0;
		}
		line = eol;
	}
	return 0;
}

static int step_client(struct esb_http *h, struct http_client *c, uint64_t now)
{
	if (c->mode == CLI_REQ) {
		if (now - c->req_start_ms >= REQ_TIMEOUT_MS) {
			close_client(h, c);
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

				if (parse_content_length(c->req, hdr_end, &content_len) < 0) {
					set_response(c, 400, "Bad Request", "text/plain",
						     (const uint8_t *)"bad content-length\n", 19);
				} else if (content_len > sizeof(c->req) - 1 - hdr_len) {
					set_response(c, 413, "Payload Too Large", "text/plain",
						     (const uint8_t *)"too large\n", 10);
				} else if (have_body >= content_len) {
					handle_request(h, c);
				}
			} else if (c->req_len >= sizeof(c->req) - 1) {
				set_response(c, 413, "Payload Too Large", "text/plain",
					     (const uint8_t *)"too large\n", 10);
			}
		} else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
			close_client(h, c);
			return 0;
		}
	}

	if (c->mode == CLI_RESP) {
		if (now >= c->req_start_ms && now - c->req_start_ms >= 15000ull) {
			close_client(h, c);
			return 0;
		}
		while (c->resp_sent < c->resp_len) {
			ssize_t n = send(c->fd, c->resp_ptr + c->resp_sent, c->resp_len - c->resp_sent, MSG_NOSIGNAL);

			if (n <= 0) {
				if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
					return 1;
				close_client(h, c);
				return 0;
			}
			c->resp_sent += (size_t)n;
			atomic_fetch_add(&h->bytes_sent, (uint64_t)n);
		}
		close_client(h, c);
		return 0;
	}

	if (c->mode == CLI_SSE) {
		uint8_t scrap[128];
		ssize_t rn;

		while ((rn = recv(c->fd, scrap, sizeof(scrap), 0)) > 0)
			;
		if (rn == 0 || (rn < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
			close_client(h, c);
			return 0;
		}
		while (c->sse_hdr_sent < c->sse_hdr_len) {
			ssize_t n = send(c->fd, c->sse_hdr + c->sse_hdr_sent,
					 c->sse_hdr_len - c->sse_hdr_sent, MSG_NOSIGNAL);

			if (n <= 0) {
				if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
					return 1;
				close_client(h, c);
				return 0;
			}
			c->sse_hdr_sent += (size_t)n;
			atomic_fetch_add(&h->bytes_sent, (uint64_t)n);
		}
		for (;;) {
			uint8_t chunk[4096];
			size_t take = 0;
			int overflowed = 0;

			pthread_mutex_lock(&h->lock);
			uint64_t end = atomic_load(&h->end);

			if (end - c->ring_at > h->cap) {
				overflowed = 1;
			} else if (end > c->ring_at) {
				size_t avail = (size_t)(end - c->ring_at);
				size_t at = (size_t)(c->ring_at & (h->cap - 1));

				take = avail < sizeof(chunk) ? avail : sizeof(chunk);
				size_t first = take < h->cap - at ? take : h->cap - at;

				memcpy(chunk, h->ring + at, first);
				if (take > first)
					memcpy(chunk + first, h->ring, take - first);
			}
			pthread_mutex_unlock(&h->lock);

			if (overflowed) {
				atomic_fetch_add(&h->sse_dropped, 1);
				close_client(h, c);
				return 0;
			}
			if (take == 0) {
				if (now - c->last_send_ms >= KEEPALIVE_MS) {
					const char ka[] = ": keepalive\n\n";
					ssize_t n = send(c->fd, ka, sizeof(ka) - 1, MSG_NOSIGNAL);

					if (n == (ssize_t)(sizeof(ka) - 1)) {
						c->last_send_ms = now;
						atomic_fetch_add(&h->bytes_sent, (uint64_t)n);
					} else if (n > 0) {
						/* Partial keepalive would corrupt next SSE event framing; drop cleanly. */
						close_client(h, c);
						return 0;
					} else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
						close_client(h, c);
						return 0;
					}
				}
				return 0;
			}
			ssize_t n = send(c->fd, chunk, take, MSG_NOSIGNAL);

			if (n <= 0) {
				if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
					return 1;
				close_client(h, c);
				return 0;
			}
			c->ring_at += (uint64_t)n;
			c->last_send_ms = now;
			atomic_fetch_add(&h->bytes_sent, (uint64_t)n);
			if ((size_t)n < take)
				return 1;
		}
	}
	return 0;
}

static void accept_clients(struct esb_http *h)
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
		c->req_start_ms = now_ms();
	}
}

static int caught_up(struct esb_http *h)
{
	uint64_t end = atomic_load(&h->end);

	for (int i = 0; i < HTTP_CLIENTS_MAX; i++) {
		struct http_client *c = &h->clients[i];

		if (c->fd < 0)
			continue;
		if (c->mode == CLI_RESP && c->resp_sent < c->resp_len)
			return 0;
		if (c->mode == CLI_SSE && (c->ring_at != end || c->sse_hdr_sent < c->sse_hdr_len))
			return 0;
	}
	return 1;
}

static void *serve_main(void *arg)
{
	struct esb_http *h = arg;
	int since_bind = REBIND_MS;
	uint64_t flush_until = 0;

	/* Keep HTTP/SSE responsive even if DSP workers are busy. */
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5);
	for (;;) {
		struct pollfd fds[HTTP_CLIENTS_MAX + 1];
		int n = 0;
		uint64_t now = now_ms();
		int stopping = atomic_load(&h->stopping);

		if (stopping) {
			if (!flush_until)
				flush_until = now + (uint64_t)atomic_load(&h->flush_ms);
		}
		if (!stopping && h->listener < 0 && since_bind >= REBIND_MS) {
			listen_on(h);
			since_bind = 0;
		}
		if (!stopping && h->listener >= 0)
			fds[n++] = (struct pollfd){ .fd = h->listener, .events = POLLIN };
		for (int i = 0; i < HTTP_CLIENTS_MAX; i++) {
			struct http_client *c = &h->clients[i];

			if (c->fd < 0)
				continue;
			int want_out = step_client(h, c, now);

			if (c->fd >= 0)
				fds[n++] = (struct pollfd){ .fd = c->fd, .events = (short)(POLLIN | (want_out ? POLLOUT : 0)) };
		}
		if (stopping && (caught_up(h) || now >= flush_until))
			break;
		poll(fds, (nfds_t)n, TICK_MS);
		since_bind += TICK_MS;
		if (!stopping && h->listener >= 0)
			accept_clients(h);
	}
	return NULL;
}

int esb_http_start(struct esb_http *h)
{
	pthread_attr_t attr;
	int rc;

	listen_on(h);
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, THREAD_STACK_BYTES);
	rc = pthread_create(&h->thread, &attr, serve_main, h);
	pthread_attr_destroy(&attr);
	if (rc) {
		if (h->listener >= 0) {
			close(h->listener);
			h->listener = -1;
			atomic_store(&h->listening, 0);
		}
		return -1;
	}
	h->started = 1;
	return 0;
}

void esb_http_stop(struct esb_http *h, int flush_ms)
{
	if (!h)
		return;
	if (h->started) {
		atomic_store(&h->flush_ms, flush_ms > 0 ? flush_ms : 0);
		atomic_store(&h->stopping, 1);
		pthread_join(h->thread, NULL);
	}
	for (int i = 0; i < HTTP_CLIENTS_MAX; i++)
		if (h->clients[i].fd >= 0)
			close_client(h, &h->clients[i]);
	if (h->listener >= 0) {
		close(h->listener);
		h->listener = -1;
		atomic_store(&h->listening, 0);
	}
	pthread_mutex_destroy(&h->lock);
	free(h->ring);
	free(h);
}

void esb_http_stats(struct esb_http *h, struct esb_http_stats *out)
{
	out->listening = atomic_load(&h->listening);
	out->sse_clients = atomic_load(&h->sse_connected);
	out->requests = atomic_load(&h->requests);
	out->sse_accepted = atomic_load(&h->sse_accepted);
	out->sse_dropped = atomic_load(&h->sse_dropped);
	out->bytes_sent = atomic_load(&h->bytes_sent);
}

int esb_http_port(struct esb_http *h)
{
	return atomic_load(&h->bound_port);
}
