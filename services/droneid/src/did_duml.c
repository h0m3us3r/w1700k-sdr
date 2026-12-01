// SPDX-License-Identifier: MIT
/* DJI DroneID 91-byte DUML FlightRegInfo parser, CRC-16/KERMIT (init 0x3692),
 * product-type lookup, bounded string builder, and thread-safe aircraft tracker.
 */
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "droneid.h"

/* Coordinate scaling: rad * 1e7 -> degrees = val / (pi / 180 * 1e7) = val / 174532.92519943295. */
#define DID_COORD_SCALE 174532.92519943295

/* ---- overflow-safe bounded string builder ----------------------------------------------------- */

void did_sb_init(struct did_sb *sb, char *buf, size_t cap)
{
	sb->buf = buf;
	sb->cap = cap;
	sb->len = 0;
	sb->truncated = 0;
	if (cap > 0)
		buf[0] = '\0';
}

void did_sb_puts(struct did_sb *sb, const char *s)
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

void did_sb_printf(struct did_sb *sb, const char *fmt, ...)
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

void did_sb_put_json_str(struct did_sb *sb, const char *s)
{
	did_sb_puts(sb, "\"");
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		if (*p == '"' || *p == '\\')
			did_sb_printf(sb, "\\%c", (char)*p);
		else if (*p == '\n')
			did_sb_puts(sb, "\\n");
		else if (*p == '\r')
			did_sb_puts(sb, "\\r");
		else if (*p == '\t')
			did_sb_puts(sb, "\\t");
		else if (*p < 0x20 || *p == 0x7f)
			did_sb_printf(sb, "\\u%04x", (unsigned)*p);
		else if (sb->len + 1 < sb->cap) {
			sb->buf[sb->len++] = (char)*p;
			sb->buf[sb->len] = '\0';
		} else {
			sb->truncated = 1;
		}
	}
	did_sb_puts(sb, "\"");
}

static void sb_put_hex(struct did_sb *sb, const uint8_t *bytes, size_t len)
{
	static const char hex[] = "0123456789abcdef";

	did_sb_puts(sb, "\"");
	for (size_t i = 0; i < len; i++) {
		char pair[3] = { hex[bytes[i] >> 4], hex[bytes[i] & 0x0f], '\0' };

		did_sb_puts(sb, pair);
	}
	did_sb_puts(sb, "\"");
}

/* ---- CRC-16/KERMIT (reflected 0x1021 = 0x8408, DJI DUML init 0x3692) -------------------------- */

uint16_t did_crc16(const uint8_t *data, size_t len)
{
	uint16_t crc = DID_CRC_INIT;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)data[i];
		for (int b = 0; b < 8; b++)
			crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0x8408u) : (uint16_t)(crc >> 1);
	}
	return crc;
}

/* ---- little-endian unpackers ------------------------------------------------------------------ */

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int16_t get_le16s(const uint8_t *p)
{
	return (int16_t)get_le16(p);
}

static int32_t get_le32s(const uint8_t *p)
{
	uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);

	return (int32_t)u;
}

static uint64_t get_le64(const uint8_t *p)
{
	uint64_t u = 0;

	for (int i = 7; i >= 0; i--)
		u = (u << 8) | (uint64_t)p[i];
	return u;
}

const char *did_product_name(uint8_t product_type)
{
	/* Verified against RUB-SysSec/DroneSecurity (droneid_packet.py) and real OcuSync captures. */
	switch (product_type) {
	case 1:  return "Inspire 1";
	case 2:  return "Phantom 3 Series";
	case 3:  return "Phantom 3 Series";
	case 4:  return "Phantom 3 Standard";
	case 5:  return "Matrice 100";
	case 11: return "Phantom 4";
	case 14: return "Matrice 600";
	case 15: return "Phantom 3 4K";
	case 16: return "Mavic Pro";
	case 17: return "Inspire 2";
	case 18: return "Phantom 4 Pro";
	case 21: return "Spark";
	case 23: return "Matrice 600 Pro";
	case 24: return "Mavic Air";
	case 25: return "Matrice 200";
	case 26: return "Phantom 4 Series";
	case 27: return "Phantom 4 Advanced";
	case 28: return "Matrice 210";
	case 30: return "Matrice 210 RTK";
	case 35: return "Phantom 4 RTK";
	case 36: return "Phantom 4 Pro V2";
	case 41: return "Mavic 2";
	case 44: return "Matrice 200 V2";
	case 51: return "Mavic 2 Enterprise";
	case 53: return "Mavic Mini";
	case 58: return "DJI Mavic Air 2";
	case 59: return "Phantom 4 Multispectral";
	case 60: return "Matrice 300 RTK";
	case 61: return "DJI FPV";
	case 63: return "DJI Mini 2";
	case 64: return "Agras T10";
	case 65: return "Agras T30";
	case 66: return "DJI Air 2S";
	case 67: return "Matrice 30";
	case 68: return "DJI Mavic 3";
	case 69: return "Mavic 2 Enterprise Advanced";
	case 70: return "DJI Mini SE";
	case 73: return "DJI Mini 3 Pro";
	case 77: return "DJI Mini 3";
	case 84: return "DJI Air 3";
	case 86: return "DJI Mini 4 Pro";
	case 89: return "Matrice 350 RTK";
	case 91: return "DJI Avata 2";
	default: return "DJI Aircraft";
	}
}

/* 91-byte DJI OcuSync DroneID FlightRegInfo layout (RUB-SysSec / droneid_packet.py):
 *   [0]     uint8   pkt_len (0x5B = 91 typical)
 *   [1]     uint8   unk
 *   [2]     uint8   version (1 or 2)
 *   [3..4]  uint16  seq_num
 *   [5..6]  uint16  state_info
 *   [7..22] char[16] serial_number
 *   [23..26] int32  longitude (rad * 1e7)
 *   [27..30] int32  latitude  (rad * 1e7)
 *   [31..32] int16  altitude  (m MSL)
 *   [33..34] int16  height    (0.1 m above home/takeoff)
 *   [35..36] int16  v_north   (cm/s)
 *   [37..38] int16  v_east    (cm/s)
 *   [39..40] int16  v_up      (cm/s)
 *   [41..42] int16  yaw       (0.01 deg)
 *   [43..50] uint64 gps_time  (ms since Unix epoch)
 *   [51..54] int32  app_lat   (rad * 1e7)
 *   [55..58] int32  app_lon   (rad * 1e7)
 *   [59..62] int32  home_lon  (rad * 1e7)
 *   [63..66] int32  home_lat  (rad * 1e7)
 *   [67]     uint8  product_type
 *   [68]     uint8  uuid_len
 *   [69..88] uint8[20] uuid
 *   [89..90] uint16 crc16 (CRC-16/KERMIT init 0x3692 over bytes 0..88)
 */
int did_duml_parse(const uint8_t *raw, size_t len, struct did_packet *out)
{
	if (!raw || len < DID_PAYLOAD_BYTES || !out)
		return -1;
	uint16_t want_crc = did_crc16(raw, DID_PAYLOAD_BYTES - 2);
	uint16_t got_crc = get_le16(raw + DID_PAYLOAD_BYTES - 2);

	if (want_crc != got_crc)
		return -1;
	if (raw[0] != 0 && (raw[0] < 20 || raw[0] > 120))
		return -1;

	uint16_t st = get_le16(raw + 5);
	int home_valid = (st >> 2) & 1;
	int uuid_valid = (st >> 3) & 1;
	int gps_valid = (st >> 6) & 1;

	/* Structural DUML invariants gated on validity flags so valid frames without
	 * GPS/home/UUID lock or with unset app_lat/app_lon sentinels are never dropped. */
	if (uuid_valid && raw[68] > 20)
		return -1;

	double lon_deg = (double)get_le32s(raw + 23) / DID_COORD_SCALE;
	double lat_deg = (double)get_le32s(raw + 27) / DID_COORD_SCALE;
	double app_lat_deg = (double)get_le32s(raw + 51) / DID_COORD_SCALE;
	double app_lon_deg = (double)get_le32s(raw + 55) / DID_COORD_SCALE;
	double home_lon_deg = (double)get_le32s(raw + 59) / DID_COORD_SCALE;
	double home_lat_deg = (double)get_le32s(raw + 63) / DID_COORD_SCALE;

	if (gps_valid && (fabs(lat_deg) > 90.0 || fabs(lon_deg) > 180.0))
		return -1;
	if (home_valid && (fabs(home_lat_deg) > 90.0 || fabs(home_lon_deg) > 180.0))
		return -1;
	if (fabs(lat_deg) > 90.0 || fabs(lon_deg) > 180.0) {
		lat_deg = 0.0;
		lon_deg = 0.0;
	}
	if (fabs(home_lat_deg) > 90.0 || fabs(home_lon_deg) > 180.0) {
		home_lat_deg = 0.0;
		home_lon_deg = 0.0;
	}
	if (fabs(app_lat_deg) > 90.0 || fabs(app_lon_deg) > 180.0) {
		app_lat_deg = 0.0;
		app_lon_deg = 0.0;
	}

	memset(out, 0, sizeof(*out));
	memcpy(out->raw, raw, DID_PAYLOAD_BYTES);
	out->pkt_len = raw[0];
	out->unk = raw[1];
	out->version = raw[2];
	out->seq_num = get_le16(raw + 3);
	out->state_info = st;

	/* Extract printable ASCII serial number (trim trailing NULs/control chars). */
	int slen = 0;

	for (int i = 0; i < 16; i++) {
		unsigned char c = raw[7 + i];

		if (c == '\0')
			break;
		out->serial[slen++] = isprint(c) ? (char)c : '?';
	}
	out->serial[slen] = '\0';

	out->lon_deg = lon_deg;
	out->lat_deg = lat_deg;
	out->alt_m = (double)get_le16s(raw + 31);
	out->height_m = (double)get_le16s(raw + 33) * 0.1;
	out->v_north_mps = (double)get_le16s(raw + 35) * 0.01;
	out->v_east_mps = (double)get_le16s(raw + 37) * 0.01;
	out->v_up_mps = (double)get_le16s(raw + 39) * 0.01;
	out->yaw_deg = (double)get_le16s(raw + 41) * 0.01;
	out->gps_time_ms = get_le64(raw + 43);
	out->app_lat_deg = app_lat_deg;
	out->app_lon_deg = app_lon_deg;
	out->home_lon_deg = home_lon_deg;
	out->home_lat_deg = home_lat_deg;
	out->product_type = raw[67];
	out->uuid_len = raw[68] <= 20 ? raw[68] : 0;
	memcpy(out->uuid, raw + 69, out->uuid_len);
	out->crc16 = got_crc;

	out->serial_valid = (st >> 0) & 1;
	out->private_mode = (st >> 1) & 1;
	out->home_valid = (st >> 2) & 1;
	out->uuid_valid = (st >> 3) & 1;
	out->motor_on = (st >> 4) & 1;
	out->in_air = (st >> 5) & 1;
	out->gps_valid = (st >> 6) & 1;
	out->alt_valid = (st >> 7) & 1;
	out->height_valid = (st >> 8) & 1;
	out->vel_valid = (st >> 9) & 1;
	out->yaw_valid = (st >> 10) & 1;
	return 0;
}

/* ---- thread-safe per-aircraft tracker --------------------------------------------------------- */

struct did_aircraft {
	int used;
	char key[24];
	uint64_t hits;
	uint64_t first_ns, last_ns;
	struct did_packet last_pkt;
	struct did_rx_meta last_meta;
};

struct did_tracker {
	double expire_ms;
	pthread_mutex_t lock;
	struct did_aircraft list[DID_TRACK_MAX];
};

struct did_tracker *did_track_new(double expire_ms)
{
	struct did_tracker *t = calloc(1, sizeof(*t));

	if (!t)
		return NULL;
	t->expire_ms = expire_ms > 0.0 ? expire_ms : 60000.0;
	pthread_mutex_init(&t->lock, NULL);
	return t;
}

void did_track_free(struct did_tracker *t)
{
	if (!t)
		return;
	pthread_mutex_destroy(&t->lock);
	free(t);
}

void did_track_clear(struct did_tracker *t)
{
	if (!t)
		return;
	pthread_mutex_lock(&t->lock);
	memset(t->list, 0, sizeof(t->list));
	pthread_mutex_unlock(&t->lock);
}

static void expire_locked(struct did_tracker *t, uint64_t now_ns)
{
	if (t->expire_ms <= 0.0 || !now_ns)
		return;
	uint64_t ttl = (uint64_t)(t->expire_ms * 1e6);

	for (int i = 0; i < DID_TRACK_MAX; i++) {
		if (t->list[i].used && now_ns > t->list[i].last_ns && now_ns - t->list[i].last_ns > ttl)
			memset(&t->list[i], 0, sizeof(t->list[i]));
	}
}

void did_track_add(struct did_tracker *t, const struct did_packet *p, const struct did_rx_meta *m)
{
	if (!t || !p || !m)
		return;
	char key[24];

	if (p->serial[0])
		snprintf(key, sizeof(key), "%s", p->serial);
	else
		snprintf(key, sizeof(key), "type-%u", (unsigned)p->product_type);

	pthread_mutex_lock(&t->lock);
	struct did_aircraft *a = NULL;
	int free_idx = -1, oldest_idx = 0;

	for (int i = 0; i < DID_TRACK_MAX; i++) {
		if (!t->list[i].used) {
			if (free_idx < 0)
				free_idx = i;
			continue;
		}
		if (strcmp(t->list[i].key, key) == 0) {
			a = &t->list[i];
			break;
		}
		if (t->list[i].last_ns < t->list[oldest_idx].last_ns)
			oldest_idx = i;
	}
	if (!a) {
		if (free_idx < 0) {
			expire_locked(t, m->t_ns);
			for (int i = 0; i < DID_TRACK_MAX; i++) {
				if (!t->list[i].used) {
					free_idx = i;
					break;
				}
			}
		}
		if (free_idx < 0)
			free_idx = oldest_idx;
		a = &t->list[free_idx];
		memset(a, 0, sizeof(*a));
		a->used = 1;
		snprintf(a->key, sizeof(a->key), "%s", key);
		a->first_ns = m->t_ns;
	}
	a->hits++;
	if (m->t_ns < a->first_ns)
		a->first_ns = m->t_ns;
	if (a->hits == 1 || m->t_ns >= a->last_ns) {
		a->last_ns = m->t_ns;
		a->last_pkt = *p;
		a->last_meta = *m;
	}
	pthread_mutex_unlock(&t->lock);
}

void did_track_expire(struct did_tracker *t, uint64_t now_ns)
{
	if (!t)
		return;
	pthread_mutex_lock(&t->lock);
	expire_locked(t, now_ns);
	pthread_mutex_unlock(&t->lock);
}

int did_track_count(struct did_tracker *t)
{
	int n = 0;

	if (!t)
		return 0;
	pthread_mutex_lock(&t->lock);
	for (int i = 0; i < DID_TRACK_MAX; i++)
		if (t->list[i].used)
			n++;
	pthread_mutex_unlock(&t->lock);
	return n;
}

static void sb_append_packet_fields(struct did_sb *sb, const struct did_packet *p, const struct did_rx_meta *m)
{
	did_sb_puts(sb, "\"serial\":");
	did_sb_put_json_str(sb, p->serial);
	did_sb_puts(sb, ",\"product\":");
	did_sb_put_json_str(sb, did_product_name(p->product_type));
	did_sb_printf(sb,
		      ",\"product_type\":%u,\"version\":%u,\"seq\":%u,\"state_info\":%u,"
		      "\"flags\":{\"serial_valid\":%s,\"private\":%s,\"home_valid\":%s,\"uuid_valid\":%s,"
		      "\"motor_on\":%s,\"in_air\":%s,\"gps_valid\":%s},"
		      "\"lat\":%.7f,\"lon\":%.7f,\"alt_m\":%.1f,\"height_m\":%.1f,"
		      "\"v_north_mps\":%.2f,\"v_east_mps\":%.2f,\"v_up_mps\":%.2f,\"yaw_deg\":%.2f,"
		      "\"gps_time_ms\":%llu,"
		      "\"app_lat\":%.7f,\"app_lon\":%.7f,\"home_lat\":%.7f,\"home_lon\":%.7f,"
		      "\"freq_mhz\":%.3f,\"cfo_hz\":%.0f,\"rssi_dbfs\":%.1f,\"noise_dbfs\":%.1f,"
		      "\"zc_snr_db\":%.1f,\"symbols\":%d,\"fec\":\"%s\",\"turbo_iters\":%d,\"crc24a_ok\":%s,\"t_ns\":%llu",
		      (unsigned)p->product_type, (unsigned)p->version, (unsigned)p->seq_num,
		      (unsigned)p->state_info,
		      p->serial_valid ? "true" : "false", p->private_mode ? "true" : "false",
		      p->home_valid ? "true" : "false", p->uuid_valid ? "true" : "false",
		      p->motor_on ? "true" : "false", p->in_air ? "true" : "false",
		      p->gps_valid ? "true" : "false",
		      p->lat_deg, p->lon_deg, p->alt_m, p->height_m,
		      p->v_north_mps, p->v_east_mps, p->v_up_mps, p->yaw_deg,
		      (unsigned long long)p->gps_time_ms,
		      p->app_lat_deg, p->app_lon_deg, p->home_lat_deg, p->home_lon_deg,
		      m->center_hz / 1e6, m->cfo_hz, (double)m->rssi_dbfs, (double)m->noise_dbfs,
		      (double)m->zc_snr_db, m->n_symbols, m->used_turbo ? "turbo" : "hard",
		      m->turbo_iters, m->crc24a_ok ? "true" : "false", (unsigned long long)m->t_ns);
	if (m->have_dbm)
		did_sb_printf(sb, ",\"rssi_dbm\":%.1f,\"noise_dbm\":%.1f",
			      (double)m->rssi_dbm, (double)m->noise_dbm);
	if (m->has_fix)
		did_sb_printf(sb, ",\"rx_gps\":{\"lat\":%.7f,\"lon\":%.7f,\"alt_m\":%.1f}",
			      m->fix.lat, m->fix.lon, m->fix.alt_m);
	if (p->uuid_len > 0) {
		size_t ulen = p->uuid_len <= sizeof(p->uuid) ? p->uuid_len : sizeof(p->uuid);
		int ascii = 1;
		char ustr[sizeof(p->uuid) + 1];

		for (size_t i = 0; i < ulen; i++) {
			if (p->uuid[i] < 0x20 || p->uuid[i] > 0x7e) {
				ascii = 0;
				break;
			}
			ustr[i] = (char)p->uuid[i];
		}
		did_sb_puts(sb, ",\"uuid\":");
		if (ascii) {
			ustr[ulen] = '\0';
			did_sb_put_json_str(sb, ustr);
		} else {
			sb_put_hex(sb, p->uuid, ulen);
		}
	}
	did_sb_puts(sb, ",\"raw\":");
	sb_put_hex(sb, p->raw, DID_PAYLOAD_BYTES);
}

int did_packet_json(const struct did_packet *p, const struct did_rx_meta *m, char *buf, size_t cap)
{
	struct did_sb sb;

	did_sb_init(&sb, buf, cap);
	did_sb_puts(&sb, "{\"type\":\"droneid\",");
	sb_append_packet_fields(&sb, p, m);
	did_sb_puts(&sb, "}");
	return (int)sb.len;
}

int did_track_json(struct did_tracker *t, char *buf, size_t cap, uint64_t now_ns)
{
	struct did_sb sb;

	did_sb_init(&sb, buf, cap);
	did_sb_puts(&sb, "[");
	if (!t) {
		did_sb_puts(&sb, "]");
		return (int)sb.len;
	}
	pthread_mutex_lock(&t->lock);
	if (now_ns)
		expire_locked(t, now_ns);
	int first = 1;

	for (int i = 0; i < DID_TRACK_MAX; i++) {
		const struct did_aircraft *a = &t->list[i];
		char item[2048];
		struct did_sb isb;

		if (!a->used)
			continue;
		did_sb_init(&isb, item, sizeof(item));
		if (!first)
			did_sb_puts(&isb, ",");
		did_sb_printf(&isb, "{\"hits\":%llu,\"first_ns\":%llu,\"last_ns\":%llu,",
			      (unsigned long long)a->hits, (unsigned long long)a->first_ns,
			      (unsigned long long)a->last_ns);
		sb_append_packet_fields(&isb, &a->last_pkt, &a->last_meta);
		did_sb_puts(&isb, "}");
		if (isb.truncated || sb.len + isb.len + 2 >= sb.cap)
			break;
		did_sb_puts(&sb, isb.buf);
		first = 0;
	}
	pthread_mutex_unlock(&t->lock);
	did_sb_puts(&sb, "]");
	return (int)sb.len;
}
