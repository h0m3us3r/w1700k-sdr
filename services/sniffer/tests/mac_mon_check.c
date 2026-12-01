// SPDX-License-Identifier: MIT
/* Unit tests for the tri-band hardware MAC monitor record parser (mac_mon_parse_record). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "hw/mt7996/probe_page.h"
#include "mac_mon.h"
#include "wifi.h"

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

int main(void)
{
	uint8_t buf[256];
	struct mac_mon_rec rec;
	int n;

	/* 1. Valid 5 GHz beacon record (odd length 37 -> padded to 40, total 52 bytes). */
	memset(buf, 0, sizeof(buf));
	put_le32(buf + 0, MT7996_PROBE_MACMON_REC_MAGIC | (1u << 16) | 37u);
	put_le32(buf + 4, 5180u | ((uint32_t)(uint8_t)(int8_t)-52 << 16) | (12u << 24));
	put_le32(buf + 8, 0x12345678u);
	buf[12] = 0x80; /* Beacon FC */
	buf[13] = 0x00;
	buf[12 + 36] = 0xaa;

	n = mac_mon_parse_record(buf, sizeof(buf), &rec);
	assert(n == 12 + 40);
	assert(rec.band == 1);
	assert(rec.freq_mhz == 5180);
	assert(rec.rssi_dbm == -52);
	assert(rec.rate_500k == 12);
	assert(rec.ts_cycles == 0x12345678u);
	assert(rec.frame_len == 37);
	assert(rec.frame[0] == 0x80 && rec.frame[36] == 0xaa);

	/* 2. Valid 6 GHz PSC record with unknown RSSI (-128). */
	memset(buf, 0, sizeof(buf));
	put_le32(buf + 0, MT7996_PROBE_MACMON_REC_MAGIC | (2u << 16) | 24u);
	put_le32(buf + 4, 6055u | ((uint32_t)(uint8_t)(int8_t)-128 << 16) | (24u << 24));
	put_le32(buf + 8, 42u);
	n = mac_mon_parse_record(buf, 36, &rec);
	assert(n == 36);
	assert(rec.band == 2);
	assert(rec.freq_mhz == 6055);
	assert(rec.rssi_dbm == -128);
	assert(rec.rate_500k == 24);

	/* 3. Wrap sentinel returns 0. */
	put_le32(buf, MT7996_PROBE_MACMON_WRAP_MAGIC);
	assert(mac_mon_parse_record(buf, 4, &rec) == 0);

	/* 4. Truncated / bad magic / invalid length returns -1. */
	assert(mac_mon_parse_record(buf, 3, &rec) == -1);
	put_le32(buf, 0xdeadbeefu);
	assert(mac_mon_parse_record(buf, 32, &rec) == -1);
	put_le32(buf, MT7996_PROBE_MACMON_REC_MAGIC | (1u << 16) | 10u); /* < 14 bytes */
	assert(mac_mon_parse_record(buf, 64, &rec) == -1);
	put_le32(buf, MT7996_PROBE_MACMON_REC_MAGIC | (1u << 16) | 100u);
	assert(mac_mon_parse_record(buf, 40, &rec) == -1); /* truncated */

	/* 5. CRC-32 FCS append matches wifi_fcs_ok. */
	uint8_t frame[28] = { 0x80, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	uint32_t crc = wifi_crc32(frame, 24);
	put_le32(frame + 24, crc);
	assert(wifi_fcs_ok(frame, 28) == 1);

	puts("mac_mon_check: ok");
	return 0;
}
