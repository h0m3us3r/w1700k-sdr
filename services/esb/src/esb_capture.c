// SPDX-License-Identifier: MIT
/* Classic PCAP (DLT_USER0 = 147) writer with 18-byte explicit little-endian
 * pseudo-header for nRF24 / ESB / XN297 packets (esb.h, esb/tools/esb.lua).
 */
#include <math.h>
#include <string.h>

#include "esb.h"

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static int8_t clamp_i8(float v)
{
	long x = lroundf(v);

	if (x < -128)
		return -128;
	if (x > 127)
		return 127;
	return (int8_t)x;
}

static uint8_t rate_to_code(int rate_bps)
{
	if (rate_bps >= 1500000)
		return ESB_RATE_2M;
	if (rate_bps >= 500000)
		return ESB_RATE_1M;
	return ESB_RATE_250K;
}

size_t esb_cap_preamble(uint8_t *out)
{
	put_le32(out + 0, ESB_PCAP_MAGIC);
	put_le16(out + 4, 2);			/* version_major */
	put_le16(out + 6, 4);			/* version_minor */
	put_le32(out + 8, 0);			/* thiszone */
	put_le32(out + 12, 0);			/* sigfigs */
	put_le32(out + 16, 65535u);		/* snaplen */
	put_le32(out + 20, ESB_DLT_USER0);	/* network = DLT_USER0 (147) */
	return ESB_CAP_PREAMBLE_LEN;
}

size_t esb_cap_record(uint8_t *out, const struct esb_packet *p, const struct esb_rx_meta *m, int include_payload)
{
	int plen = (p->payload_len >= 0 && p->payload_len <= ESB_PAYLOAD_MAX) ? p->payload_len : 0;
	int alen = (p->addr_len >= 0 && p->addr_len <= ESB_ADDR_MAX) ? p->addr_len : 0;
	int stored_pay = include_payload ? plen : 0;
	uint32_t incl_len = (uint32_t)(ESB_PCAP_HDR_LEN + stored_pay);
	uint32_t orig_len = (uint32_t)(ESB_PCAP_HDR_LEN + plen);
	uint32_t ts_sec = (uint32_t)(m->t_ns / 1000000000ull);
	uint32_t ts_usec = (uint32_t)((m->t_ns % 1000000000ull) / 1000ull);
	uint8_t flags = 0;

	if (p->crc_len == 2)
		flags |= 0x01u;
	if (p->kind == ESB_ENHANCED || p->kind == ESB_XN297_ENHANCED || p->kind == ESB_EXT9)
		flags |= 0x02u;
	if (p->kind == ESB_XN297 || p->kind == ESB_XN297_ENHANCED)
		flags |= 0x04u;
	if (p->no_ack)
		flags |= 0x08u;
	if (m->have_dbm)
		flags |= 0x10u;
	if (p->kind == ESB_EXT9)
		flags |= 0x20u;

	/* Classic pcap per-packet record header (16 bytes). */
	put_le32(out + 0, ts_sec);
	put_le32(out + 4, ts_usec);
	put_le32(out + 8, incl_len);
	put_le32(out + 12, orig_len);

	/* 18-byte ESB pseudo-header (matching esb/tools/esb.lua). */
	uint8_t *h = out + 16;

	memset(h, 0, ESB_PCAP_HDR_LEN);
	h[0] = ESB_PCAP_VERSION;
	h[1] = (uint8_t)(m->channel >= 0 && m->channel < ESB_NCHAN ? m->channel : 0);
	h[2] = (uint8_t)alen;
	h[3] = flags;
	h[4] = (uint8_t)(p->pid & 0x03);
	h[5] = (uint8_t)clamp_i8(m->have_dbm ? m->rssi_dbm : m->rssi_dbfs);
	h[6] = (uint8_t)clamp_i8(m->have_dbm ? m->noise_dbm : m->noise_dbfs);
	h[7] = rate_to_code(m->rate_bps);
	put_le16(h + 8, p->crc);
	put_le16(h + 10, (uint16_t)plen);
	if (alen > 0)
		memcpy(h + 12, p->addr, (size_t)alen);
	h[17] = (p->kind == ESB_EXT9) ? 1u : 0u;

	if (stored_pay > 0)
		memcpy(h + ESB_PCAP_HDR_LEN, p->payload, (size_t)stored_pay);

	return (size_t)(16u + incl_len);
}
