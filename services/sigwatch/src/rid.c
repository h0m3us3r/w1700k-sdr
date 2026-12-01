// SPDX-License-Identifier: MIT
/* ASTM F3411 / OpenDroneID Remote ID message decoder (BLE 0xFFFA, Wi-Fi Beacon Vendor IE, Wi-Fi NAN). */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "sigwatch.h"

#define ODID_MSG_SIZE 25

static uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static int32_t rd_le32s(const uint8_t *p)
{
	uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);

	return (int32_t)v;
}

static void copy_ascii_clean(char *dst, size_t cap, const uint8_t *src, size_t n)
{
	size_t o = 0;

	for (size_t i = 0; i < n && o + 1 < cap; i++) {
		if (src[i] == 0)
			break;
		if (src[i] >= 0x20 && src[i] < 0x7f)
			dst[o++] = (char)src[i];
	}
	dst[o] = '\0';
}

static int parse_single_odid(const uint8_t *m, struct sw_remote_id *out)
{
	uint8_t msg_type = (m[0] >> 4) & 0x0fu;

	switch (msg_type) {
	case 0x0: { /* Basic ID */
		uint8_t id_type = (m[1] >> 4) & 0x0fu;
		uint8_t ua_type = m[1] & 0x0fu;
		char id[24];

		copy_ascii_clean(id, sizeof(id), m + 2, 20);
		if (id[0]) {
			out->id_type = id_type;
			out->ua_type = ua_type;
			snprintf(out->uas_id, sizeof(out->uas_id), "%s", id);
			out->valid = 1;
			return 1;
		}
		return 0;
	}
	case 0x1: { /* Location / Vector */
		uint8_t flags = m[1];
		int ew = (flags >> 1) & 1;
		int speed_mult = flags & 1;
		float dir = (float)m[2] + (ew ? 180.0f : 0.0f);
		float spd = speed_mult ? ((float)m[3] * 0.75f + 255.0f * 0.25f) : ((float)m[3] * 0.25f);
		double lat = (double)rd_le32s(m + 5) * 1e-7;
		double lon = (double)rd_le32s(m + 9) * 1e-7;
		uint16_t raw_alt = rd_le16(m + 15); /* geodetic altitude; fallback to pressure alt m+13 */

		if (raw_alt == 0)
			raw_alt = rd_le16(m + 13);
		float alt_m = (float)raw_alt * 0.5f - 1000.0f;

		if (fabs(lat) <= 90.0 && fabs(lon) <= 180.0 && (lat != 0.0 || lon != 0.0)) {
			out->has_loc = 1;
			out->lat = lat;
			out->lon = lon;
			out->alt_m = alt_m;
			out->speed_ms = spd;
			out->heading_deg = dir <= 360.0f ? dir : 0.0f;
			out->valid = 1;
			return 1;
		}
		return 0;
	}
	case 0x4: { /* System (Operator/Pilot location) */
		double plat = (double)rd_le32s(m + 2) * 1e-7;
		double plon = (double)rd_le32s(m + 6) * 1e-7;

		if (fabs(plat) <= 90.0 && fabs(plon) <= 180.0 && (plat != 0.0 || plon != 0.0)) {
			out->has_pilot = 1;
			out->pilot_lat = plat;
			out->pilot_lon = plon;
			out->valid = 1;
			return 1;
		}
		return 0;
	}
	case 0x5: { /* Operator ID */
		char op[24];

		copy_ascii_clean(op, sizeof(op), m + 2, 20);
		if (op[0]) {
			snprintf(out->operator_id, sizeof(out->operator_id), "%s", op);
			out->valid = 1;
			return 1;
		}
		return 0;
	}
	default:
		return 0;
	}
}

int sw_rid_parse_msg(const uint8_t *msg, size_t len, struct sw_remote_id *out, const char *transport)
{
	if (!msg || !out || len < ODID_MSG_SIZE)
		return 0;

	int got = 0;
	uint8_t msg_type = (msg[0] >> 4) & 0x0fu;

	if (msg_type == 0x0fu) {
		/* Message Pack: [0]=0xF0|ver, [1]=single_msg_size (25), [2]=msg_count (1..9), [3..]=messages */
		uint8_t sz = msg[1];
		uint8_t cnt = msg[2];

		if (sz == ODID_MSG_SIZE && cnt >= 1 && cnt <= 10 && len >= 3u + (size_t)cnt * ODID_MSG_SIZE) {
			for (uint8_t i = 0; i < cnt; i++) {
				if (parse_single_odid(msg + 3u + (size_t)i * ODID_MSG_SIZE, out))
					got = 1;
			}
		}
	} else {
		got = parse_single_odid(msg, out);
	}

	if (got && transport && !out->transport[0])
		snprintf(out->transport, sizeof(out->transport), "%s", transport);
	return got;
}

int sw_rid_parse_ble_svc(const uint8_t *data, size_t len, struct sw_remote_id *out)
{
	/* BLE Service Data for UUID 0xFFFA: [0]=app_code (0x0D), [1]=counter, [2..]=25-byte ODID msg or pack */
	if (!data || len < 2u + ODID_MSG_SIZE || data[0] != 0x0du)
		return 0;
	return sw_rid_parse_msg(data + 2, len - 2, out, "BLE");
}

int sw_rid_parse_wifi_ie(const uint8_t *ie_val, size_t len, struct sw_remote_id *out, const char *transport)
{
	/* Wi-Fi Beacon Vendor IE payload after OUI (FA:0B:BC) + Type (0x0D): [0]=counter, [1..]=ODID msg or pack */
	if (!ie_val || len < 1u + ODID_MSG_SIZE)
		return 0;
	return sw_rid_parse_msg(ie_val + 1, len - 1, out, transport ? transport : "Beacon");
}
