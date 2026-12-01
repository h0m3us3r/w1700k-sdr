// SPDX-License-Identifier: MIT
/* Enhanced ShockBurst (nRF24L01+ / Si24R1) and real XN297 framing, CRC, and string builder.
 *
 * Wire-format provenance:
 *   - Enhanced ShockBurst (nRF24L01+ PS §7.3):
 *       preamble(1B: 0xAA if addr[0]&0x80 else 0x55) | address(3..5B) | PCF(9b) | payload(0..32B) | CRC(1..2B)
 *       MSB-first, no whitening. PCF = len(6b) | PID(2b) | NO_ACK(1b).
 *       CRC-8: poly 0x07, init 0xFF. CRC-16/CCITT: poly 0x1021, init 0xFFFF.
 *   - Real XN297 / XN297L (goebish / DeviationTX / DIY-Multiprotocol-TX-Module):
 *       3-byte hardware preamble: 0x71 0x0F 0x55 (24 bits)
 *       Followed by scrambled [addr(3..5B) | payload(1..32B) | CRC16(2B)] (standard, no PCF)
 *       or [addr(3..5B) | 9-bit PCF | payload(0..32B) | CRC16(2B)] (enhanced mode).
 *       Scramble sequence (35 bytes) XORs the on-air bytes; payload bytes are bit-reversed
 *       relative to logical byte order; CRC-16/0x1021 init is configurable (default 0xB5D2).
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esb.h"

/* ---- overflow-safe bounded string builder ----------------------------------------------------- */

void esb_sb_init(struct esb_sb *sb, char *buf, size_t cap)
{
	sb->buf = buf;
	sb->cap = cap;
	sb->len = 0;
	sb->truncated = 0;
	if (cap > 0)
		buf[0] = '\0';
}

void esb_sb_puts(struct esb_sb *sb, const char *s)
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

void esb_sb_printf(struct esb_sb *sb, const char *fmt, ...)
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

void esb_sb_put_json_str(struct esb_sb *sb, const char *s)
{
	esb_sb_puts(sb, "\"");
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		if (*p == '"' || *p == '\\')
			esb_sb_printf(sb, "\\%c", (char)*p);
		else if (*p == '\n')
			esb_sb_puts(sb, "\\n");
		else if (*p == '\r')
			esb_sb_puts(sb, "\\r");
		else if (*p == '\t')
			esb_sb_puts(sb, "\\t");
		else if (*p < 0x20 || *p == 0x7f)
			esb_sb_printf(sb, "\\u%04x", (unsigned)*p);
		else if (sb->len + 1 < sb->cap) {
			sb->buf[sb->len++] = (char)*p;
			sb->buf[sb->len] = '\0';
		} else {
			sb->truncated = 1;
		}
	}
	esb_sb_puts(sb, "\"");
}

/* ---- CRC engine (byte-table accelerated CCITT-16 & CRC-8/0x07, plus general bitwise) ---------- */

static uint16_t crc16_tab[256];
static uint8_t crc8_tab[256];
static uint8_t pre_ok_tab[2][256];	/* [addr_msb][pre_byte]: 1 if <=1 bit error vs 0x55/0xAA */
static pthread_once_t crc_once = PTHREAD_ONCE_INIT;

static void crc_build_tabs(void)
{
	for (int i = 0; i < 256; i++) {
		uint16_t c16 = (uint16_t)((uint16_t)i << 8);
		uint8_t c8 = (uint8_t)i;

		for (int b = 0; b < 8; b++) {
			c16 = (c16 & 0x8000u) ? (uint16_t)((c16 << 1) ^ 0x1021u) : (uint16_t)(c16 << 1);
			c8 = (c8 & 0x80u) ? (uint8_t)((c8 << 1) ^ 0x07u) : (uint8_t)(c8 << 1);
		}
		crc16_tab[i] = c16;
		crc8_tab[i] = c8;
		uint32_t d55 = (uint32_t)(i ^ 0x55);
		uint32_t daa = (uint32_t)(i ^ 0xAA);

		pre_ok_tab[0][i] = (uint8_t)((d55 & (d55 - 1u)) == 0);
		pre_ok_tab[1][i] = (uint8_t)((daa & (daa - 1u)) == 0);
	}
}

static inline void crc_init_tabs(void)
{
	pthread_once(&crc_once, crc_build_tabs);
}

static inline uint8_t pack_byte(const uint8_t *b)
{
	return (uint8_t)(((b[0] & 1u) << 7) | ((b[1] & 1u) << 6) | ((b[2] & 1u) << 5) | ((b[3] & 1u) << 4) |
			 ((b[4] & 1u) << 3) | ((b[5] & 1u) << 2) | ((b[6] & 1u) << 1) | (b[7] & 1u));
}

static inline uint16_t crc16_step_byte(uint16_t crc, uint8_t byte)
{
	return (uint16_t)((crc << 8) ^ crc16_tab[((crc >> 8) ^ byte) & 0xffu]);
}

static inline uint8_t crc8_step_byte(uint8_t crc, uint8_t byte)
{
	return crc8_tab[(crc ^ byte) & 0xffu];
}

uint16_t esb_crc(const uint8_t *bits, int nbits, uint16_t poly, uint16_t init, int width)
{
	if (width == 16 && poly == 0x1021u) {
		crc_init_tabs();
		uint16_t crc = init;
		int i = 0;

		for (; i + 8 <= nbits; i += 8)
			crc = crc16_step_byte(crc, pack_byte(bits + i));
		for (; i < nbits; i++) {
			crc ^= (uint16_t)((bits[i] & 1u) << 15);
			crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
		}
		return crc;
	}
	if (width == 8 && poly == 0x07u) {
		crc_init_tabs();
		uint8_t crc = (uint8_t)init;
		int i = 0;

		for (; i + 8 <= nbits; i += 8)
			crc = crc8_step_byte(crc, pack_byte(bits + i));
		for (; i < nbits; i++) {
			crc ^= (uint8_t)((bits[i] & 1u) << 7);
			crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x07u) : (uint8_t)(crc << 1);
		}
		return crc;
	}

	uint16_t crc = init;
	uint16_t top = (uint16_t)(1u << (width - 1));
	uint16_t mask = (uint16_t)((1u << width) - 1u);

	for (int i = 0; i < nbits; i++) {
		uint16_t in = (uint16_t)((bits[i] & 1u) << (width - 1));

		crc ^= in;
		crc = (crc & top) ? (uint16_t)(((crc << 1) ^ poly) & mask)
				  : (uint16_t)((crc << 1) & mask);
	}
	return crc;
}

uint8_t esb_crc8(const uint8_t *bits, int nbits)
{
	return (uint8_t)esb_crc(bits, nbits, 0x07u, 0xFFu, 8);
}

uint16_t esb_crc16(const uint8_t *bits, int nbits)
{
	return esb_crc(bits, nbits, 0x1021u, 0xFFFFu, 16);
}

/* ---- XN297 scramble table & bit helpers ------------------------------------------------------- */

const uint8_t xn297_scramble[XN297_SCRAMBLE_LEN] = {
	0xE3, 0xB1, 0x4B, 0xEA, 0x85, 0xBC, 0xE5, 0x66,
	0x0D, 0xAE, 0x8C, 0x88, 0x12, 0x69, 0xEE, 0x1F,
	0xC7, 0x62, 0x97, 0xD5, 0x0B, 0x79, 0xCA, 0xCC,
	0x1B, 0x5D, 0x19, 0x10, 0x24, 0xD3, 0xDC, 0x3F,
	0x8E, 0xC5, 0x2F, 0xAA, 0x16, 0xF3, 0x95, 0x98,
	0x36, 0xBA,
};

uint8_t esb_bitrev8(uint8_t b)
{
	b = (uint8_t)(((b & 0xF0u) >> 4) | ((b & 0x0Fu) << 4));
	b = (uint8_t)(((b & 0xCCu) >> 2) | ((b & 0x33u) << 2));
	b = (uint8_t)(((b & 0xAAu) >> 1) | ((b & 0x55u) << 1));
	return b;
}

static uint32_t bits_get(const uint8_t *bits, int off, int n)
{
	uint32_t v = 0;

	for (int i = 0; i < n; i++)
		v = (v << 1) | (uint32_t)(bits[off + i] & 1u);
	return v;
}

static void bits_to_bytes(const uint8_t *bits, int off, int nbytes, uint8_t *out)
{
	for (int i = 0; i < nbytes; i++)
		out[i] = (uint8_t)bits_get(bits, off + i * 8, 8);
}

static void bytes_to_bits(const uint8_t *bytes, int nbytes, uint8_t *bits)
{
	for (int i = 0; i < nbytes; i++)
		for (int k = 0; k < 8; k++)
			bits[i * 8 + k] = (uint8_t)((bytes[i] >> (7 - k)) & 1u);
}

static int popcount32(uint32_t x)
{
	int c = 0;

	while (x) {
		x &= x - 1u;
		c++;
	}
	return c;
}

void esb_scan_cfg_default(struct esb_scan_cfg *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->try_enhanced = 1;
	cfg->try_legacy = 0;
	cfg->try_xn297 = 0;
	cfg->xn297_crc_init = 0xB5D2u;
	cfg->xn297_crc_xorout = 0x0000u;
	cfg->crc8 = 0;
	cfg->require_preamble = 1;
	cfg->addr_min = ESB_ADDR_MIN;
	cfg->addr_max = ESB_ADDR_MAX;
}

/* Check nRF24 1-byte alternating preamble immediately before `off`.
 * 0xAA if addr MSB == 1, 0x55 if addr MSB == 0. Allow up to 1 bit error on the 8-bit preamble
 * (or require exact match of the final 4 alternating bits if off < 8). */
static int esb_preamble_ok(const uint8_t *bits, int off)
{
	uint8_t first_bit = bits[off] & 1u;
	uint8_t want = first_bit ? 0xAAu : 0x55u;

	if (off >= 8) {
		uint8_t pre = (uint8_t)bits_get(bits, off - 8, 8);

		return popcount32((uint32_t)(pre ^ want)) <= 1;
	}
	if (off >= 4) {
		uint8_t pre4 = (uint8_t)bits_get(bits, off - 4, 4);

		return pre4 == (want & 0x0Fu);
	}
	return 1;
}

/* Check XN297 3-byte hardware preamble 0x71 0x0F 0x55 immediately before `off`. */
static int xn297_preamble_ok(const uint8_t *bits, int off)
{
	if (off < 24)
		return 0;
	uint32_t pre = bits_get(bits, off - 24, 24);

	return popcount32(pre ^ 0x710F55u) <= 1;
}

/* Reject degenerate addresses that cannot be valid nRF24L01+ hardware addresses (PS §7.3.2):
 * all-0 / all-1 / single-transition runs, 3+ consecutive 0x00/0xFF bytes, and preamble
 * continuations within a few bit flips of 0x5555... or 0xAAAA.... */
static int addr_degenerate(const uint8_t *addr, int len)
{
	int trans = 0;
	int prev = (addr[0] >> 7) & 1;
	int d55 = 0, daa = 0;
	int zrun = 0, frun = 0;

	for (int i = 0; i < len; i++) {
		uint8_t b = addr[i];

		d55 += popcount32((uint32_t)(b ^ 0x55u));
		daa += popcount32((uint32_t)(b ^ 0xAAu));
		if (b == 0x00u) {
			if (++zrun >= (len >= 5 ? 3 : 2))
				return 1;
		} else {
			zrun = 0;
		}
		if (b == 0xFFu) {
			if (++frun >= (len >= 5 ? 3 : 2))
				return 1;
		} else {
			frun = 0;
		}
		for (int bit = 7; bit >= 0; bit--) {
			int cur = (b >> bit) & 1;

			if (cur != prev)
				trans++;
			prev = cur;
		}
	}
	int max_pat_err = (len >= 5) ? 4 : 2;

	return trans <= 2 || trans >= len * 8 - 2 || d55 <= max_pat_err || daa <= max_pat_err;
}

#define PACK_MAX_BITS 16384

/* ---- Enhanced ShockBurst (with 9-bit PCF) ----------------------------------------------------- */

static int try_enhanced(const uint8_t *bits, int nbits, const uint8_t (*pbytes)[PACK_MAX_BITS / 8 + 1],
			int off, int addr_len, int crc_len, struct esb_packet *p)
{
	int pcf_at = off + addr_len * 8;

	if (pcf_at + 9 > nbits)
		return 0;
	int payload_len;
	uint8_t pcf_hi;

	if (pbytes) {
		pcf_hi = pbytes[pcf_at & 7][pcf_at >> 3];
		payload_len = (int)(pcf_hi >> 2);
	} else {
		pcf_hi = pack_byte(bits + pcf_at);
		payload_len = (int)(pcf_hi >> 2);
	}
	if (payload_len > ESB_PAYLOAD_MAX)
		return 0;
	int body = addr_len * 8 + 9 + payload_len * 8;
	int total = body + crc_len * 8;

	if (off + total > nbits)
		return 0;

	uint8_t addr_tmp[ESB_ADDR_MAX];
	uint8_t pay_tmp[ESB_PAYLOAD_MAX];
	const uint8_t *ab, *pb;
	uint16_t want, got;
	int pay_off = pcf_at + 9;
	int crc_off = off + body;
	uint8_t no_ack_bit = bits[pcf_at + 8] & 1u;

	if (pbytes) {
		crc_init_tabs();
		ab = &pbytes[off & 7][off >> 3];
		pb = &pbytes[pay_off & 7][pay_off >> 3];
		const uint8_t *cb = &pbytes[crc_off & 7][crc_off >> 3];

		if (crc_len == 2) {
			uint16_t crc = 0xFFFFu;

			for (int k = 0; k < addr_len; k++)
				crc = crc16_step_byte(crc, ab[k]);
			crc = crc16_step_byte(crc, pcf_hi);
			crc ^= (uint16_t)((uint16_t)no_ack_bit << 15);
			crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
			for (int k = 0; k < payload_len; k++)
				crc = crc16_step_byte(crc, pb[k]);
			want = crc;
			got = (uint16_t)(((uint16_t)cb[0] << 8) | cb[1]);
		} else {
			uint8_t crc = 0xFFu;

			for (int k = 0; k < addr_len; k++)
				crc = crc8_step_byte(crc, ab[k]);
			crc = crc8_step_byte(crc, pcf_hi);
			crc ^= (uint8_t)(no_ack_bit << 7);
			crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x07u) : (uint8_t)(crc << 1);
			for (int k = 0; k < payload_len; k++)
				crc = crc8_step_byte(crc, pb[k]);
			want = crc;
			got = cb[0];
		}
	} else {
		want = (crc_len == 1) ? esb_crc8(bits + off, body) : esb_crc16(bits + off, body);
		got = (uint16_t)bits_get(bits, crc_off, crc_len * 8);
		bits_to_bytes(bits, off, addr_len, addr_tmp);
		ab = addr_tmp;
		pb = NULL;
	}

	if (want != got)
		return 0;
	if (addr_degenerate(ab, addr_len))
		return 0;

	memset(p, 0, sizeof(*p));
	memcpy(p->addr, ab, (size_t)addr_len);
	p->addr_len = addr_len;
	p->payload_len = payload_len;
	if (pb) {
		if (payload_len > 0)
			memcpy(p->payload, pb, (size_t)payload_len);
	} else {
		bits_to_bytes(bits, pay_off, payload_len, pay_tmp);
		if (payload_len > 0)
			memcpy(p->payload, pay_tmp, (size_t)payload_len);
	}
	p->pid = (int)(pcf_hi & 3u);
	p->no_ack = (int)no_ack_bit;
	p->crc_len = crc_len;
	p->crc = got;
	p->kind = ESB_ENHANCED;
	p->bit_offset = off;
	return total;
}

/* ---- Legacy ShockBurst (no PCF, single-pass O(L) byte-table CRC across all addr lengths) ------ */

static int try_legacy_all_fast(const uint8_t *raw, int max_bytes, int off, int amin, int amax,
			       int crc_len, struct esb_packet *p)
{
	int max_body = max_bytes - crc_len;

	if (max_body < amin)
		return 0;
	if (max_body > amax + ESB_PAYLOAD_MAX)
		max_body = amax + ESB_PAYLOAD_MAX;

	crc_init_tabs();
	int best_a = 0, best_pl = -1;
	uint16_t best_crc = 0;

	if (crc_len == 2) {
		uint16_t crc = 0xFFFFu;

		for (int i = 0; i < max_body; i++) {
			crc = crc16_step_byte(crc, raw[i]);
			int body = i + 1;

			if (body < amin)
				continue;
			uint16_t got = (uint16_t)(((uint16_t)raw[body] << 8) | raw[body + 1]);

			if (crc != got)
				continue;
			int a_hi = body < amax ? body : amax;
			int a_lo = body - ESB_PAYLOAD_MAX > amin ? body - ESB_PAYLOAD_MAX : amin;

			for (int a = a_hi; a >= a_lo; a--) {
				int pl = body - a;

				if (addr_degenerate(raw, a))
					continue;
				if (a > best_a || (a == best_a && pl > best_pl)) {
					best_a = a;
					best_pl = pl;
					best_crc = got;
				}
				break;
			}
		}
	} else {
		uint8_t crc = 0xFFu;

		for (int i = 0; i < max_body; i++) {
			crc = crc8_step_byte(crc, raw[i]);
			int body = i + 1;

			if (body < amin + 1)
				continue;
			uint8_t got = raw[body];

			if (crc != got)
				continue;
			int a_hi = (body - 1) < amax ? (body - 1) : amax;
			int a_lo = body - ESB_PAYLOAD_MAX > amin ? body - ESB_PAYLOAD_MAX : amin;

			for (int a = a_hi; a >= a_lo; a--) {
				int pl = body - a;

				if (pl < 1 || addr_degenerate(raw, a))
					continue;
				if (a > best_a || (a == best_a && pl > best_pl)) {
					best_a = a;
					best_pl = pl;
					best_crc = got;
				}
				break;
			}
		}
	}
	if (best_pl < 0)
		return 0;
	memset(p, 0, sizeof(*p));
	memcpy(p->addr, raw, (size_t)best_a);
	p->addr_len = best_a;
	if (best_pl > 0)
		memcpy(p->payload, raw + best_a, (size_t)best_pl);
	p->payload_len = best_pl;
	p->crc_len = crc_len;
	p->crc = best_crc;
	p->kind = ESB_LEGACY;
	p->bit_offset = off;
	return (best_a + best_pl + crc_len) * 8;
}

/* ---- Real XN297 standard (no PCF, after 0x71 0x0F 0x55 preamble) ------------------------------
 *
 * On air after 0x71 0x0F 0x55:
 *   onair[0 .. addr_len-1]                 = addr[k] ^ xn297_scramble[k]
 *   onair[addr_len .. addr_len+pl-1]       = bitrev(payload[j]) ^ xn297_scramble[addr_len+j]
 *   onair[addr_len+pl .. addr_len+pl+1]    = crc_hi/lo ^ xn297_scramble[addr_len+pl .. +1]
 * Hardware CRC-16 (poly 0x1021, init = crc_init) runs over the unscrambled air-order bytes
 * [addr[0..addr_len-1] | bitrev(payload[0..pl-1])] (equivalently CRC over on-air scrambled bytes
 * XORed with the length-dependent scramble CRC xorout), plus optional clone `crc_xorout`. */
static int try_xn297_standard(const uint8_t *bits, int nbits, int off, int addr_len,
			      uint16_t crc_init, uint16_t crc_xorout, struct esb_packet *p)
{
	int max_bytes = (nbits - off) / 8;
	int max_pl = max_bytes - addr_len - 2;

	if (max_pl < 1)
		return 0;
	if (max_pl > ESB_PAYLOAD_MAX)
		max_pl = ESB_PAYLOAD_MAX;

	/* Descramble all candidate bytes once, then advance CRC incrementally across lengths 1..max_pl. */
	uint8_t descr[ESB_ADDR_MAX + ESB_PAYLOAD_MAX + 2];
	int total_avail = addr_len + max_pl + 2;

	for (int k = 0; k < total_avail; k++) {
		uint8_t onair = (uint8_t)bits_get(bits, off + k * 8, 8);
		uint8_t s = (k < XN297_SCRAMBLE_LEN) ? xn297_scramble[k] : 0;

		descr[k] = (uint8_t)(onair ^ s);
	}

	uint8_t cbits[8];
	uint16_t crc = crc_init;

	for (int k = 0; k < addr_len; k++) {
		bytes_to_bits(&descr[k], 1, cbits);
		crc = esb_crc(cbits, 8, 0x1021u, crc, 16);
	}
	for (int pl = 1; pl <= max_pl; pl++) {
		bytes_to_bits(&descr[addr_len + pl - 1], 1, cbits);
		crc = esb_crc(cbits, 8, 0x1021u, crc, 16);
		uint16_t want = (uint16_t)(crc ^ crc_xorout);
		uint16_t got = (uint16_t)(((uint16_t)descr[addr_len + pl] << 8) | descr[addr_len + pl + 1]);

		if (want == got) {
			memset(p, 0, sizeof(*p));
			memcpy(p->addr, descr, (size_t)addr_len);
			p->addr_len = addr_len;
			for (int j = 0; j < pl; j++)
				p->payload[j] = esb_bitrev8(descr[addr_len + j]);
			p->payload_len = pl;
			p->crc_len = 2;
			p->crc = got;
			p->kind = ESB_XN297;
			p->bit_offset = off;
			return (addr_len + pl + 2) * 8;
		}
	}
	return 0;
}

/* ---- Real XN297 Enhanced (9-bit PCF after 0x71 0x0F 0x55 preamble, XN297L enhanced mode) ------
 *
 * Unscrambled bitstream after 0x71 0x0F 0x55:
 *   addr(addr_len*8) | PCF(9b: len:6, pid:2, no_ack:1) | bitrev(payload(pl*8)) | CRC16(16b)
 * XORed bit-for-bit with xn297_scramble[] (MSB-first). */
static int try_xn297_enhanced(const uint8_t *bits, int nbits, int off, int addr_len,
			      uint16_t crc_init, uint16_t crc_xorout, struct esb_packet *p)
{
	int pcf_at = addr_len * 8;

	if (off + pcf_at + 9 + 16 > nbits)
		return 0;

	/* Descramble address + 9-bit PCF first to read payload length. */
	uint8_t scr_bits[XN297_SCRAMBLE_LEN * 8];
	uint8_t dbits[ESB_BODY_BITS_MAX + 16];
	int head_bits = pcf_at + 9;

	bytes_to_bits(xn297_scramble, XN297_SCRAMBLE_LEN, scr_bits);
	for (int i = 0; i < head_bits; i++) {
		uint8_t sb = (i < XN297_SCRAMBLE_LEN * 8) ? scr_bits[i] : 0;

		dbits[i] = (uint8_t)((bits[off + i] & 1u) ^ sb);
	}
	int pl = (int)bits_get(dbits, pcf_at, 6);

	if (pl > ESB_PAYLOAD_MAX)
		return 0;
	int body = pcf_at + 9 + pl * 8;
	int total = body + 16;

	if (off + total > nbits)
		return 0;
	for (int i = head_bits; i < total; i++) {
		uint8_t sb = (i < XN297_SCRAMBLE_LEN * 8) ? scr_bits[i] : 0;

		dbits[i] = (uint8_t)((bits[off + i] & 1u) ^ sb);
	}
	uint16_t want = (uint16_t)(esb_crc(dbits, body, 0x1021u, crc_init, 16) ^ crc_xorout);
	uint16_t got = (uint16_t)bits_get(dbits, body, 16);

	if (want != got)
		return 0;

	memset(p, 0, sizeof(*p));
	bits_to_bytes(dbits, 0, addr_len, p->addr);
	p->addr_len = addr_len;
	p->pid = (int)bits_get(dbits, pcf_at + 6, 2);
	p->no_ack = (int)bits_get(dbits, pcf_at + 8, 1);
	p->payload_len = pl;
	for (int j = 0; j < pl; j++)
		p->payload[j] = esb_bitrev8((uint8_t)bits_get(dbits, pcf_at + 9 + j * 8, 8));
	p->crc_len = 2;
	p->crc = got;
	p->kind = ESB_XN297_ENHANCED;
	p->bit_offset = off;
	return total;
}

/* ---- Extended 9-bit Header / 257-bit ShockBurst (MSB=1 + seq8 + 31B payload + CRC-16) ---------
 *
 * Used by Si24R1 / BK2425 wideband video links where the 9-bit PCF field is repurposed as
 * [1 (1b) | seq8 (8b)] followed by a fixed 31-byte payload (257 body bits after the 5-byte
 * address) and CRC-16-CCITT. Disjoint from standard ESB because bit 0 of the 9-bit field is 1
 * (standard ESB payload_len is 0..32 -> MSB=0 for 0..31, and 32 has 32B = 265b, not 257b).
 * Stored losslessly as payload[0] = seq8, payload[1..31] = 31-byte payload (payload_len = 32). */
static int try_ext9(const uint8_t *bits, int nbits, const uint8_t (*pbytes)[PACK_MAX_BITS / 8 + 1],
		    int off, int addr_len, struct esb_packet *p)
{
	const int body_bits = addr_len * 8 + 257;
	const int total_bits = body_bits + 16;

	if (off + total_bits > nbits)
		return 0;
	if ((bits[off + addr_len * 8] & 1u) == 0)
		return 0;

	crc_init_tabs();
	uint8_t addr_tmp[ESB_ADDR_MAX];
	uint16_t crc = 0xFFFFu;

	if (pbytes) {
		const uint8_t *ab = &pbytes[off & 7][off >> 3];

		for (int k = 0; k < addr_len; k++) {
			addr_tmp[k] = ab[k];
			crc = crc16_step_byte(crc, ab[k]);
		}
	} else {
		for (int k = 0; k < addr_len; k++) {
			addr_tmp[k] = pack_byte(bits + off + k * 8);
			crc = crc16_step_byte(crc, addr_tmp[k]);
		}
	}
	/* Step CRC-16 by the 1-bit MSB=1 flag. */
	crc ^= 0x8000u;
	crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);

	int tail_off = off + addr_len * 8 + 1;
	uint8_t tail_tmp[34];
	const uint8_t *tail;

	if (pbytes) {
		tail = &pbytes[tail_off & 7][tail_off >> 3];
	} else {
		for (int k = 0; k < 34; k++)
			tail_tmp[k] = pack_byte(bits + tail_off + k * 8);
		tail = tail_tmp;
	}
	for (int k = 0; k < 32; k++)
		crc = crc16_step_byte(crc, tail[k]);
	uint16_t got = (uint16_t)(((uint16_t)tail[32] << 8) | tail[33]);

	if (crc != got)
		return 0;
	if (addr_degenerate(addr_tmp, addr_len))
		return 0;

	memset(p, 0, sizeof(*p));
	memcpy(p->addr, addr_tmp, (size_t)addr_len);
	p->addr_len = addr_len;
	memcpy(p->payload, tail, 32);
	p->payload_len = 32;
	p->crc_len = 2;
	p->crc = got;
	p->kind = ESB_EXT9;
	p->bit_offset = off;
	return total_bits;
}

static int try_at_offset(const uint8_t *bits, int nbits, const uint8_t (*pbytes)[PACK_MAX_BITS / 8 + 1],
			 int off, int amin, int amax, const struct esb_scan_cfg *cfg, struct esb_packet *p)
{
	int consumed = 0;
	int esb_pre, exact_pre;

	if (!cfg->require_preamble) {
		esb_pre = 1;
		exact_pre = 1;
	} else if (pbytes && off >= 8) {
		int po = off - 8;
		uint8_t b0 = bits[off] & 1u;
		uint8_t pb = pbytes[po & 7][po >> 3];

		esb_pre = pre_ok_tab[b0][pb];
		exact_pre = (pb == (b0 ? 0xAAu : 0x55u));
	} else {
		esb_pre = esb_preamble_ok(bits, off);
		exact_pre = esb_pre;
	}
	int xn_pre = cfg->try_xn297 && xn297_preamble_ok(bits, off);

	if (!esb_pre && !xn_pre)
		return 0;

	/* Try XN297 first when the distinctive 24-bit 0x71 0x0F 0x55 preamble matches. */
	if (xn_pre) {
		for (int a = amax; a >= amin && !consumed; a--) {
			consumed = try_xn297_enhanced(bits, nbits, off, a, cfg->xn297_crc_init,
						      cfg->xn297_crc_xorout, p);
			if (!consumed)
				consumed = try_xn297_standard(bits, nbits, off, a, cfg->xn297_crc_init,
							      cfg->xn297_crc_xorout, p);
		}
	}

	if (!consumed && esb_pre) {
		/* Prefer stronger CRC-16 Enhanced (and 257-bit ext9) before CRC-8 or 256-bit Legacy. */
		if (cfg->try_enhanced) {
			for (int a = amax; a >= amin && !consumed; a--)
				consumed = try_enhanced(bits, nbits, pbytes, off, a, 2, p);
			if (!consumed && amax >= ESB_ADDR_MAX)
				consumed = try_ext9(bits, nbits, pbytes, off, ESB_ADDR_MAX, p);
			if (!consumed && cfg->crc8) {
				for (int a = amax; a >= amin && !consumed; a--)
					consumed = try_enhanced(bits, nbits, pbytes, off, a, 1, p);
			}
		} else if (cfg->try_legacy && amax >= ESB_ADDR_MAX) {
			consumed = try_ext9(bits, nbits, pbytes, off, ESB_ADDR_MAX, p);
		}
		if (!consumed && cfg->try_legacy && exact_pre) {
			int max_bytes = (nbits - off) / 8;
			uint8_t tmp[ESB_ADDR_MAX + ESB_PAYLOAD_MAX + 2];
			const uint8_t *raw;

			if (pbytes) {
				raw = &pbytes[off & 7][off >> 3];
			} else {
				int nb = max_bytes > (int)sizeof(tmp) ? (int)sizeof(tmp) : max_bytes;

				for (int k = 0; k < nb; k++)
					tmp[k] = pack_byte(bits + off + k * 8);
				raw = tmp;
				max_bytes = nb;
			}
			consumed = try_legacy_all_fast(raw, max_bytes, off, amin, amax, 2, p);
			if (!consumed && cfg->crc8)
				consumed = try_legacy_all_fast(raw, max_bytes, off, amin, amax, 1, p);
		}
	}
	return consumed;
}

int esb_scan(const uint8_t *bits, int nbits, const struct esb_scan_cfg *cfg, esb_found_fn cb, void *ctx)
{
	int found = 0;
	int amin = (cfg->addr_min >= ESB_ADDR_MIN && cfg->addr_min <= ESB_ADDR_MAX) ? cfg->addr_min : ESB_ADDR_MIN;
	int amax = (cfg->addr_max >= amin && cfg->addr_max <= ESB_ADDR_MAX) ? cfg->addr_max : ESB_ADDR_MAX;
	uint8_t pbytes_buf[8][PACK_MAX_BITS / 8 + 1];
	const uint8_t (*pbytes)[PACK_MAX_BITS / 8 + 1] = NULL;

	if ((cfg->try_legacy || cfg->try_enhanced) && nbits <= PACK_MAX_BITS) {
		crc_init_tabs();
		uint32_t sr = 0;

		for (int i = 0; i < nbits; i++) {
			sr = (sr << 1) | (uint32_t)(bits[i] & 1u);
			if (i >= 7) {
				int o = i - 7;

				pbytes_buf[o & 7][o >> 3] = (uint8_t)sr;
			}
		}
		pbytes = pbytes_buf;
	}

	/* Buffer hits within the burst so ambiguous 256-bit Legacy vs 257-bit Ext9 CRC-16
	 * collisions (which occur 50% of the time when bit 0 == 1 and next_bit == 0) are
	 * resolved cleanly by the burst's unambiguous packets. */
	struct scan_hit {
		struct esb_packet p;
		struct esb_packet alt_leg;
		int is_ambig;
	} hits[64];
	int n_hits = 0, n_ext9_only = 0, n_leg32_only = 0, n_5b_hits = 0;
	int last_ext9_end = -1;
	uint8_t last_ext9_pfx[4] = { 0 };

	for (int off = 0; off + amin * 8 + 8 <= nbits; off++) {
		struct esb_packet p;
		int consumed = try_at_offset(bits, nbits, pbytes, off, amin, amax, cfg, &p);

		/* Back-to-back 257-bit video packets have only ~9 bits between CRC end and next address;
		 * if PA ramp-up corrupts >= 2 bits of the 8-bit preamble, still match an exact 32-bit
		 * address prefix + 16-bit CRC-16 follow-on packet (48-bit combined validation). */
		if (!consumed && last_ext9_end >= 0 && off >= last_ext9_end && off <= last_ext9_end + 24 &&
		    pbytes && amax >= ESB_ADDR_MAX && (cfg->try_enhanced || cfg->try_legacy) &&
		    off + ESB_ADDR_MAX * 8 + 257 + 16 <= nbits) {
			const uint8_t *ab = &pbytes[off & 7][off >> 3];

			if (ab[0] == last_ext9_pfx[0] && ab[1] == last_ext9_pfx[1] &&
			    ab[2] == last_ext9_pfx[2] && ab[3] == last_ext9_pfx[3])
				consumed = try_ext9(bits, nbits, pbytes, off, ESB_ADDR_MAX, &p);
		}

		if (!consumed)
			continue;

		/* Guard against 1..7 bit preamble-shifted CRC-16 collisions (0x55/0xAA preambles repeat
		 * every 2 bits, so walking left-to-right can hit a false CRC-16 at off-1..off-7 before
		 * reaching the true 5-byte packet at off):
		 *  - For Legacy (no PCF), discard if ANY Enhanced/Ext9 or longer Legacy starts 1..7 bits
		 *    later, and require physical burst-end / follow-on packet alignment.
		 *  - For Enhanced/Ext9, discard if a stronger 5-byte Enhanced/Ext9 starts 1..7 bits later
		 *    (longer addr_len, or same addr_len when `off` sits inside `off+la`'s exact preamble). */
		if (p.crc_len == 2 && p.kind != ESB_XN297 && p.kind != ESB_XN297_ENHANCED) {
			int reject = 0;

			for (int la = 1; la <= 7 && off + la + amin * 8 + 8 <= nbits; la++) {
				struct esb_packet q;
				int qc = try_at_offset(bits, nbits, pbytes, off + la, amin, amax, cfg, &q);

				if (!qc || q.crc_len != 2)
					continue;
				if (p.kind == ESB_LEGACY) {
					if (q.kind != ESB_LEGACY || q.addr_len > p.addr_len ||
					    (q.addr_len == p.addr_len && q.payload_len > p.payload_len)) {
						reject = 1;
						break;
					}
				} else if (q.kind != ESB_LEGACY) {
					if (q.addr_len > p.addr_len) {
						reject = 1;
						break;
					}
					if (q.addr_len == p.addr_len && off + la >= 8) {
						uint8_t want_q = (bits[off + la] & 1u) ? 0xAAu : 0x55u;
						uint8_t pre_q = pbytes ? pbytes[(off + la - 8) & 7][(off + la - 8) >> 3]
								       : (uint8_t)bits_get(bits, off + la - 8, 8);
						uint8_t want_p = (bits[off] & 1u) ? 0xAAu : 0x55u;
						uint8_t pre_p = (off >= 8)
									? (pbytes ? pbytes[(off - 8) & 7][(off - 8) >> 3]
										  : (uint8_t)bits_get(bits, off - 8, 8))
									: want_p;

						/* `q` has an exact 8-bit alternating preamble (meaning `off` is
						 * inside `q`'s preamble) while `p` has a weaker preamble or starts
						 * with preamble-bleed byte 0x55/0xAA/0xAB/0x54. */
						if (pre_q == want_q &&
						    (pre_p != want_p || p.addr[0] == 0x55u || p.addr[0] == 0xAAu ||
						     p.addr[0] == 0xABu || p.addr[0] == 0x54u)) {
							reject = 1;
							break;
						}
					}
				}
			}
			if (p.kind == ESB_LEGACY && !reject) {
				int end = off + consumed;

				if (end < nbits - 64) {
					int ok = 0;

					if (p.payload_len == ESB_PAYLOAD_MAX) {
						for (int k = end + 6; k <= end + 28 && k < nbits; k++) {
							if (esb_preamble_ok(bits, k)) {
								ok = 1;
								break;
							}
						}
					}
					if (!ok) {
						for (int k = end + 4; k <= end + 40 && k + amin * 8 + 8 <= nbits; k++) {
							struct esb_packet nxt;

							if (try_at_offset(bits, nbits, pbytes, k, amin, amax, cfg, &nxt) > 0 &&
							    nxt.crc_len == 2) {
								ok = 1;
								break;
							}
						}
					}
					if (!ok)
						reject = 1;
				}
			}
			if (reject)
				continue;
		}
		if (p.addr_len == ESB_ADDR_MAX && p.crc_len == 2)
			n_5b_hits++;

		struct scan_hit h = { .p = p, .is_ambig = 0 };
		int step = consumed;

		if (p.kind == ESB_EXT9 && cfg->try_legacy) {
			/* Check if 256-bit Legacy (5B addr + 32B payload) also matches at `off`. */
			int max_bytes = (nbits - off) / 8;
			uint8_t tmp[ESB_ADDR_MAX + ESB_PAYLOAD_MAX + 2];
			const uint8_t *raw;

			if (pbytes) {
				raw = &pbytes[off & 7][off >> 3];
			} else {
				int nb = max_bytes > (int)sizeof(tmp) ? (int)sizeof(tmp) : max_bytes;

				for (int k = 0; k < nb; k++)
					tmp[k] = pack_byte(bits + off + k * 8);
				raw = tmp;
				max_bytes = nb;
			}
			struct esb_packet leg;
			int lc = try_legacy_all_fast(raw, max_bytes, off, ESB_ADDR_MAX, ESB_ADDR_MAX, 2, &leg);

			if (lc > 0 && leg.addr_len == ESB_ADDR_MAX && leg.payload_len == ESB_PAYLOAD_MAX) {
				h.alt_leg = leg;
				h.is_ambig = 1;
				step = lc;	/* advance by shorter 312b so next packet at +312 or +313 is seen */
			} else {
				n_ext9_only++;
			}
		} else if (p.kind == ESB_LEGACY && p.crc_len == 2 &&
			   p.addr_len == ESB_ADDR_MAX && p.payload_len == ESB_PAYLOAD_MAX) {
			n_leg32_only++;
		}

		if (n_hits < 64) {
			hits[n_hits++] = h;
		} else {
			if (cb)
				cb(ctx, &h.p);
			found++;
		}
		if (p.kind == ESB_EXT9 && p.addr_len == ESB_ADDR_MAX) {
			last_ext9_end = off + step;
			memcpy(last_ext9_pfx, p.addr, 4);
		}
		if (p.crc_len == 2)
			off += step - 1;
	}

	int prefer_legacy = (n_leg32_only > 0 && n_ext9_only == 0);
	int unresolved = (n_leg32_only == 0 && n_ext9_only == 0);

	for (int i = 0; i < n_hits; i++) {
		/* Suppress 3-byte preamble-bleed matches (addr[0] == 0x55/0xAA) inside a burst
		 * that already carries valid 5-byte CRC-16 packets. */
		if (n_5b_hits > 0 && hits[i].p.addr_len == 3 &&
		    (hits[i].p.addr[0] == 0x55u || hits[i].p.addr[0] == 0xAAu))
			continue;
		if (hits[i].is_ambig && prefer_legacy) {
			if (cb)
				cb(ctx, &hits[i].alt_leg);
		} else {
			if (hits[i].is_ambig && unresolved)
				hits[i].p.ambig_leg32 = 1;
			if (cb)
				cb(ctx, &hits[i].p);
		}
		found++;
	}
	return found;
}
