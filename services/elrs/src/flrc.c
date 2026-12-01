// SPDX-License-Identifier: MIT
/* ExpressLRS 2.4 GHz FLRC demodulator (elrs.h).
 *
 * SX1280 FLRC mode used by F1000 / F500 / D500 / D250:
 *   - Coherent GMSK, BT = 1, 0.65 Mb/s in 0.6 MHz, sampled here at 2.6 Msps (SPS = 4).
 *   - On-air frame (257 bits ≈ 395 us):
 *       32-bit AGC preamble + 21-bit alternating preamble (53 bits)
 *       32-bit sync word (= OtaGetUidSeed() on SX1280 -> full 31-bit FHSS seed!)
 *       172 coded bits = (64 payload + 16 hw CRC + 6 zero tail) * 2 (K=7, CR 1/2)
 *   - Hardware CRC-16: polynomial 0x3D65, seed = OtaCrcInitializer.
 *   - Reuses sniffer/src/viterbi.c directly for standard K=7 (133, 171) octal polynomials,
 *     and supports empirical bit-deinterleaver permutations and alternate K=7 generator
 *     polynomials loaded via --li-table without recompiling.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "elrs.h"
#include "viterbi.h"

/* Fast rational atan2f approximation (max error < 0.005 rad = 0.28 deg, ~8x faster than libm). */
static inline float fast_atan2f(float y, float x)
{
	const float pi = 3.14159265f;
	const float pi2 = 1.57079633f;
	float ax = fabsf(x), ay = fabsf(y);

	if (ax < 1e-20f && ay < 1e-20f)
		return 0.0f;
	float a = (ax < ay) ? (ax / ay) : (ay / ax);
	float s = a * a;
	float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;

	if (ay > ax)
		r = pi2 - r;
	if (x < 0.0f)
		r = pi - r;
	return y < 0.0f ? -r : r;
}

#if defined(__ARM_NEON)
static inline float32x4_t neon_atan2f(float32x4_t y, float32x4_t x)
{
	const float32x4_t v_zero = vdupq_n_f32(0.0f);
	const float32x4_t v_eps = vdupq_n_f32(1e-20f);
	const float32x4_t v_pi = vdupq_n_f32(3.14159265f);
	const float32x4_t v_pi2 = vdupq_n_f32(1.57079633f);
	const float32x4_t c0 = vdupq_n_f32(-0.0464964749f);
	const float32x4_t c1 = vdupq_n_f32(0.15931422f);
	const float32x4_t c2 = vdupq_n_f32(-0.327622764f);

	float32x4_t ax = vabsq_f32(x);
	float32x4_t ay = vabsq_f32(y);
	float32x4_t mn = vminq_f32(ax, ay);
	float32x4_t mx = vmaxq_f32(ax, ay);
	float32x4_t denom = vmaxq_f32(mx, v_eps);
	float32x4_t inv = vrecpeq_f32(denom);

	inv = vmulq_f32(inv, vrecpsq_f32(denom, inv));
	float32x4_t a = vmulq_f32(mn, inv);
	float32x4_t s = vmulq_f32(a, a);
	float32x4_t poly = vmlaq_f32(c2, s, vmlaq_f32(c1, s, c0));
	float32x4_t r = vmlaq_f32(a, vmulq_f32(poly, s), a);

	r = vbslq_f32(vcgtq_f32(ay, ax), vsubq_f32(v_pi2, r), r);
	r = vbslq_f32(vcltq_f32(x, v_zero), vsubq_f32(v_pi, r), r);
	r = vbslq_f32(vcltq_f32(y, v_zero), vnegq_f32(r), r);
	return vbslq_f32(vcltq_f32(mx, v_eps), v_zero, r);
}
#endif

#define FLRC_SPS 4			/* 2.6 Msps / 0.65 Mbps = 4 samples per bit */
#define FLRC_PREAMBLE_BITS 53		/* 32 AGC + 21 sync preamble */
#define FLRC_SYNC_BITS 32
#define FLRC_DATA_BITS 86		/* 64 payload + 16 CRC16 + 6 zero tail */
#define FLRC_CODED_BITS (FLRC_DATA_BITS * 2)	/* 172 coded bits */
#define FLRC_MAX_BITS 1536

/* ---- LR1121 2.4 GHz GFSK 300 kbps (DK500 / K1000 / DK250) tables & decoder -------------------- */

/* Semtech LR1121 GFSK PN9 whitening (x^9 + x^5 + 1, default seed 0x0100, bit-wise MSB-first). */
static const uint8_t lr1121_pn9[14] = {
	0x00u, 0x88u, 0xc8u, 0xeau, 0xd8u, 0xe2u, 0x54u,
	0x6cu, 0xf9u, 0xe2u, 0xdcu, 0xa4u, 0x13u, 0x3au,
};

/* ExpressLRS Hamming(7,4) codewords (exact match to ExpressLRS src/lib/FEC/hamming.cpp). */
static const uint8_t elrs_hamming74[16] = {
	0x00u, 0x71u, 0x62u, 0x13u, 0x54u, 0x25u, 0x36u, 0x47u,
	0x38u, 0x49u, 0x5Au, 0x2Bu, 0x6Cu, 0x1Du, 0x0Eu, 0x7Fu,
};

static uint8_t hamming74_decode_one(uint8_t cw, int *errs)
{
	cw &= 0x7Fu;
	for (uint8_t d = 0; d < 16; d++) {
		if (elrs_hamming74[d] == cw)
			return d;
	}
	for (uint8_t d = 0; d < 16; d++) {
		uint8_t x = (uint8_t)(elrs_hamming74[d] ^ cw);

		if ((x & (uint8_t)(x - 1u)) == 0u) {
			if (errs)
				(*errs)++;
			return d;
		}
	}
	if (errs)
		(*errs) += 2;
	return 0;
}

/* ExpressLRS LR1121 2.4 GHz FECDecode: deinterleave 14 bytes -> 16 x Hamming(7,4) -> 8 OTA4 bytes. */
static int lr1121_fec_decode(const uint8_t in[14], uint8_t out[8])
{
	uint8_t enc[16] = { 0 };
	int errs = 0;

	for (int i = 0; i < 8; i++) {
		for (int j = 0; j < 7; j++) {
			enc[i + 0] |= (uint8_t)(((in[j * 2 + 0] >> i) & 1u) << j);
			enc[i + 8] |= (uint8_t)(((in[j * 2 + 1] >> i) & 1u) << j);
		}
	}
	for (int i = 0; i < 8; i++) {
		uint8_t lo = hamming74_decode_one(enc[i * 2 + 0], &errs);
		uint8_t hi = hamming74_decode_one(enc[i * 2 + 1], &errs);

		out[i] = (uint8_t)(lo | (hi << 4));
	}
	return errs;
}

/* Recover 14-bit ELRS CRC initializer (poly 0x2E57) for self-consistency check against GFSK sync word. */
static uint16_t gfsk_crc14_recover(const uint8_t pkt[8])
{
	uint8_t tmp[7];
	uint16_t rx_crc = (uint16_t)(((uint16_t)(pkt[0] >> 2) << 8) | pkt[7]);
	uint16_t c0 = 0;

	memcpy(tmp, pkt, 7);
	tmp[0] &= 0x03u;
	for (int i = 0; i < 7; i++) {
		c0 ^= (uint16_t)((uint16_t)tmp[i] << 6);
		for (int b = 0; b < 8; b++)
			c0 = (c0 & 0x2000u) ? (uint16_t)(((c0 << 1) ^ 0x2E57u) & 0x3FFFu)
					    : (uint16_t)((c0 << 1) & 0x3FFFu);
	}
	uint16_t diff = (uint16_t)((rx_crc ^ c0) & 0x3FFFu);

	for (int s = 0; s < 56; s++)
		diff = (diff & 1u) ? (uint16_t)(((diff ^ 0x2E57u) >> 1) | 0x2000u) : (uint16_t)(diff >> 1);
	return diff;
}

struct elrs_flrc_rx {
	struct elrs_li_table li;
	struct viterbi *vit;
};

/* Hardware CRC-16 (poly 0x3D65, MSB-first, 16-bit seed). */
uint16_t elrs_flrc_crc16(const uint8_t *data, size_t len, uint16_t seed)
{
	uint16_t crc = seed;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)data[i] << 8;
		for (int b = 0; b < 8; b++) {
			if (crc & 0x8000u)
				crc = (uint16_t)((crc << 1) ^ 0x3D65u);
			else
				crc = (uint16_t)(crc << 1);
		}
	}
	return crc;
}

static uint8_t rev7(uint8_t g)
{
	uint8_t r = 0;

	for (int i = 0; i < 7; i++)
		if ((g >> i) & 1u)
			r |= (uint8_t)(1u << (6 - i));
	return r;
}

/* Generic K=7 Viterbi fallback when --li-table specifies custom generator polynomials.
 * Octal polynomials follow IEEE 802.11 / viterbi.c convention (bit 6 = newest u, bit 0 = u-6). */
static int viterbi_decode_custom(uint8_t g0, uint8_t g1, const int8_t *soft, int nbits, uint8_t *bits)
{
	int metric[64], next[64];
	uint64_t dec[FLRC_DATA_BITS];
	int out0[64][2], out1[64][2];
	uint8_t m0 = rev7(g0), m1 = rev7(g1);

	if (nbits <= 0 || nbits > FLRC_DATA_BITS)
		return -1;
	for (unsigned int s = 0; s < 64; s++) {
		for (unsigned int u = 0; u < 2; u++) {
			unsigned int reg = (s << 1) | u;
			int b0 = __builtin_parity(reg & m0);
			int b1 = __builtin_parity(reg & m1);

			out0[s][u] = b0 ? 1 : -1;
			out1[s][u] = b1 ? 1 : -1;
		}
	}
	for (int s = 0; s < 64; s++)
		metric[s] = s ? -1000000 : 0;
	for (int t = 0; t < nbits; t++) {
		int x0 = soft[2 * t], x1 = soft[2 * t + 1];
		uint64_t d = 0;

		for (int s = 0; s < 64; s++)
			next[s] = -1000000;
		for (unsigned int j = 0; j < 32; j++) {
			for (unsigned int u = 0; u < 2; u++) {
				unsigned int ns = (j << 1) | u;
				int m0 = metric[j] + out0[j][u] * x0 + out1[j][u] * x1;
				int m1 = metric[j + 32] + out0[j + 32][u] * x0 + out1[j + 32][u] * x1;

				if (m1 > m0) {
					next[ns] = m1;
					d |= 1ull << ns;
				} else {
					next[ns] = m0;
				}
			}
		}
		memcpy(metric, next, sizeof(metric));
		dec[t] = d;
	}
	unsigned int state = 0;		/* end_state = 0 after 6 zero tail bits */

	for (int t = nbits - 1; t >= 0; t--) {
		bits[t] = (uint8_t)(state & 1u);
		state = (state >> 1) | (unsigned int)((dec[t] >> state) & 1u) << 5;
	}
	return 0;
}

struct elrs_flrc_rx *elrs_flrc_new(const struct elrs_li_table *li)
{
	struct elrs_flrc_rx *rx = calloc(1, sizeof(*rx));

	if (!rx)
		return NULL;
	if (li)
		rx->li = *li;
	rx->vit = viterbi_new(FLRC_DATA_BITS + 8);
	if (!rx->vit) {
		free(rx);
		return NULL;
	}
	return rx;
}

void elrs_flrc_free(struct elrs_flrc_rx *rx)
{
	if (!rx)
		return;
	viterbi_free(rx->vit);
	free(rx);
}

static int decode_at_sync(struct elrs_flrc_rx *rx, const float *soft_f, int n_bits, int sync_pos,
			  uint32_t sync_word, uint8_t out_bytes[8], int *crc_ok)
{
	int payload_pos = sync_pos + FLRC_SYNC_BITS;
	int8_t coded_soft[FLRC_CODED_BITS];
	uint8_t decoded_bits[FLRC_DATA_BITS];

	if (payload_pos + FLRC_CODED_BITS > n_bits)
		return 0;

	/* Normalize soft bit metrics to [-127, 127]. */
	float sum_abs = 0.0f;
	for (int i = 0; i < FLRC_CODED_BITS; i++)
		sum_abs += fabsf(soft_f[payload_pos + i]);
	float scale = sum_abs > 1e-6f ? (64.0f * (float)FLRC_CODED_BITS / sum_abs) : 64.0f;

	for (int k = 0; k < FLRC_CODED_BITS; k++) {
		int src = (rx->li.flrc_has_perm && k < rx->li.flrc_perm_len) ? (int)rx->li.flrc_perm[k] : k;
		float v = src < FLRC_CODED_BITS ? soft_f[payload_pos + src] * scale : 0.0f;

		if (v > 127.0f)
			v = 127.0f;
		if (v < -127.0f)
			v = -127.0f;
		coded_soft[k] = (int8_t)lrintf(v);
	}

	if (rx->li.flrc_has_poly) {
		if (rx->li.flrc_g0 == 0171 && rx->li.flrc_g1 == 0133) {
			/* Swap pairs for (171, 133) vs viterbi.c's (133, 171). */
			for (int i = 0; i < FLRC_DATA_BITS; i++) {
				int8_t tmp = coded_soft[2 * i];
				coded_soft[2 * i] = coded_soft[2 * i + 1];
				coded_soft[2 * i + 1] = tmp;
			}
			viterbi_decode(rx->vit, coded_soft, FLRC_DATA_BITS, decoded_bits, 0);
		} else if (rx->li.flrc_g0 == 0133 && rx->li.flrc_g1 == 0171) {
			viterbi_decode(rx->vit, coded_soft, FLRC_DATA_BITS, decoded_bits, 0);
		} else {
			viterbi_decode_custom(rx->li.flrc_g0, rx->li.flrc_g1, coded_soft, FLRC_DATA_BITS, decoded_bits);
		}
	} else {
		/* Default: standard K=7 rate-1/2 (133, 171) octal via sniffer/src/viterbi.c. */
		viterbi_decode(rx->vit, coded_soft, FLRC_DATA_BITS, decoded_bits, 0);
	}

	/* Pack 64 payload bits + 16 hardware CRC bits (MSB-first per byte). */
	uint8_t buf[10] = { 0 };
	for (int i = 0; i < 80; i++) {
		if (decoded_bits[i])
			buf[i / 8] |= (uint8_t)(1u << (7 - (i & 7)));
	}
	uint16_t rx_crc16 = (uint16_t)((uint16_t)buf[8] << 8 | buf[9]);
	uint16_t uid45_xor_ver = (uint16_t)(sync_word & 0xFFFFu);

	/* Check hardware CRC16 against both ELRS 3.x and 4.x initializer conventions:
	 *   3.x seed = ((UID[4]<<8)|UID[5]) ^ 3  == sync_word & 0xFFFF!
	 *   4.x seed = ((UID[4]<<8)|UID[5]) ^ (4<<8) == (sync_word & 0xFFFF) ^ 0x0404.
	 *   Also check ELRS 3.x/4.x OTA CRC14 inside the 8-byte payload! */
	uint16_t c3 = elrs_flrc_crc16(buf, 8, uid45_xor_ver);
	uint16_t c4 = elrs_flrc_crc16(buf, 8, (uint16_t)(uid45_xor_ver ^ 0x0404u));
	uint16_t c0 = elrs_flrc_crc16(buf, 8, 0);

	/* Verify inner ELRS CRC14 consistency for 3.x (constant init) or 4.x (init ^ nonce). */
	uint16_t init14 = elrs_crc14_recover_init(buf, 8);
	int ota3_ok = (init14 == (uid45_xor_ver & 0x3FFFu));
	int ota4_ok = ((init14 ^ ((uid45_xor_ver ^ 0x0404u) & 0x3FFFu)) < 256u);

	/* Require hardware 16-bit FLRC CRC match (c3/c4 directly, or c0 backed by inner OTA CRC14).
	 * Note: Viterbi traceback starts from end_state=0 which trivially forces zero tail bits, so
	 * tail_ok alone with 6-bit ota4_ok would produce ~18.5% blind false positives. */
	int hw_ok = (rx_crc16 == c3 || rx_crc16 == c4 || (rx_crc16 == c0 && (ota3_ok || ota4_ok)));

	memcpy(out_bytes, buf, 8);
	*crc_ok = hw_ok ? 1 : 0;
	return hw_ok ? 1 : 0;
}

static float flrc_window_power(const cf *samples, int max_s, int start_s, int end_s)
{
	if (start_s < 0)
		start_s = 0;
	if (end_s > max_s)
		end_s = max_s;
	if (end_s <= start_s)
		return 0.0f;
	double p = 0.0;

	for (int i = start_s; i < end_s; i++)
		p += (double)(crealf(samples[i]) * crealf(samples[i]) + cimagf(samples[i]) * cimagf(samples[i]));
	return (float)(p / (double)(end_s - start_s));
}

/* Estimate per-packet CFO and SNR from the alternating preamble and coded payload around `pos`,
 * then apply a local CFO-corrected soft-bit slice to `decode_at_sync`. */
static int flrc_decode_window(struct elrs_flrc_rx *rx, const float *raw_bits, int n_bits, int pos, uint32_t sw,
			      uint8_t out_bytes[8], int *crc_ok, float *out_cfo_hz, float *out_snr_db)
{
	float adj[FLRC_SYNC_BITS + FLRC_CODED_BITS];
	double cfo_sum = 0.0;
	int cfo_cnt = 0;
	int pre_lo = pos - 24;

	if (pre_lo < 0)
		pre_lo = 0;
	/* Alternating preamble bits have balanced +1/-1 deviations -> mean equals pure CFO bias. */
	for (int b = pre_lo; b < pos; b++) {
		cfo_sum += (double)raw_bits[b];
		cfo_cnt++;
	}
	float cfo_rad_bit = cfo_cnt >= 8 ? (float)(cfo_sum / (double)cfo_cnt) : 0.0f;
	if (fabsf(cfo_rad_bit) > 0.8f)
		cfo_rad_bit = 0.0f;

	int total_bits = FLRC_SYNC_BITS + FLRC_CODED_BITS;
	if (pos < 0 || pos + total_bits > n_bits)
		return 0;

	double sig_m = 0.0, sig_m2 = 0.0;
	for (int i = 0; i < total_bits; i++) {
		float v = raw_bits[pos + i] - cfo_rad_bit;
		double a = fabs((double)v);

		adj[i] = v;
		sig_m += a;
		sig_m2 += a * a;
	}
	sig_m /= (double)total_bits;
	double var = sig_m2 / (double)total_bits - sig_m * sig_m;
	if (out_cfo_hz)
		*out_cfo_hz = (float)((double)cfo_rad_bit / (2.0 * 3.14159265358979323846) * ELRS_FLRC_BR_HZ);
	if (out_snr_db)
		*out_snr_db = (float)(10.0 * log10((sig_m * sig_m) / (var > 1e-6 ? var : 1e-6)));
	return decode_at_sync(rx, adj, total_bits, 0, sw, out_bytes, crc_ok);
}

int elrs_flrc_demod(struct elrs_flrc_rx *rx, const cf *samples, int n_samples, const uint32_t *known_syncs,
		    int n_known_syncs, struct elrs_flrc_pkt *out, int max_out)
{
	float disc[FLRC_MAX_BITS * FLRC_SPS];
	float pwr[FLRC_MAX_BITS * FLRC_SPS];
	float bits[FLRC_MAX_BITS];
	uint32_t hard_win[FLRC_MAX_BITS];
	int total = 0;

	if (!rx || !samples || n_samples < (FLRC_PREAMBLE_BITS + FLRC_SYNC_BITS) * FLRC_SPS || max_out <= 0)
		return 0;
	int max_s = n_samples;
	if (max_s > FLRC_MAX_BITS * FLRC_SPS)
		max_s = FLRC_MAX_BITS * FLRC_SPS;

	/* Fast FM phase discriminator + sample power: arg(s[n] * conj(s[n-1])). */
	disc[0] = 0.0f;
	pwr[0] = crealf(samples[0]) * crealf(samples[0]) + cimagf(samples[0]) * cimagf(samples[0]);
	float peak_p = pwr[0];
	int i = 1;
#if defined(__ARM_NEON)
	const float *iqf = (const float *)(const void *)samples;
	float32x4_t v_peak = vdupq_n_f32(peak_p);

	if (max_s >= 9) {
		float32x4x2_t prev = vld2q_f32(iqf);

		for (; i + 8 <= max_s; i += 4) {
			float32x4x2_t nxt = vld2q_f32(iqf + 2 * (i + 3));
			float32x4_t cur_r = vextq_f32(prev.val[0], nxt.val[0], 1);
			float32x4_t cur_i = vextq_f32(prev.val[1], nxt.val[1], 1);
			float32x4_t re = vfmaq_f32(vmulq_f32(cur_r, prev.val[0]), cur_i, prev.val[1]);
			float32x4_t im = vfmsq_f32(vmulq_f32(cur_i, prev.val[0]), cur_r, prev.val[1]);
			float32x4_t pv = vfmaq_f32(vmulq_f32(cur_r, cur_r), cur_i, cur_i);

			vst1q_f32(disc + i, neon_atan2f(im, re));
			vst1q_f32(pwr + i, pv);
			v_peak = vmaxq_f32(v_peak, pv);
			prev = nxt;
		}
	}
	for (; i + 4 <= max_s; i += 4) {
		float32x4x2_t prev = vld2q_f32(iqf + 2 * (i - 1));
		float32x4x2_t cur = vld2q_f32(iqf + 2 * i);
		float32x4_t re = vfmaq_f32(vmulq_f32(cur.val[0], prev.val[0]), cur.val[1], prev.val[1]);
		float32x4_t im = vfmsq_f32(vmulq_f32(cur.val[1], prev.val[0]), cur.val[0], prev.val[1]);
		float32x4_t pv = vfmaq_f32(vmulq_f32(cur.val[0], cur.val[0]), cur.val[1], cur.val[1]);

		vst1q_f32(disc + i, neon_atan2f(im, re));
		vst1q_f32(pwr + i, pv);
		v_peak = vmaxq_f32(v_peak, pv);
	}
	peak_p = vmaxvq_f32(v_peak);
#endif
	for (; i < max_s; i++) {
		float ar = crealf(samples[i]), ai = cimagf(samples[i]);
		float pr = crealf(samples[i - 1]), pi_v = cimagf(samples[i - 1]);
		float re = ar * pr + ai * pi_v;
		float im = ai * pr - ar * pi_v;
		float pv = ar * ar + ai * ai;

		disc[i] = fast_atan2f(im, re);
		pwr[i] = pv;
		if (pv > peak_p)
			peak_p = pv;
	}

	/* Find best symbol timing phase (0..FLRC_SPS-1) maximizing power-gated alternating preamble energy. */
	float p_thr = 0.15f * peak_p;
	int best_phase = 0;
	double best_score = -1.0;

	for (int ph = 0; ph < FLRC_SPS; ph++) {
		int nb = (max_s - ph) / FLRC_SPS;
		double score = 0.0;

		for (int b = 0; b + 1 < nb; b++) {
			int at = ph + b * FLRC_SPS;

			if (pwr[at + 1] < p_thr && pwr[at + 2] < p_thr)
				continue;
			float v0 = disc[at] + disc[at + 1] + disc[at + 2] + disc[at + 3];
			float v1 = (b + 1 < nb && at + 7 < max_s)
				       ? (disc[at + 4] + disc[at + 5] + disc[at + 6] + disc[at + 7])
				       : 0.0f;
			if (v0 * v1 < 0.0f)
				score += (double)fabsf(v0 - v1);
		}
		if (score > best_score) {
			best_score = score;
			best_phase = ph;
		}
	}

	/* Compute bit-integrated soft metrics and pre-pack 32-bit sliding hard-bit windows. */
	int n_bits = (max_s - best_phase) / FLRC_SPS;
	if (n_bits > FLRC_MAX_BITS)
		n_bits = FLRC_MAX_BITS;
	for (int b = 0; b < n_bits; b++) {
		int at = best_phase + b * FLRC_SPS;

		bits[b] = disc[at] + disc[at + 1] + disc[at + 2] + disc[at + 3];
	}
	{
		uint32_t win = 0;

		for (int b = 0; b < 32 && b < n_bits; b++)
			win = (win << 1) | (bits[b] > 0.0f ? 1u : 0u);
		if (n_bits >= 32) {
			hard_win[0] = win;
			for (int pos = 1; pos + 32 <= n_bits; pos++) {
				win = (win << 1) | (bits[pos + 31] > 0.0f ? 1u : 0u);
				hard_win[pos] = win;
			}
		}
	}

	/* 1. Fast path: O(1) popcount scan for all known tracked FLRC 32-bit sync words
	 *    (supports merged TX+RX telemetry or DVDA multi-packet bursts in one buffer). */
	if (known_syncs && n_known_syncs > 0) {
		int search_from = 0;

		while (total < max_out && search_from + FLRC_SYNC_BITS + FLRC_CODED_BITS <= n_bits) {
			int earliest_pos = -1;
			int earliest_m = 0;
			uint32_t earliest_sw = 0;

			for (int pos = search_from; pos + FLRC_SYNC_BITS + FLRC_CODED_BITS <= n_bits; pos++) {
				uint32_t w = hard_win[pos];
				int best_m = 0;
				uint32_t best_sw = 0;

				for (int s = 0; s < n_known_syncs; s++) {
					uint32_t sw = known_syncs[s];
					int matches = 32 - __builtin_popcount(w ^ sw);

					if (matches > best_m) {
						best_m = matches;
						best_sw = sw;
					}
				}
				if (best_m >= 28) {
					/* Refine within +2 bits in case an adjacent offset matches even better. */
					int peak_pos = pos, peak_m = best_m;
					uint32_t peak_sw = best_sw;

					for (int p2 = pos + 1; p2 <= pos + 2 && p2 + FLRC_SYNC_BITS + FLRC_CODED_BITS <= n_bits; p2++) {
						uint32_t w2 = hard_win[p2];

						for (int s = 0; s < n_known_syncs; s++) {
							uint32_t sw = known_syncs[s];
							int matches = 32 - __builtin_popcount(w2 ^ sw);

							if (matches > peak_m) {
								peak_m = matches;
								peak_pos = p2;
								peak_sw = sw;
							}
						}
					}
					earliest_pos = peak_pos;
					earliest_m = peak_m;
					earliest_sw = peak_sw;
					break;
				}
			}
			if (earliest_pos < 0)
				break;

			uint8_t dec_bytes[8];
			int crc_ok = 0;
			float cfo_hz = 0.0f, snr_db = 0.0f;
			int dec_ok = flrc_decode_window(rx, bits, n_bits, earliest_pos, earliest_sw,
							dec_bytes, &crc_ok, &cfo_hz, &snr_db);

			if (dec_ok || earliest_m >= 30) {
				struct elrs_flrc_pkt *pkt = &out[total++];
				int s0 = best_phase + (earliest_pos > FLRC_PREAMBLE_BITS ? earliest_pos - FLRC_PREAMBLE_BITS : 0) * FLRC_SPS;
				int s1 = best_phase + (earliest_pos + FLRC_SYNC_BITS + FLRC_CODED_BITS) * FLRC_SPS;

				memset(pkt, 0, sizeof(*pkt));
				pkt->sync_word = earliest_sw;
				pkt->sample_offset = (int64_t)s0;
				pkt->end_offset = (int64_t)s1;
				pkt->power = flrc_window_power(samples, max_s, s0, s1);
				pkt->decoded = dec_ok;
				pkt->crc_ok = crc_ok;
				pkt->cfo_hz = cfo_hz;
				pkt->snr_db = snr_db;
				if (dec_ok)
					memcpy(pkt->bytes, dec_bytes, 8);
				search_from = earliest_pos + FLRC_SYNC_BITS + FLRC_CODED_BITS;
			} else {
				search_from = earliest_pos + 1;
			}
		}
		if (total > 0)
			return total;
	}

	/* 2. Blind discovery path: scan sequentially for alternating preambles (run >= 20 bits)
	 *    so back-to-back TX + RX telemetry or DVDA repeats in one burst are all decoded. */
	int search_from = 0;

	while (total < max_out && search_from + FLRC_SYNC_BITS + FLRC_CODED_BITS <= n_bits) {
		int run = 0, best_run = 0, run_end = -1;

		for (int b = search_from + 1; b < n_bits - FLRC_SYNC_BITS; b++) {
			if ((bits[b] > 0.0f) != (bits[b - 1] > 0.0f)) {
				run++;
				if (run > best_run) {
					best_run = run;
					run_end = b + 1;
				}
			} else {
				if (best_run >= 24)
					break;
				run = 0;
			}
		}
		if (best_run < 20 || run_end < 0)
			break;

		/* Note: the sync word itself may start with 1..6 bits that happen to continue the alternating
		 * pattern, so search backward from run_end up to 10 bits (and +2 forward). */
		int lo = run_end - 10;
		int hi = run_end + 2;

		if (lo < search_from + 16)
			lo = search_from + 16;
		if (hi + FLRC_SYNC_BITS + FLRC_CODED_BITS > n_bits)
			hi = n_bits - FLRC_SYNC_BITS - FLRC_CODED_BITS;

		int decoded_here = 0;
		for (int pos = lo; pos <= hi && total < max_out; pos++) {
			uint32_t sw = hard_win[pos];
			uint8_t bytes[8];
			int crc_ok = 0;
			float cfo_hz = 0.0f, snr_db = 0.0f;

			if (flrc_decode_window(rx, bits, n_bits, pos, sw, bytes, &crc_ok, &cfo_hz, &snr_db)) {
				struct elrs_flrc_pkt *pkt = &out[total++];
				int s0 = best_phase + (pos > FLRC_PREAMBLE_BITS ? pos - FLRC_PREAMBLE_BITS : 0) * FLRC_SPS;
				int s1 = best_phase + (pos + FLRC_SYNC_BITS + FLRC_CODED_BITS) * FLRC_SPS;

				memset(pkt, 0, sizeof(*pkt));
				pkt->sync_word = sw;
				pkt->crc_ok = crc_ok;
				pkt->decoded = 1;
				memcpy(pkt->bytes, bytes, 8);
				pkt->sample_offset = (int64_t)s0;
				pkt->end_offset = (int64_t)s1;
				pkt->snr_db = snr_db;
				pkt->cfo_hz = cfo_hz;
				pkt->power = flrc_window_power(samples, max_s, s0, s1);
				search_from = pos + FLRC_SYNC_BITS + FLRC_CODED_BITS;
				decoded_here = 1;
				break;
			}
		}
		if (decoded_here)
			continue;

		/* Fallback: if FEC/interleaver did not decode (e.g. empirical interleaver not loaded),
		 * still report FLRC detection + candidate 32-bit sync word if preamble was strong. */
		if (best_run >= 36 && run_end + FLRC_SYNC_BITS <= n_bits && total < max_out) {
			struct elrs_flrc_pkt *pkt = &out[total++];
			int s0 = best_phase + (run_end > FLRC_PREAMBLE_BITS ? run_end - FLRC_PREAMBLE_BITS : 0) * FLRC_SPS;
			int s1 = best_phase + (run_end + FLRC_SYNC_BITS + FLRC_CODED_BITS) * FLRC_SPS;

			memset(pkt, 0, sizeof(*pkt));
			pkt->sync_word = hard_win[run_end];
			pkt->decoded = 0;
			pkt->crc_ok = 0;
			pkt->sample_offset = (int64_t)s0;
			pkt->end_offset = (int64_t)s1;
			pkt->power = flrc_window_power(samples, max_s, s0, s1);
			pkt->snr_db = 0.0f;
			pkt->cfo_hz = 0.0f;
			search_from = run_end + FLRC_SYNC_BITS;
			continue;
		}
		search_from = run_end + 4;
	}
	if (total > 0)
		return total;

	/* 3. LR1121 2.4 GHz GFSK 300 kbps fallback (DK500 / K1000 / DK250) on the already-computed
	 *    2.6 Msps discriminator `disc[]` (sps = 2600/300 = 8.6667, 144 bits = 480 us):
	 *    16-bit 0x5555 preamble + 16-bit [UID[5], UID[4]] sync + 14B PN9 + Hamming(7,4) -> 8B OTA4. */
	{
		const double sps = ELRS_FLRC_FS_HZ / 300000.0;
		const int frame_samps = (int)ceil(144.0 * sps);
		const float g_pthr = 0.10f * peak_p;

		if (max_s < frame_samps + 16)
			return 0;

		/* O(N) 5-sample centered moving average of disc[]. */
		float sm[FLRC_MAX_BITS * FLRC_SPS];
		float rsum = 0.0f;

		for (int k = 0; k < max_s; k++) {
			rsum += disc[k];
			if (k >= 5)
				rsum -= disc[k - 5];
			int dst = k - 2;

			if (dst >= 0)
				sm[dst] = rsum * 0.2f;
		}
		if (max_s >= 3) {
			sm[max_s - 2] = sm[max_s - 3];
			sm[max_s - 1] = sm[max_s - 3];
		}

		int pos = 8;

		while (total < max_out && pos + frame_samps < max_s) {
			/* Coarse step by 2 samples looking for 12-bit alternating 0x5555 preamble. */
			if (pwr[pos + 40] < g_pthr) {
				pos += 8;
				continue;
			}
			float s0 = 0.0f, s1 = 0.0f;

			for (int k = 2; k < 14; k++) {
				int idx = pos + (int)llround(((double)k + 0.5) * sps);

				if (k & 1)
					s1 += sm[idx];
				else
					s0 += sm[idx];
			}
			float cfo = (s0 + s1) / 12.0f;
			float swing = (s1 - s0) / 12.0f;

			if (swing < 0.13f || fabsf(cfo) > 0.18f) {
				pos += 2;
				continue;
			}
			/* Refine exact preamble alignment within [pos-2..pos+6]. */
			int best_pos = pos;
			float best_swing = swing, best_cfo = cfo;

			for (int cand = pos - 2; cand <= pos + 6 && cand + frame_samps < max_s; cand++) {
				if (cand < 4)
					continue;
				float cs0 = 0.0f, cs1 = 0.0f;

				for (int k = 2; k < 14; k++) {
					int idx = cand + (int)llround(((double)k + 0.5) * sps);

					if (k & 1)
						cs1 += sm[idx];
					else
						cs0 += sm[idx];
				}
				float ccfo = (cs0 + cs1) / 12.0f;
				float csw = (cs1 - cs0) / 12.0f;

				if (csw > best_swing) {
					best_swing = csw;
					best_pos = cand;
					best_cfo = ccfo;
				}
			}

			/* Try bit offsets -4..+6 around best_pos; require sync_word <-> CRC-14 self-consistency. */
			int matched_v = 0;	/* 1 = ELRS 3.x exact 14-bit match, 2 = ELRS 4.x top-6 match */
			int best_errs = 99;
			int best_boff = 0;
			uint8_t best_u4 = 0, best_u5 = 0;
			uint8_t best_ota[8];

			for (int boff = -4; boff <= 6; boff++) {
				double base = (double)best_pos + (double)boff * sps;

				if (base < 0.0 || base + 144.0 * sps >= (double)max_s)
					continue;
				uint8_t raw[16];

				for (int bi = 0; bi < 16; bi++) {
					uint8_t v = 0;

					for (int bit = 0; bit < 8; bit++) {
						int idx = (int)llround(base + ((double)(16 + bi * 8 + bit) + 0.5) * sps);

						v = (uint8_t)((v << 1) | (sm[idx] > best_cfo ? 1u : 0u));
					}
					raw[bi] = v;
				}
				uint8_t u5 = raw[0], u4 = raw[1];
				uint8_t dewh[14], ota[8];

				for (int k = 0; k < 14; k++)
					dewh[k] = (uint8_t)(raw[2 + k] ^ lr1121_pn9[k]);
				int errs = lr1121_fec_decode(dewh, ota);

				if (errs > 4)
					continue;
				uint16_t init14 = gfsk_crc14_recover(ota);
				uint16_t exp3 = (uint16_t)((((uint16_t)u4 << 8) | u5) ^ 3u) & 0x3FFFu;
				uint8_t exp4_hi = (uint8_t)((u4 ^ 4u) & 0x3Fu);

				if (init14 == exp3) {
					if (matched_v != 1 || errs < best_errs) {
						matched_v = 1;
						best_errs = errs;
						best_boff = boff;
						best_u4 = u4;
						best_u5 = u5;
						memcpy(best_ota, ota, 8);
						if (errs == 0)
							break;
					}
				} else if (matched_v != 1 && errs <= 1 && (uint8_t)(init14 >> 8) == exp4_hi) {
					if (matched_v == 0 || errs < best_errs) {
						matched_v = 2;
						best_errs = errs;
						best_boff = boff;
						best_u4 = u4;
						best_u5 = u5;
						memcpy(best_ota, ota, 8);
					}
				}
			}

			if (matched_v > 0) {
				struct elrs_flrc_pkt *pkt = &out[total++];
				int s0_i = (int)llround((double)best_pos + (double)best_boff * sps);
				int s1_i = s0_i + frame_samps;

				if (s0_i < 0)
					s0_i = 0;
				if (s1_i > max_s)
					s1_i = max_s;
				/* Estimate FSK bit SNR from |sm - cfo| consistency across payload bits. */
				double m1 = 0.0, m2 = 0.0;

				for (int b = 16; b < 144; b++) {
					int idx = (int)llround((double)s0_i + ((double)b + 0.5) * sps);
					if (idx < max_s) {
						double a = fabs((double)(sm[idx] - best_cfo));
						m1 += a;
						m2 += a * a;
					}
				}
				m1 /= 128.0;
				double var = m2 / 128.0 - m1 * m1;

				memset(pkt, 0, sizeof(*pkt));
				pkt->is_gfsk = 1;
				pkt->sync_word = ((uint32_t)best_u4 << 8) | (uint32_t)best_u5;
				pkt->crc_ok = matched_v;
				pkt->decoded = 1;
				memcpy(pkt->bytes, best_ota, 8);
				pkt->sample_offset = (int64_t)s0_i;
				pkt->end_offset = (int64_t)s1_i;
				pkt->cfo_hz = (float)((double)best_cfo / (2.0 * 3.14159265358979323846) * ELRS_FLRC_FS_HZ);
				pkt->snr_db = (float)(10.0 * log10((m1 * m1) / (var > 1e-6 ? var : 1e-6)));
				pkt->power = flrc_window_power(samples, max_s, s0_i, s1_i);
				pos = s1_i;
			} else {
				pos += (int)llround(8.0 * sps);
			}
		}
	}
	return total;
}
