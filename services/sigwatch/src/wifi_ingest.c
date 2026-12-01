// SPDX-License-Identifier: MIT
/* Tri-band 802.11 PCAPng/PCAP TCP client & PPI/Radiotap/IE/NAN parser for w1700k-sniffd (:57012). */
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "sigwatch.h"

#define WIFI_BUF_INIT 65536u
#define WIFI_BUF_MAX (512u * 1024u)

static uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static enum sw_band freq_to_band(uint16_t freq)
{
	if (freq >= 5925)
		return SW_BAND_6G;
	if (freq >= 4900)
		return SW_BAND_5G;
	return SW_BAND_2G;
}

static uint8_t freq_to_chan(uint16_t freq)
{
	if (freq == 2484)
		return 14;
	if (freq >= 2412 && freq <= 2472)
		return (uint8_t)((freq - 2407) / 5);
	if (freq >= 5180 && freq <= 5885)
		return (uint8_t)((freq - 5000) / 5);
	if (freq >= 5955 && freq <= 7115)
		return (uint8_t)((freq - 5950) / 5);
	return 0;
}

static double decode_fixed3_7(uint32_t v)
{
	return ((double)v - 1800000000.0) * 1e-7;
}

static double decode_fixed6_4(uint32_t v)
{
	return ((double)v - 1800000000.0) * 1e-4;
}

/* Parse PPI header (linktype 192) -> freq_mhz, rssi_dbm, optional GPS, returns header length. */
static size_t parse_ppi(const uint8_t *pkt, size_t len, uint16_t *freq_mhz, int8_t *rssi_dbm, struct sw_gps *gps)
{
	if (len < 8)
		return 0;
	uint16_t hdr_len = rd_le16(pkt + 2);

	if (hdr_len < 8 || hdr_len > len)
		return 0;

	size_t pos = 8;

	while (pos + 4 <= hdr_len) {
		uint16_t ftype = rd_le16(pkt + pos);
		uint16_t flen = rd_le16(pkt + pos + 2);

		pos += 4;
		if (pos + flen > hdr_len)
			break;
		if (ftype == 2 && flen >= 20) {
			/* 802.11-Common: [12..13]=channel freq MHz, [18]=dbm antsignal */
			*freq_mhz = rd_le16(pkt + pos + 12);
			int8_t sig = (int8_t)pkt[pos + 18];

			if (sig != -128)
				*rssi_dbm = sig;
		} else if (ftype == 30002 && flen >= 20) {
			/* PPI-GEOLOCATION GPS tag v2 */
			uint32_t present = rd_le32(pkt + pos + 4);
			size_t g = pos + 8;

			if (present & 0x0001u)
				g += 4; /* flags */
			if ((present & 0x0006u) == 0x0006u && g + 8 <= pos + flen) {
				gps->lat = decode_fixed3_7(rd_le32(pkt + g));
				gps->lon = decode_fixed3_7(rd_le32(pkt + g + 4));
				gps->valid = 1;
				g += 8;
				if ((present & 0x0008u) && g + 4 <= pos + flen)
					gps->alt_m = decode_fixed6_4(rd_le32(pkt + g));
			}
		}
		pos += flen;
	}
	return hdr_len;
}

/* Parse Radiotap header (linktype 127) -> freq_mhz, rssi_dbm, returns header length. */
static size_t parse_radiotap(const uint8_t *pkt, size_t len, uint16_t *freq_mhz, int8_t *rssi_dbm)
{
	if (len < 8 || pkt[0] != 0)
		return 0;
	uint16_t hdr_len = rd_le16(pkt + 2);

	if (hdr_len < 8 || hdr_len > len)
		return 0;

	uint32_t present = rd_le32(pkt + 4);
	size_t off = 8;
	uint32_t ext = present;

	while (ext & (1u << 31)) {
		if (off + 4 > hdr_len)
			return hdr_len;
		ext = rd_le32(pkt + off);
		off += 4;
	}

	if (present & (1u << 0)) { /* TSFT (align 8, len 8) */
		off = (off + 7u) & ~7u;
		off += 8;
	}
	if (present & (1u << 1)) /* Flags (1) */
		off += 1;
	if (present & (1u << 2)) /* Rate (1) */
		off += 1;
	if (present & (1u << 3)) { /* Channel (align 2, len 4) */
		off = (off + 1u) & ~1u;
		if (off + 4 <= hdr_len)
			*freq_mhz = rd_le16(pkt + off);
		off += 4;
	}
	if (present & (1u << 4)) { /* FHSS (align 2, len 2) */
		off = (off + 1u) & ~1u;
		off += 2;
	}
	if (present & (1u << 5)) { /* dBm Antenna Signal (1) */
		if (off + 1 <= hdr_len)
			*rssi_dbm = (int8_t)pkt[off];
		off += 1;
	}
	return hdr_len;
}

/* Parse Wi-Fi NAN Public Action SDF for OpenDroneID (Service ID 88:69:19:9D:92:09). */
static void parse_nan_action(const uint8_t *body, size_t len, struct sw_remote_id *rid)
{
	/* Public Action (0x04), Vendor Specific (0x09), OUI 50:6F:9A, OUI Type 0x13 (NAN SDF) */
	if (len < 10)
		return;
	if (body[0] != 0x04 || body[1] != 0x09)
		return;
	if (body[2] != 0x50 || body[3] != 0x6f || body[4] != 0x9a || body[5] != 0x13)
		return;

	static const uint8_t odid_svc_id[6] = { 0x88, 0x69, 0x19, 0x9d, 0x92, 0x09 };
	size_t pos = 6;

	while (pos + 3 <= len) {
		uint8_t attr_id = body[pos];
		uint16_t attr_len = rd_le16(body + pos + 1);

		pos += 3;
		if (pos + attr_len > len)
			break;
		if (attr_id == 0x03 && attr_len >= 10 && memcmp(body + pos, odid_svc_id, 6) == 0) {
			/* WFA NAN Service Descriptor Attribute (SDA):
			 * [0..5]=svc_id, [6]=inst, [7]=req_inst, [8]=svc_ctrl:
			 *   bit2=matching_filter, bit3=srf, bit4=service_info */
			uint8_t ctrl = body[pos + 8];
			size_t p = pos + 9;

			if (ctrl & (1u << 2)) { /* matching filter present (1-byte len + data) */
				if (p + 1 > pos + attr_len)
					break;
				p += 1u + body[p];
			}
			if (ctrl & (1u << 3)) { /* service response filter present (1-byte len + data) */
				if (p + 1 > pos + attr_len)
					break;
				p += 1u + body[p];
			}
			if ((ctrl & (1u << 4)) && p + 1 <= pos + attr_len) {
				uint8_t silen = body[p++];

				if (p + silen <= pos + attr_len)
					sw_rid_parse_wifi_ie(body + p, silen, rid, "NAN");
			}
		}
		pos += attr_len;
	}
}

int sw_wifi_parse_packet(const uint8_t *pkt, size_t len, uint32_t linktype,
			 const struct sw_gps *opt_gps, uint64_t ts_ms, struct sw_wifi_frame *out)
{
	memset(out, 0, sizeof(*out));
	out->ts_ms = ts_ms;
	out->rssi_dbm = -128;
	out->ssid_len = -1;
	if (opt_gps && opt_gps->valid)
		out->gps = *opt_gps;

	size_t hdr_len = 0;

	if (linktype == 192)
		hdr_len = parse_ppi(pkt, len, &out->freq_mhz, &out->rssi_dbm, &out->gps);
	else if (linktype == 127)
		hdr_len = parse_radiotap(pkt, len, &out->freq_mhz, &out->rssi_dbm);
	else if (linktype == 105)
		hdr_len = 0;
	else
		return 0;

	if (hdr_len >= len)
		return 0;

	const uint8_t *f = pkt + hdr_len;
	size_t flen = len - hdr_len;

	/* Minimum 802.11 management frame header is 24 bytes (excluding optional 4-byte FCS). */
	if (flen < 24)
		return 0;

	uint8_t fc0 = f[0];
	uint8_t ftype = (fc0 >> 2) & 0x03u;
	uint8_t subtype = (fc0 >> 4) & 0x0fu;

	if (ftype != 0)
		return 0; /* Management frames only */

	out->subtype = subtype;
	out->band = freq_to_band(out->freq_mhz);
	out->channel = freq_to_chan(out->freq_mhz);
	memcpy(out->sa, f + 10, 6);
	memcpy(out->bssid, f + 16, 6);

	/* Strip 4-byte FCS if present (w1700k-sniffd always includes FCS on valid frames). */
	size_t body_end = flen >= 28 ? flen - 4 : flen;

	if (subtype == 0x0d) {
		/* Action / NAN */
		if (body_end > 24)
			parse_nan_action(f + 24, body_end - 24, &out->rid);
		return 1;
	}

	size_t ie_off = 0;

	if (subtype == 0x08 || subtype == 0x05)
		ie_off = 24 + 12; /* Beacon / Probe Response: 12-byte fixed params */
	else if (subtype == 0x04)
		ie_off = 24; /* Probe Request */
	else if (subtype == 0x0c || subtype == 0x0a)
		return 1; /* Deauth / Disassoc */
	else
		return 1;

	size_t pos = ie_off;

	while (pos + 2 <= body_end) {
		uint8_t id = f[pos];
		uint8_t ilen = f[pos + 1];

		pos += 2;
		if (pos + ilen > body_end)
			break;
		if (id == 0) {
			/* SSID IE */
			out->ssid_len = ilen;
			size_t c = ilen < sizeof(out->ssid) - 1 ? ilen : sizeof(out->ssid) - 1;
			size_t o = 0;

			for (size_t i = 0; i < c; i++) {
				uint8_t ch = f[pos + i];

				if (ch >= 0x20 && ch < 0x7f)
					out->ssid[o++] = (char)ch;
			}
			out->ssid[o] = '\0';
		} else if (id == 3 && ilen == 1 && out->channel == 0) {
			out->channel = f[pos];
		} else if (id == 221 && ilen >= 5) {
			/* Vendor Specific IE: check ASTM F3411 OpenDroneID (FA:0B:BC, type 0x0D) */
			if (f[pos] == 0xfa && f[pos + 1] == 0x0b && f[pos + 2] == 0xbc && f[pos + 3] == 0x0d)
				sw_rid_parse_wifi_ie(f + pos + 4, ilen - 4, &out->rid,
						     subtype == 0x08 ? "Beacon" : "Probe");
		}
		pos += ilen;
	}
	return 1;
}

/* Parse Kismet GPS custom option (2989, PEN 55922) inside a pcapng EPB. */
static void parse_epb_options(const uint8_t *opt, size_t len, struct sw_gps *gps)
{
	size_t pos = 0;

	while (pos + 4 <= len) {
		uint16_t code = rd_le16(opt + pos);
		uint16_t olen = rd_le16(opt + pos + 2);

		pos += 4;
		if (code == 0)
			break;
		if (pos + olen > len)
			break;
		if (code == 2989 && olen >= 20 && rd_le32(opt + pos) == 55922u && opt[pos + 4] == 0x47) {
			uint32_t present = rd_le32(opt + pos + 8);
			size_t g = pos + 12;

			if ((present & 0x0006u) == 0x0006u && g + 8 <= pos + olen) {
				/* Kismet option order: lon first, then lat */
				gps->lon = decode_fixed3_7(rd_le32(opt + g));
				gps->lat = decode_fixed3_7(rd_le32(opt + g + 4));
				gps->valid = 1;
				g += 8;
				if ((present & 0x0008u) && g + 4 <= pos + olen)
					gps->alt_m = decode_fixed6_4(rd_le32(opt + g));
			}
		}
		pos += (olen + 3u) & ~3u;
	}
}

void sw_wifi_parser_init(struct sw_wifi_parser *p)
{
	memset(p, 0, sizeof(*p));
	p->buf = malloc(WIFI_BUF_INIT);
	p->cap = p->buf ? WIFI_BUF_INIT : 0;
}

void sw_wifi_parser_free(struct sw_wifi_parser *p)
{
	free(p->buf);
	memset(p, 0, sizeof(*p));
}

void sw_wifi_parser_feed(struct sw_wifi_parser *p, struct sw_engine *e, const uint8_t *data, size_t n)
{
	if (!data || !n)
		return;
	if (p->len + n > p->cap) {
		size_t ncap = p->cap ? p->cap * 2 : WIFI_BUF_INIT;

		while (ncap < p->len + n)
			ncap *= 2;
		if (ncap > WIFI_BUF_MAX) {
			/* Overflow protection: reset parser buffer */
			p->len = 0;
			p->format = 0;
			return;
		}
		uint8_t *nb = realloc(p->buf, ncap);

		if (!nb) {
			p->len = 0;
			return;
		}
		p->buf = nb;
		p->cap = ncap;
	}
	memcpy(p->buf + p->len, data, n);
	p->len += n;

	size_t off = 0;

	if (p->format == 0) {
		if (p->len < 4)
			return;
		uint32_t magic = rd_le32(p->buf);

		if (magic == 0x0a0d0d0au) {
			p->format = 1; /* pcapng */
		} else if (magic == 0xa1b2c3d4u || magic == 0xa1b23c4du) {
			if (p->len < 24)
				return;
			p->format = 2; /* classic pcap */
			p->linktype = rd_le32(p->buf + 20);
			off = 24;
		} else {
			p->len = 0;
			return;
		}
	}

	uint64_t batch_ms = sw_now_ms();

	if (p->format == 1) {
		while (off + 12 <= p->len) {
			uint32_t btype = rd_le32(p->buf + off);
			uint32_t blen = rd_le32(p->buf + off + 4);

			if (blen < 12 || blen > WIFI_BUF_MAX || (blen & 3u) != 0) {
				off = p->len;
				p->format = 0;
				break;
			}
			if (off + blen > p->len)
				break;
			if (btype == 0x00000001u && blen >= 20) {
				/* Interface Description Block */
				p->linktype = rd_le16(p->buf + off + 8);
			} else if (btype == 0x00000006u && blen >= 32) {
				/* Enhanced Packet Block */
				uint32_t caplen = rd_le32(p->buf + off + 20);
				size_t pad_cap = ((size_t)caplen + 3u) & ~(size_t)3u;

				if (caplen <= blen - 32u && 28u + pad_cap + 4u <= blen) {
					struct sw_gps opt_gps = { 0 };
					size_t opt_off = 28u + pad_cap;

					if (opt_off + 4u < blen)
						parse_epb_options(p->buf + off + opt_off, blen - 4u - opt_off, &opt_gps);
					struct sw_wifi_frame wf;

					if (sw_wifi_parse_packet(p->buf + off + 28, caplen, p->linktype,
								 &opt_gps, batch_ms, &wf))
						sw_engine_on_wifi(e, &wf);
				}
			}
			off += blen;
		}
	} else if (p->format == 2) {
		while (off + 16 <= p->len) {
			uint32_t caplen = rd_le32(p->buf + off + 8);

			if (caplen > 65536u) {
				off = p->len;
				p->format = 0;
				break;
			}
			if (off + 16u + caplen > p->len)
				break;
			struct sw_wifi_frame wf;

			if (sw_wifi_parse_packet(p->buf + off + 16, caplen, p->linktype, NULL, batch_ms, &wf))
				sw_engine_on_wifi(e, &wf);
			off += 16u + caplen;
		}
	}

	if (off > 0) {
		if (off < p->len)
			memmove(p->buf, p->buf + off, p->len - off);
		p->len -= off;
	}
}

static int tcp_connect(const char *host, int port)
{
	char port_s[16];
	struct addrinfo hints = { 0 }, *res = NULL;

	snprintf(port_s, sizeof(port_s), "%d", port);
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res)
		return -1;

	int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);

	if (fd >= 0) {
		struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };

		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
			close(fd);
			fd = -1;
		}
	}
	freeaddrinfo(res);
	return fd;
}

static void *wifi_thread_fn(void *arg)
{
	struct sw_wifi_thread *wt = arg;
	struct sw_wifi_parser parser;
	uint8_t buf[16384];

	sw_wifi_parser_init(&parser);
	while (!atomic_load(wt->stopping)) {
		int fd = tcp_connect(wt->host, wt->port);

		if (fd < 0) {
			atomic_store(&wt->engine->wifi_connected, 0);
			for (int i = 0; i < 10 && !atomic_load(wt->stopping); i++)
				usleep(100000);
			continue;
		}
		atomic_store(&wt->engine->wifi_connected, 1);
		parser.len = 0;
		parser.format = 0;

		while (!atomic_load(wt->stopping)) {
			struct pollfd pfd = { .fd = fd, .events = POLLIN };
			int r = poll(&pfd, 1, 250);

			if (r < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (r == 0)
				continue;
			ssize_t got = recv(fd, buf, sizeof(buf), 0);

			if (got <= 0)
				break;
			sw_wifi_parser_feed(&parser, wt->engine, buf, (size_t)got);
		}
		close(fd);
		atomic_store(&wt->engine->wifi_connected, 0);
		for (int i = 0; i < 5 && !atomic_load(wt->stopping); i++)
			usleep(100000);
	}
	sw_wifi_parser_free(&parser);
	return NULL;
}

int sw_wifi_start(struct sw_wifi_thread *wt, struct sw_engine *e, const char *host, int port, atomic_int *stopping)
{
	memset(wt, 0, sizeof(*wt));
	wt->engine = e;
	snprintf(wt->host, sizeof(wt->host), "%s", host ? host : "127.0.0.1");
	wt->port = port > 0 ? port : 57012;
	wt->stopping = stopping;
	if (pthread_create(&wt->tid, NULL, wifi_thread_fn, wt) != 0)
		return -1;
	wt->started = 1;
	return 0;
}

void sw_wifi_stop(struct sw_wifi_thread *wt)
{
	if (wt && wt->started) {
		pthread_join(wt->tid, NULL);
		wt->started = 0;
	}
}
