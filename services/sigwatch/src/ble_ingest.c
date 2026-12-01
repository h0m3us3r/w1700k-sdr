// SPDX-License-Identifier: MIT
/* Strictly passive EFR32MG21 BLE scanner over Silicon Labs BGAPI (/dev/ttyS1, stack 6.2.0).
 *
 * Uses sl_bt_scanner_set_parameters(mode=0 [PASSIVE], interval=0x00a0, window=0x00a0)
 * and sl_bt_scanner_start(phy=1 [1M], discover=2 [observation]) -> zero SCAN_REQ TX!
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "sigwatch.h"

#define BGAPI_CMD 0x20u
#define BGAPI_EVT 0xa0u
#define BGAPI_CLS_SYS 0x01u
#define BGAPI_CMD_HELLO 0x00u
#define BGAPI_CMD_GET_VER 0x1bu
#define BGAPI_CLS_SCAN 0x05u
#define BGAPI_CMD_SCAN_START 0x03u
#define BGAPI_CMD_SCAN_STOP 0x05u
#define BGAPI_CMD_SCAN_PARAMS 0x06u
#define BGAPI_EVT_SCAN_LEGACY 0x00u
#define BGAPI_EVT_SCAN_EXT 0x02u

static uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void parse_ad_structures(const uint8_t *ad, size_t len, struct sw_ble_adv *out)
{
	size_t pos = 0;

	while (pos < len) {
		uint8_t elen = ad[pos++];

		if (elen == 0 || pos + elen > len)
			break;
		uint8_t etype = ad[pos];
		const uint8_t *val = ad + pos + 1;
		size_t vlen = elen - 1u;

		switch (etype) {
		case 0x02: /* Incomplete 16-bit Service UUIDs */
		case 0x03: /* Complete 16-bit Service UUIDs */
			for (size_t i = 0; i + 2 <= vlen && out->n_uuid16 < SW_MAX_UUID16; i += 2)
				out->uuid16[out->n_uuid16++] = rd_le16(val + i);
			break;
		case 0x06: /* Incomplete 128-bit Service UUIDs */
		case 0x07: /* Complete 128-bit Service UUIDs */
			for (size_t i = 0; i + 16 <= vlen && out->n_uuid128 < SW_MAX_UUID128; i += 16) {
				/* BLE AD transmits 128-bit UUIDs little-endian -> store in canonical big-endian order */
				for (int b = 0; b < 16; b++)
					out->uuid128[out->n_uuid128][b] = val[i + 15 - b];
				out->n_uuid128++;
			}
			break;
		case 0x08: /* Shortened Local Name */
		case 0x09: /* Complete Local Name */
			if (vlen > 0 && (etype == 0x09 || !out->name[0])) {
				size_t o = 0;

				for (size_t i = 0; i < vlen && o + 1 < sizeof(out->name); i++) {
					if (val[i] >= 0x20 && val[i] < 0x7f)
						out->name[o++] = (char)val[i];
				}
				out->name[o] = '\0';
			}
			break;
		case 0x16: /* Service Data - 16-bit UUID */
			if (vlen >= 2) {
				uint16_t u16 = rd_le16(val);

				if (out->n_uuid16 < SW_MAX_UUID16)
					out->uuid16[out->n_uuid16++] = u16;
				out->has_svc_data16 = 1;
				out->svc_data_uuid16 = u16;
				size_t dlen = vlen - 2u;

				if (dlen > sizeof(out->svc_data))
					dlen = sizeof(out->svc_data);
				memcpy(out->svc_data, val + 2, dlen);
				out->svc_data_len = (int)dlen;

				/* ASTM F3411 / OpenDroneID BLE Service Data (0xFFFA) */
				if (u16 == 0xfffau)
					sw_rid_parse_ble_svc(val + 2, vlen - 2u, &out->rid);
				/* Google FastPair (0xFE2C) rapid spam check when random MAC */
				if (u16 == 0xfe2cu && out->addr_type == 1 && vlen == 5)
					out->ble_spam_candidate = 1;
			}
			break;
		case 0xff: /* Manufacturer Specific Data */
			if (vlen >= 2) {
				uint16_t cid = rd_le16(val);

				out->has_company = 1;
				out->company_id = cid;
				size_t mlen = vlen - 2u;

				if (mlen > sizeof(out->mfg_data))
					mlen = sizeof(out->mfg_data);
				memcpy(out->mfg_data, val + 2, mlen);
				out->mfg_len = (int)mlen;

				/* Apple (0x004C) Find My / AirTag / DULT & AppleJuice spam checks */
				if (cid == 0x004cu && vlen >= 4) {
					uint8_t subtype = val[2];
					uint8_t slen = val[3];

					/* Find My offline-finding (0x12, len >= 0x19): separated-from-owner beacon (AirTag/DULT) */
					if (subtype == 0x12u && slen >= 0x19u)
						out->dult_separated = 1;
					/* AppleJuice / SourApple continuity popup spam types (0x07 Proximity Pair, 0x0f Nearby Action) */
					if (out->addr_type == 1 && (subtype == 0x07u || subtype == 0x0fu) && vlen >= 5)
						out->ble_spam_candidate = 1;
				}
				/* Microsoft (0x0006) Swift Pair beacon (0x03 0x00 0x80) spam candidate */
				if (cid == 0x0006u && out->addr_type == 1 && vlen >= 5 &&
				    val[2] == 0x03u && val[3] == 0x00u && val[4] == 0x80u)
					out->ble_spam_candidate = 1;
			}
			break;
		default:
			break;
		}
		pos += elen;
	}
}

int sw_ble_parse_bgapi_evt(uint8_t cls, uint8_t id, const uint8_t *body, size_t len,
			   uint64_t ts_ms, struct sw_ble_adv *out)
{
	if (!body || !out || cls != BGAPI_CLS_SCAN)
		return 0;

	memset(out, 0, sizeof(*out));
	out->ts_ms = ts_ms;

	const uint8_t *ad = NULL;
	size_t ad_len = 0;

	if (id == BGAPI_EVT_SCAN_LEGACY) {
		/* Verified live on W1700K EFR32MG21 stack 6.2.0:
		 * [0]=flags, [1..6]=bd_addr (LE), [7]=addr_type, [8]=bonding, [9]=rssi,
		 * [10]=channel, [11]=tgt_type, [12..17]=tgt_addr, [18]=data_len, [19..]=data */
		if (len < 19)
			return 0;
		ad_len = body[18];
		if (19u + ad_len > len)
			return 0;
		ad = body + 19;
	} else if (id == BGAPI_EVT_SCAN_EXT) {
		/* Extended adv report: [0..17] same prefix, [18..25] ext meta, [26]=data_len, [27..]=data */
		if (len < 27)
			return 0;
		ad_len = body[26];
		if (27u + ad_len > len)
			return 0;
		ad = body + 27;
	} else {
		return 0;
	}

	out->event_flags = body[0];
	/* Convert BGAPI little-endian bd_addr to standard display byte order */
	for (int i = 0; i < 6; i++)
		out->mac[i] = body[6 - i];
	out->addr_type = body[7];
	out->rssi_dbm = (int8_t)body[9];
	out->channel = body[10];

	if (ad_len > 0)
		parse_ad_structures(ad, ad_len, out);
	return 1;
}

static speed_t baud_to_speed(int baud)
{
	switch (baud) {
	case 230400: return B230400;
	case 460800: return B460800;
	default: return B115200;
	}
}

static int open_uart(const char *dev, int baud)
{
	int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);

	if (fd < 0)
		return -1;
	struct termios t;

	if (tcgetattr(fd, &t) != 0) {
		close(fd);
		return -1;
	}
	cfmakeraw(&t);
	speed_t spd = baud_to_speed(baud);

	cfsetispeed(&t, spd);
	cfsetospeed(&t, spd);
	t.c_cflag |= (CLOCAL | CREAD);
	t.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS);
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	if (tcsetattr(fd, TCSANOW, &t) != 0) {
		close(fd);
		return -1;
	}
	tcflush(fd, TCIOFLUSH);
	return fd;
}

static int write_all(int fd, const uint8_t *buf, size_t n)
{
	size_t off = 0;

	while (off < n) {
		struct pollfd pfd = { .fd = fd, .events = POLLOUT };

		if (poll(&pfd, 1, 500) <= 0)
			return -1;
		ssize_t w = write(fd, buf + off, n - off);

		if (w <= 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		off += (size_t)w;
	}
	return 0;
}

struct bgapi_rx {
	uint8_t buf[4096];
	size_t pos;
	size_t len;
};

static int rx_fill(int fd, struct bgapi_rx *rx, int timeout_ms, atomic_int *stopping)
{
	if (rx->pos > 0) {
		if (rx->pos < rx->len)
			memmove(rx->buf, rx->buf + rx->pos, rx->len - rx->pos);
		rx->len -= rx->pos;
		rx->pos = 0;
	}
	if (rx->len >= sizeof(rx->buf))
		return 0;

	uint64_t deadline = sw_now_ms() + (uint64_t)timeout_ms;

	while (!stopping || !atomic_load(stopping)) {
		ssize_t g = read(fd, rx->buf + rx->len, sizeof(rx->buf) - rx->len);

		if (g > 0) {
			rx->len += (size_t)g;
			return 0;
		}
		if (g < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
			return -1;
		uint64_t now = sw_now_ms();

		if (now >= deadline)
			return -1;
		int rem = (int)(deadline - now);

		if (rem > 250)
			rem = 250;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int r = poll(&pfd, 1, rem);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			continue;
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
			return -1;
	}
	return -1;
}

static int rx_ensure(int fd, struct bgapi_rx *rx, size_t need, int timeout_ms, atomic_int *stopping)
{
	uint64_t deadline = sw_now_ms() + (uint64_t)timeout_ms;

	while (rx->len - rx->pos < need) {
		uint64_t now = sw_now_ms();

		if (now >= deadline)
			return -1;
		if (rx_fill(fd, rx, (int)(deadline - now), stopping) != 0)
			return -1;
	}
	return 0;
}

static int bgapi_read_msg(int fd, struct bgapi_rx *rx, uint8_t *kind, uint8_t *cls, uint8_t *id,
			  uint8_t *body, size_t body_cap, size_t *out_len, int timeout_ms, atomic_int *stopping)
{
	uint64_t deadline = sw_now_ms() + (uint64_t)timeout_ms;

	/* Resync to a valid BGAPI header byte (0x20..0x27 or 0xA0..0xA7) purely in userspace buffer. */
	for (;;) {
		while (rx->pos < rx->len) {
			uint8_t k = rx->buf[rx->pos] & 0xf8u;

			if (k == BGAPI_CMD || k == BGAPI_EVT)
				goto have_hdr0;
			rx->pos++;
		}
		uint64_t now = sw_now_ms();

		if (now >= deadline)
			return -1;
		if (rx_fill(fd, rx, (int)(deadline - now), stopping) != 0)
			return -1;
	}

have_hdr0:
	if (rx_ensure(fd, rx, 4, 500, stopping) != 0)
		return -1;
	const uint8_t *hdr = rx->buf + rx->pos;
	size_t plen = ((size_t)(hdr[0] & 0x07u) << 8) | hdr[1];

	if (plen > body_cap) {
		rx->pos++;
		return -1;
	}
	if (rx_ensure(fd, rx, 4u + plen, 500, stopping) != 0)
		return -1;
	hdr = rx->buf + rx->pos;
	*kind = hdr[0] & 0xf8u;
	*cls = hdr[2];
	*id = hdr[3];
	*out_len = plen;
	if (plen > 0)
		memcpy(body, hdr + 4, plen);
	rx->pos += 4u + plen;
	return 0;
}

static int bgapi_ask(int fd, struct bgapi_rx *rx, uint8_t cls, uint8_t cmd, const uint8_t *payload, size_t plen,
		     uint8_t *resp, size_t resp_cap, size_t *resp_len, atomic_int *stopping)
{
	uint8_t frame[64];

	if (4u + plen > sizeof(frame))
		return -1;
	frame[0] = (uint8_t)(BGAPI_CMD | ((plen >> 8) & 0x07u));
	frame[1] = (uint8_t)(plen & 0xffu);
	frame[2] = cls;
	frame[3] = cmd;
	if (plen > 0)
		memcpy(frame + 4, payload, plen);
	if (write_all(fd, frame, 4u + plen) != 0)
		return -1;

	uint64_t deadline = sw_now_ms() + 1500u;

	while (sw_now_ms() < deadline && (!stopping || !atomic_load(stopping))) {
		uint8_t rk = 0, rcls = 0, rid = 0;
		size_t rlen = 0;

		if (bgapi_read_msg(fd, rx, &rk, &rcls, &rid, resp, resp_cap, &rlen, 400, stopping) != 0)
			continue;
		if (rk == BGAPI_CMD && rcls == cls && rid == cmd) {
			if (resp_len)
				*resp_len = rlen;
			return 0;
		}
	}
	return -1;
}

static void *ble_thread_fn(void *arg)
{
	struct sw_ble_thread *bt = arg;
	uint8_t body[512];
	struct bgapi_rx rx;

	while (!atomic_load(bt->stopping)) {
		int fd = open_uart(bt->dev, bt->baud);

		if (fd < 0) {
			atomic_store(&bt->engine->ble_connected, 0);
			for (int i = 0; i < 20 && !atomic_load(bt->stopping); i++)
				usleep(100000);
			continue;
		}

		rx.pos = 0;
		rx.len = 0;
		size_t rlen = 0;
		int ok = 0;

		/* Stop any prior scan, verify BGAPI hello + version, configure PASSIVE scan, start observation. */
		(void)bgapi_ask(fd, &rx, BGAPI_CLS_SCAN, BGAPI_CMD_SCAN_STOP, NULL, 0, body, sizeof(body), &rlen, bt->stopping);
		if (bgapi_ask(fd, &rx, BGAPI_CLS_SYS, BGAPI_CMD_HELLO, NULL, 0, body, sizeof(body), &rlen, bt->stopping) == 0 &&
		    rlen >= 2 && rd_le16(body) == 0) {
			if (bgapi_ask(fd, &rx, BGAPI_CLS_SYS, BGAPI_CMD_GET_VER, NULL, 0, body, sizeof(body), &rlen, bt->stopping) == 0 &&
			    rlen >= 10 && rd_le16(body) == 0) {
				pthread_mutex_lock(&bt->engine->lock);
				snprintf(bt->engine->ble_version, sizeof(bt->engine->ble_version),
					 "BGAPI %u.%u.%u (b%u)",
					 rd_le16(body + 2), rd_le16(body + 4), rd_le16(body + 6), rd_le16(body + 8));
				pthread_mutex_unlock(&bt->engine->lock);
			}
			/* Strictly passive scan: mode=0 (no SCAN_REQ), interval=100ms (0x00a0), window=100ms (0x00a0) */
			uint8_t params[5] = { 0x00, 0xa0, 0x00, 0xa0, 0x00 };
			uint8_t start_p[2] = { 0x01, 0x02 }; /* 1M PHY, observation mode */

			if (bgapi_ask(fd, &rx, BGAPI_CLS_SCAN, BGAPI_CMD_SCAN_PARAMS, params, sizeof(params),
				      body, sizeof(body), &rlen, bt->stopping) == 0 &&
			    rlen >= 2 && rd_le16(body) == 0 &&
			    bgapi_ask(fd, &rx, BGAPI_CLS_SCAN, BGAPI_CMD_SCAN_START, start_p, sizeof(start_p),
				      body, sizeof(body), &rlen, bt->stopping) == 0 &&
			    rlen >= 2 && rd_le16(body) == 0) {
				ok = 1;
			}
		}

		if (!ok) {
			close(fd);
			atomic_store(&bt->engine->ble_connected, 0);
			for (int i = 0; i < 20 && !atomic_load(bt->stopping); i++)
				usleep(100000);
			continue;
		}

		atomic_store(&bt->engine->ble_connected, 1);
		uint64_t last_rx_ms = sw_now_ms();

		while (!atomic_load(bt->stopping)) {
			/* Parse all complete BGAPI frames already in rx buffer; call rx_fill when incomplete. */
			int need_more = (rx.len - rx.pos < 4);

			if (!need_more) {
				last_rx_ms = sw_now_ms();
				while (rx.len - rx.pos >= 4) {
					uint8_t k = rx.buf[rx.pos] & 0xf8u;

					if (k != BGAPI_CMD && k != BGAPI_EVT) {
						rx.pos++;
						continue;
					}
					size_t plen = ((size_t)(rx.buf[rx.pos] & 0x07u) << 8) | rx.buf[rx.pos + 1];

					if (plen > sizeof(body)) {
						rx.pos++;
						continue;
					}
					if (rx.len - rx.pos < 4u + plen) {
						need_more = 1;
						break; /* wait for rest of message on next fill */
					}
					uint8_t rcls = rx.buf[rx.pos + 2];
					uint8_t rid = rx.buf[rx.pos + 3];
					const uint8_t *payload = rx.buf + rx.pos + 4;

					if (k == BGAPI_EVT) {
						struct sw_ble_adv adv;

						if (sw_ble_parse_bgapi_evt(rcls, rid, payload, plen, last_rx_ms, &adv))
							sw_engine_on_ble(bt->engine, &adv);
					}
					rx.pos += 4u + plen;
				}
				if (rx.len - rx.pos < 4)
					need_more = 1;
			}
			if (need_more) {
				/* Coalesce ~15 ms of 115200-baud UART bytes (~170B) per wakeup to cut syscall CPU. */
				if (!atomic_load(bt->stopping))
					usleep(15000);
				if (rx_fill(fd, &rx, 500, bt->stopping) != 0) {
					if (sw_now_ms() - last_rx_ms > 15000u) {
						if (bgapi_ask(fd, &rx, BGAPI_CLS_SYS, BGAPI_CMD_HELLO, NULL, 0,
							      body, sizeof(body), &rlen, bt->stopping) != 0)
							break;
						last_rx_ms = sw_now_ms();
					}
				}
			}
		}

		/* Stop scanner cleanly on shutdown so EFR32 goes idle */
		(void)bgapi_ask(fd, &rx, BGAPI_CLS_SCAN, BGAPI_CMD_SCAN_STOP, NULL, 0, body, sizeof(body), &rlen, NULL);
		close(fd);
		atomic_store(&bt->engine->ble_connected, 0);
		if (!atomic_load(bt->stopping))
			usleep(500000);
	}
	return NULL;
}

int sw_ble_start(struct sw_ble_thread *bt, struct sw_engine *e, const char *dev, int baud, atomic_int *stopping)
{
	memset(bt, 0, sizeof(*bt));
	bt->engine = e;
	snprintf(bt->dev, sizeof(bt->dev), "%s", dev ? dev : "/dev/ttyS1");
	bt->baud = baud > 0 ? baud : 115200;
	bt->stopping = stopping;
	if (pthread_create(&bt->tid, NULL, ble_thread_fn, bt) != 0)
		return -1;
	bt->started = 1;
	return 0;
}

void sw_ble_stop(struct sw_ble_thread *bt)
{
	if (bt && bt->started) {
		pthread_join(bt->tid, NULL);
		bt->started = 0;
	}
}
