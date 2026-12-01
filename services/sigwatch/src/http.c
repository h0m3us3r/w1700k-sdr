// SPDX-License-Identifier: MIT
/* Single-thread poll() HTTP/1.1 + SSE server for w1700k-sigwatchd (:57018). */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "sigwatch.h"

extern const unsigned char sigwatch_web_index_html[];
extern const size_t sigwatch_web_index_html_len;

#define HTTP_MAX_CLIENTS 24
#define REQ_BUF_SZ 8192
#define RESP_BUF_SZ (256 * 1024)

struct sw_client {
	int fd;
	int is_sse;
	uint64_t last_seq;
	uint64_t last_ms;
	char req[REQ_BUF_SZ];
	size_t req_len;
	uint8_t *resp_heap;
	const uint8_t *resp_ptr;
	size_t resp_len, resp_sent;
};

static void set_nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL, 0);

	if (fl >= 0)
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void client_close(struct sw_client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	free(c->resp_heap);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

static void send_resp(struct sw_client *c, int code, const char *status, const char *ctype,
		      const void *body, size_t blen, int copy_body)
{
	char hdr[512];
	int hlen = snprintf(hdr, sizeof(hdr),
			    "HTTP/1.1 %d %s\r\n"
			    "Content-Type: %s\r\n"
			    "Content-Length: %zu\r\n"
			    "Cache-Control: no-store\r\n"
			    "Connection: close\r\n\r\n",
			    code, status, ctype, blen);

	if (hlen < 0 || (size_t)hlen >= sizeof(hdr)) {
		client_close(c);
		return;
	}
	uint8_t *buf = malloc((size_t)hlen + blen);

	if (!buf) {
		client_close(c);
		return;
	}
	memcpy(buf, hdr, (size_t)hlen);
	if (blen > 0 && body)
		memcpy(buf + hlen, body, blen);
	(void)copy_body;
	c->resp_heap = buf;
	c->resp_ptr = buf;
	c->resp_len = (size_t)hlen + blen;
	c->resp_sent = 0;
}

static void write_status_file(struct sw_engine *e, const struct sw_http_cfg *cfg,
			      char *buf, size_t cap, int sse_clients)
{
	if (!cfg->status_path || !cfg->status_path[0])
		return;
	char listen_s[80];
	struct sw_sb sb;

	snprintf(listen_s, sizeof(listen_s), "%s:%d", cfg->listen, cfg->port);
	sw_sb_init(&sb, buf, cap);
	sw_json_status(e, &sb, listen_s, cfg->wifi_src, cfg->ble_dev, cfg->dfs_dev, sse_clients);

	char tmp[300];

	snprintf(tmp, sizeof(tmp), "%s.tmp", cfg->status_path);
	FILE *f = fopen(tmp, "w");

	if (!f)
		return;
	fwrite(sb.buf, 1, sb.len, f);
	fputc('\n', f);
	fclose(f);
	rename(tmp, cfg->status_path);
}

/* Simple flat JSON field extractor for POST /api/rules & /api/allow */
static int post_get_str(const char *body, const char *key, char *out, size_t cap)
{
	char pat[64];

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(body, pat);

	if (!p)
		return 0;
	p += strlen(pat);
	while (*p && (*p == ' ' || *p == '\t' || *p == ':'))
		p++;
	if (*p != '"')
		return 0;
	p++;
	size_t o = 0;

	while (*p && *p != '"' && o + 1 < cap) {
		if (*p == '\\' && p[1])
			p++;
		out[o++] = *p++;
	}
	out[o] = '\0';
	return 1;
}

static int post_get_int(const char *body, const char *key, int def)
{
	char pat[64];

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(body, pat);

	if (!p)
		return def;
	p += strlen(pat);
	while (*p && (*p == ' ' || *p == '\t' || *p == ':'))
		p++;
	if (*p != '-' && !isdigit((unsigned char)*p))
		return def;
	return atoi(p);
}

static void handle_post_rules(struct sw_engine *e, struct sw_client *c, const char *body)
{
	char action[24] = "add";

	post_get_str(body, "action", action, sizeof(action));

	if (!strcmp(action, "del_rule")) {
		char id[40] = "";

		if (!post_get_str(body, "id", id, sizeof(id)) || sw_engine_del_custom_rule(e, id) != 0) {
			send_resp(c, 400, "Bad Request", "application/json",
				  "{\"ok\":false,\"error\":\"rule not found\"}", 37, 1);
			return;
		}
		send_resp(c, 200, "OK", "application/json", "{\"ok\":true}", 11, 1);
		return;
	}
	if (!strcmp(action, "add_allow")) {
		char val[48] = "", note[48] = "";

		if (!post_get_str(body, "value", val, sizeof(val)) || !val[0]) {
			send_resp(c, 400, "Bad Request", "application/json",
				  "{\"ok\":false,\"error\":\"missing value\"}", 36, 1);
			return;
		}
		post_get_str(body, "note", note, sizeof(note));
		struct sw_allow_entry a = { 0 };
		uint8_t mb[6];
		int mlen = sw_parse_hex_bytes(val, mb, 6);

		if (mlen == 3 || mlen == 6) {
			a.is_mac = 1;
			memcpy(a.mac, mb, (size_t)mlen);
			a.mac_len = mlen;
		} else {
			a.is_mac = 0;
			snprintf(a.text, sizeof(a.text), "%s", val);
		}
		snprintf(a.note, sizeof(a.note), "%s", note);
		if (sw_engine_add_allow(e, &a) != 0) {
			send_resp(c, 400, "Bad Request", "application/json",
				  "{\"ok\":false,\"error\":\"allowlist full\"}", 37, 1);
			return;
		}
		send_resp(c, 200, "OK", "application/json", "{\"ok\":true}", 11, 1);
		return;
	}
	if (!strcmp(action, "del_allow")) {
		int idx = post_get_int(body, "idx", -1);

		if (sw_engine_del_allow(e, idx) != 0) {
			send_resp(c, 400, "Bad Request", "application/json",
				  "{\"ok\":false,\"error\":\"invalid allow index\"}", 42, 1);
			return;
		}
		send_resp(c, 200, "OK", "application/json", "{\"ok\":true}", 11, 1);
		return;
	}

	/* Default: add custom rule */
	char id[40] = "", name[64] = "", cat[24] = "WATCHLIST", tier[16] = "HIGH";
	char kind_s[24] = "", val[64] = "";

	if (!post_get_str(body, "kind", kind_s, sizeof(kind_s)) || !post_get_str(body, "value", val, sizeof(val)) || !val[0]) {
		send_resp(c, 400, "Bad Request", "application/json",
			  "{\"ok\":false,\"error\":\"kind and value required\"}", 46, 1);
		return;
	}
	post_get_str(body, "id", id, sizeof(id));
	post_get_str(body, "name", name, sizeof(name));
	post_get_str(body, "category", cat, sizeof(cat));
	post_get_str(body, "tier", tier, sizeof(tier));

	struct sw_rule r = { 0 };

	snprintf(r.id, sizeof(r.id), "%s", id);
	snprintf(r.name, sizeof(r.name), "%s", name[0] ? name : val);
	r.cat = sw_cat_parse(cat);
	r.tier = sw_tier_parse(tier);
	r.weight = post_get_int(body, "weight", 3);
	if (r.weight < 0) r.weight = 0;
	if (r.weight > 10) r.weight = 10;

	if (!strcmp(kind_s, "oui")) {
		r.kind = SW_MATCH_OUI;
		if (sw_parse_hex_bytes(val, r.bytes, 3) != 3)
			goto bad_val;
	} else if (!strcmp(kind_s, "mac")) {
		r.kind = SW_MATCH_MAC;
		if (sw_parse_hex_bytes(val, r.bytes, 6) != 6)
			goto bad_val;
	} else if (!strcmp(kind_s, "ssid_prefix")) {
		r.kind = SW_MATCH_SSID_PREFIX;
		snprintf(r.text, sizeof(r.text), "%.*s", (int)sizeof(r.text) - 1, val);
	} else if (!strcmp(kind_s, "ssid_sub")) {
		r.kind = SW_MATCH_SSID_SUB;
		snprintf(r.text, sizeof(r.text), "%.*s", (int)sizeof(r.text) - 1, val);
	} else if (!strcmp(kind_s, "ble_name")) {
		r.kind = SW_MATCH_BLE_NAME_SUB;
		snprintf(r.text, sizeof(r.text), "%.*s", (int)sizeof(r.text) - 1, val);
	} else if (!strcmp(kind_s, "ble_uuid16")) {
		r.kind = SW_MATCH_BLE_UUID16;
		unsigned long v = strtoul(val, NULL, 16);

		if (v == 0 || v > 0xfffful)
			goto bad_val;
		r.u16 = (uint16_t)v;
	} else if (!strcmp(kind_s, "ble_company")) {
		r.kind = SW_MATCH_BLE_COMPANY;
		unsigned long v = strtoul(val, NULL, 16);

		if (v == 0 || v > 0xfffful)
			goto bad_val;
		r.u16 = (uint16_t)v;
	} else if (!strcmp(kind_s, "ble_uuid128")) {
		r.kind = SW_MATCH_BLE_UUID128;
		if (sw_parse_hex_bytes(val, r.bytes, 16) != 16)
			goto bad_val;
	} else {
		goto bad_val;
	}

	if (sw_engine_add_custom_rule(e, &r) != 0) {
		send_resp(c, 400, "Bad Request", "application/json",
			  "{\"ok\":false,\"error\":\"rule table full\"}", 38, 1);
		return;
	}
	send_resp(c, 200, "OK", "application/json", "{\"ok\":true}", 11, 1);
	return;

bad_val:
	send_resp(c, 400, "Bad Request", "application/json",
		  "{\"ok\":false,\"error\":\"invalid kind or value\"}", 44, 1);
}

static void handle_request(struct sw_engine *e, const struct sw_http_cfg *cfg,
			   struct sw_client *c, char *work_buf, size_t work_cap, int sse_clients)
{
	char method[8] = "", path[128] = "";

	if (sscanf(c->req, "%7s %127s", method, path) != 2) {
		send_resp(c, 400, "Bad Request", "text/plain", "bad request\n", 12, 1);
		return;
	}

	const char *body = strstr(c->req, "\r\n\r\n");

	body = body ? body + 4 : "";

	if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
		send_resp(c, 200, "OK", "text/html; charset=utf-8",
			  sigwatch_web_index_html, sigwatch_web_index_html_len, 1);
		return;
	}
	if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
		char listen_s[80];
		struct sw_sb sb;

		snprintf(listen_s, sizeof(listen_s), "%s:%d", cfg->listen, cfg->port);
		sw_sb_init(&sb, work_buf, work_cap);
		sw_json_status(e, &sb, listen_s, cfg->wifi_src, cfg->ble_dev, cfg->dfs_dev, sse_clients);
		send_resp(c, 200, "OK", "application/json", sb.buf, sb.len, 1);
		return;
	}
	if (!strcmp(method, "GET") && !strncmp(path, "/api/dfs", 8) &&
	    (path[8] == '\0' || path[8] == '?')) {
		uint64_t since = 0;
		const char *sp = strstr(path, "since=");

		if (sp)
			since = strtoull(sp + 6, NULL, 10);
		struct sw_sb sb;

		sw_sb_init(&sb, work_buf, work_cap);
		sw_json_dfs(e, &sb, since);
		send_resp(c, 200, "OK", "application/json", sb.buf, sb.len, 1);
		return;
	}
	if (!strcmp(method, "POST") && !strcmp(path, "/api/dfs")) {
		char action[24] = "";

		post_get_str(body, "action", action, sizeof(action));
		if (!strcmp(action, "test_pulse")) {
			atomic_store(&e->dfs_req_test_pulse, 1);
			send_resp(c, 200, "OK", "application/json", "{\"ok\":true}", 11, 1);
			return;
		}
		if (!strcmp(action, "tune")) {
			int freq = post_get_int(body, "freq_mhz", -1);

			if (freq != 0 && !(freq >= 5000 && freq <= 6000) && !(freq >= 2400 && freq <= 2484)) {
				send_resp(c, 400, "Bad Request", "application/json",
					  "{\"ok\":false,\"error\":\"freq_mhz must be 0, 2400..2484, or 5000..6000\"}",
					  69, 1);
				return;
			}
			atomic_store(&e->dfs_req_freq, freq);
			char resp[64];
			int rlen = snprintf(resp, sizeof(resp), "{\"ok\":true,\"freq_mhz\":%d}", freq);

			send_resp(c, 200, "OK", "application/json", resp, rlen > 0 ? (size_t)rlen : 0, 1);
			return;
		}
		send_resp(c, 400, "Bad Request", "application/json",
			  "{\"ok\":false,\"error\":\"unknown dfs action\"}", 41, 1);
		return;
	}
	if (!strcmp(method, "GET") && !strncmp(path, "/api/sightings", 14)) {
		int matches_only = strstr(path, "matches=1") != NULL;
		struct sw_sb sb;

		sw_sb_init(&sb, work_buf, work_cap);
		sw_json_sightings(e, &sb, matches_only);
		send_resp(c, 200, "OK", "application/json", sb.buf, sb.len, 1);
		return;
	}
	if (!strcmp(method, "GET") && !strncmp(path, "/api/alerts", 11)) {
		struct sw_sb sb;

		sw_sb_init(&sb, work_buf, work_cap);
		sw_json_alerts(e, &sb, 0);
		send_resp(c, 200, "OK", "application/json", sb.buf, sb.len, 1);
		return;
	}
	if (!strcmp(method, "GET") && !strcmp(path, "/api/rules")) {
		struct sw_sb sb;

		sw_sb_init(&sb, work_buf, work_cap);
		sw_json_rules(e, &sb);
		send_resp(c, 200, "OK", "application/json", sb.buf, sb.len, 1);
		return;
	}
	if (!strcmp(method, "POST") && !strcmp(path, "/api/rules")) {
		handle_post_rules(e, c, body);
		return;
	}
	if (!strcmp(method, "POST") && !strcmp(path, "/api/clear")) {
		sw_engine_clear(e);
		send_resp(c, 200, "OK", "application/json", "{\"ok\":true}", 11, 1);
		return;
	}
	if (!strcmp(method, "GET") && !strcmp(path, "/api/events")) {
		static const char sse_hdr[] =
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: text/event-stream\r\n"
			"Cache-Control: no-cache\r\n"
			"Connection: keep-alive\r\n\r\n";

		ssize_t sw = send(c->fd, sse_hdr, sizeof(sse_hdr) - 1, MSG_NOSIGNAL);
		if (sw != (ssize_t)(sizeof(sse_hdr) - 1)) {
			client_close(c);
			return;
		}
		c->is_sse = 1;
		pthread_mutex_lock(&e->lock);
		c->last_seq = e->alert_seq;
		pthread_mutex_unlock(&e->lock);
		return;
	}

	send_resp(c, 404, "Not Found", "application/json", "{\"error\":\"not found\"}", 21, 1);
}

static void sse_push_updates(struct sw_engine *e, const struct sw_http_cfg *cfg,
			     struct sw_client *clients, char *work_buf, size_t work_cap,
			     int sse_clients, int push_status)
{
	if (sse_clients == 0)
		return;

	char listen_s[80];
	struct sw_sb sb;

	if (push_status) {
		snprintf(listen_s, sizeof(listen_s), "%s:%d", cfg->listen, cfg->port);
		sw_sb_init(&sb, work_buf, work_cap);
		sw_sb_puts(&sb, "event: status\ndata: ");
		sw_json_status(e, &sb, listen_s, cfg->wifi_src, cfg->ble_dev, cfg->dfs_dev, sse_clients);
		sw_sb_puts(&sb, "\n\n");
		for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
			if (!clients[i].is_sse || clients[i].fd < 0)
				continue;
			ssize_t w = send(clients[i].fd, sb.buf, sb.len, MSG_NOSIGNAL);

			if ((w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) ||
			    (w >= 0 && (size_t)w != sb.len))
				client_close(&clients[i]);
		}
	}

	/* Push any new alerts to SSE clients */
	uint64_t cur_seq;

	pthread_mutex_lock(&e->lock);
	cur_seq = e->alert_seq;
	pthread_mutex_unlock(&e->lock);

	for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
		if (!clients[i].is_sse || clients[i].fd < 0 || clients[i].last_seq >= cur_seq)
			continue;
		sw_sb_init(&sb, work_buf, work_cap);
		sw_sb_puts(&sb, "event: alerts\ndata: ");
		sw_json_alerts(e, &sb, clients[i].last_seq);
		sw_sb_puts(&sb, "\n\n");
		ssize_t w = send(clients[i].fd, sb.buf, sb.len, MSG_NOSIGNAL);

		if ((w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) ||
		    (w >= 0 && (size_t)w != sb.len))
			client_close(&clients[i]);
		else if (w > 0)
			clients[i].last_seq = cur_seq;
	}
}

int sw_http_run(struct sw_engine *e, const struct sw_http_cfg *cfg, atomic_int *stopping)
{
	int srv = socket(AF_INET, SOCK_STREAM, 0);

	if (srv < 0)
		return -1;
	int one = 1;

	setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	set_nonblock(srv);

	struct sockaddr_in addr = { 0 };

	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)cfg->port);
	if (inet_pton(AF_INET, cfg->listen, &addr.sin_addr) != 1)
		addr.sin_addr.s_addr = INADDR_ANY;
	if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 16) != 0) {
		close(srv);
		return -1;
	}

	char *work_buf = malloc(RESP_BUF_SZ);

	if (!work_buf) {
		close(srv);
		return -1;
	}

	struct sw_client clients[HTTP_MAX_CLIENTS];

	for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
		memset(&clients[i], 0, sizeof(clients[i]));
		clients[i].fd = -1;
	}

	uint64_t last_tick_ms = 0;

	write_status_file(e, cfg, work_buf, RESP_BUF_SZ, 0);

	while (!atomic_load(stopping)) {
		struct pollfd pfds[HTTP_MAX_CLIENTS + 1];
		int nfds = 0;
		int idx_map[HTTP_MAX_CLIENTS + 1];
		int sse_cnt = 0;

		pfds[nfds].fd = srv;
		pfds[nfds].events = POLLIN;
		idx_map[nfds++] = -1;

		for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
			if (clients[i].fd < 0)
				continue;
			if (clients[i].is_sse)
				sse_cnt++;
			pfds[nfds].fd = clients[i].fd;
			pfds[nfds].events = clients[i].resp_ptr ? POLLOUT : POLLIN;
			idx_map[nfds++] = i;
		}

		int r = poll(pfds, (nfds_t)nfds, sse_cnt > 0 ? 250 : 1000);

		if (r > 0) {
			if (pfds[0].revents & POLLIN) {
				int cfd = accept(srv, NULL, NULL);

				if (cfd >= 0) {
					set_nonblock(cfd);
					int placed = 0;

					for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
						if (clients[i].fd < 0) {
							clients[i].fd = cfd;
							clients[i].last_ms = sw_now_ms();
							placed = 1;
							break;
						}
					}
					if (!placed)
						close(cfd);
				}
			}
			for (int k = 1; k < nfds; k++) {
				int ci = idx_map[k];
				struct sw_client *c = &clients[ci];

				if (c->fd < 0)
					continue;
				if (pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
					client_close(c);
					continue;
				}
				if ((pfds[k].revents & POLLIN) && !c->resp_ptr) {
					if (c->is_sse) {
						char tmp[64];

						if (recv(c->fd, tmp, sizeof(tmp), 0) <= 0)
							client_close(c);
						continue;
					}
					ssize_t g = recv(c->fd, c->req + c->req_len,
							 sizeof(c->req) - 1 - c->req_len, 0);

					if (g <= 0) {
						client_close(c);
						continue;
					}
					c->req_len += (size_t)g;
					c->req[c->req_len] = '\0';
					char *hdr_end = strstr(c->req, "\r\n\r\n");

					if (hdr_end) {
						size_t hdr_sz = (size_t)(hdr_end + 4 - c->req);
						size_t clen = 0;
						const char *cl = strstr(c->req, "Content-Length:");

						if (!cl)
							cl = strstr(c->req, "content-length:");
						if (cl && cl < hdr_end) {
							errno = 0;
							unsigned long v = strtoul(cl + 15, NULL, 10);
							if (errno == ERANGE || v > sizeof(c->req) - 1 - hdr_sz) {
								send_resp(c, 413, "Payload Too Large", "text/plain", "too large\n", 10, 1);
								continue;
							}
							clen = (size_t)v;
						}
						if (c->req_len >= hdr_sz + clen)
							handle_request(e, cfg, c, work_buf, RESP_BUF_SZ, sse_cnt);
					} else if (c->req_len >= sizeof(c->req) - 1) {
						send_resp(c, 413, "Payload Too Large", "text/plain", "too large\n", 10, 1);
					}
				}
				if ((pfds[k].revents & POLLOUT) && c->resp_ptr) {
					ssize_t w = send(c->fd, c->resp_ptr + c->resp_sent,
							 c->resp_len - c->resp_sent, MSG_NOSIGNAL);

					if (w <= 0) {
						if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
							continue;
						client_close(c);
					} else {
						c->resp_sent += (size_t)w;
						if (c->resp_sent >= c->resp_len)
							client_close(c);
					}
				}
			}
		}

		uint64_t now = sw_now_ms();
		for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
			if (clients[i].fd >= 0 && !clients[i].is_sse &&
			    now - clients[i].last_ms > 5000u)
				client_close(&clients[i]);
		}
		int do_status = (now - last_tick_ms >= (sse_cnt > 0 ? 1000u : 2000u));

		if (do_status) {
			last_tick_ms = now;
			sw_engine_tick(e, now);
			write_status_file(e, cfg, work_buf, RESP_BUF_SZ, sse_cnt);
		}
		sse_push_updates(e, cfg, clients, work_buf, RESP_BUF_SZ, sse_cnt, do_status);
	}

	for (int i = 0; i < HTTP_MAX_CLIENTS; i++)
		client_close(&clients[i]);
	free(work_buf);
	close(srv);
	return 0;
}
