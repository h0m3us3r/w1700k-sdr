// SPDX-License-Identifier: MIT
/* ExpressLRS 2.4 GHz LoRa demodulator (elrs.h).
 *
 * Operates on 2x oversampled baseband samples at 1.625 Msps (BW = 812.5 kHz) for SF5..SF8:
 *   - L500: SF5, CR_LI_4_6, 8 bytes (OTA4), 12-sym preamble
 *   - L333: SF5, CR_LI_4_8, 13 bytes (OTA8), 12-sym preamble
 *   - L250: SF6, CR_LI_4_8, 8 bytes (OTA4), 14-sym preamble
 *   - L150: SF7, CR_LI_4_8, 8 bytes (OTA4), 12-sym preamble
 *   - L100: SF7, CR_LI_4_8, 13 bytes (OTA8), 12-sym preamble
 *   - L50:  SF8, CR_LI_4_8, 8 bytes (OTA4), 12-sym preamble
 *
 * Signal chain:
 *   1. Preamble detection: slides chip-rate dechirp FFTs looking for >= 5 consecutive constant-bin
 *      upchirps, then locates the 2.25-symbol downchirp SFD after the 2 sync-word symbols.
 *   2. Joint CFO + STO recovery from upchirp peak (STO + CFO) and downchirp peak (-STO + CFO),
 *      with parabolic peak interpolation for fractional CFO and OSR=2 phase selection for STO.
 *   3. Dechirp + FFT symbol extraction + Gray encoding.
 *   4. Deinterleaving + Hamming(4,6) / Hamming(4,8) FEC + optional whitening:
 *      Uses standard LoRa diagonal deinterleaver by default, or empirical SX1280 CR_LI
 *      bit-permutation + whitening tables loaded at runtime via --li-table without recompiling.
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "elrs.h"

#define SF_MIN 5
#define SF_MAX 8
#define N_MAX (1 << SF_MAX)		/* 256 chips for SF8 */
#define MAX_PAYLOAD_SYMS 64

struct elrs_lora_rx {
	struct elrs_li_table li;
	uint8_t bitrev[SF_MAX - SF_MIN + 1][N_MAX];
	float tw_re[SF_MAX - SF_MIN + 1][N_MAX];
	float tw_im[SF_MAX - SF_MIN + 1][N_MAX];
	float up_re[SF_MAX - SF_MIN + 1][N_MAX];
	float up_im[SF_MAX - SF_MIN + 1][N_MAX];
	float dn_re[SF_MAX - SF_MIN + 1][N_MAX];
	float dn_im[SF_MAX - SF_MIN + 1][N_MAX];
	int last_sf;
};

/* ---- --li-table file loader ------------------------------------------------------------------- */

static int find_lora_rate(int sf, int cr, int ota_bytes)
{
	for (int r = 0; r < ELRS_RATE_COUNT; r++) {
		if (elrs_rates[r].modem == ELRS_MODEM_LORA &&
		    elrs_rates[r].sf == sf &&
		    elrs_rates[r].cr == cr &&
		    elrs_rates[r].ota_bytes == ota_bytes)
			return r;
	}
	return -1;
}

int elrs_li_table_load(struct elrs_li_table *t, const char *path, char *err, size_t err_sz)
{
	FILE *f = fopen(path, "r");
	char line[2048];
	int section = -1;		/* -1 none, 0..ELRS_RATE_COUNT-1 lora, 100 flrc */
	int lineno = 0;

	memset(t, 0, sizeof(*t));
	if (!f) {
		if (err && err_sz)
			snprintf(err, err_sz, "cannot open %s", path);
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		char *p = line;

		lineno++;
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p || *p == '#')
			continue;
		/* Strip inline comments and trailing whitespace. */
		char *hash = strchr(p, '#');
		if (hash)
			*hash = '\0';
		size_t len = strlen(p);
		while (len > 0 && isspace((unsigned char)p[len - 1]))
			p[--len] = '\0';
		if (!len)
			continue;

		if (p[0] == '[') {
			int sf = 0, cr = 0, ota = 0;

			if (!strcmp(p, "[flrc]")) {
				section = 100;
			} else if (sscanf(p, "[lora %d %d %d]", &sf, &cr, &ota) == 3) {
				int r = find_lora_rate(sf, cr, ota);

				if (r < 0) {
					if (err && err_sz)
						snprintf(err, err_sz, "%s:%d: unknown lora rate SF%d CR4/%d %dB",
							 path, lineno, sf, cr, ota);
					fclose(f);
					return -1;
				}
				section = r;
				t->lora[r].active = 1;
			} else {
				if (err && err_sz)
					snprintf(err, err_sz, "%s:%d: bad section header '%s'", path, lineno, p);
				fclose(f);
				return -1;
			}
			continue;
		}

		char *eq = strchr(p, '=');
		if (!eq || section < 0) {
			if (err && err_sz)
				snprintf(err, err_sz, "%s:%d: expected key = value inside section", path, lineno);
			fclose(f);
			return -1;
		}
		*eq++ = '\0';
		char *key = p;
		size_t klen = strlen(key);
		while (klen > 0 && isspace((unsigned char)key[klen - 1]))
			key[--klen] = '\0';
		while (*eq && isspace((unsigned char)*eq))
			eq++;

		if (section == 100) {
			if (!strcmp(key, "poly")) {
				unsigned int g0 = 0, g1 = 0;

				if (sscanf(eq, "%o %o", &g0, &g1) != 2 || g0 > 0177u || g1 > 0177u) {
					if (err && err_sz)
						snprintf(err, err_sz, "%s:%d: poly expects two octal K=7 generators",
							 path, lineno);
					fclose(f);
					return -1;
				}
				t->flrc_has_poly = 1;
				t->flrc_g0 = (uint8_t)g0;
				t->flrc_g1 = (uint8_t)g1;
			} else if (!strcmp(key, "perm")) {
				int count = 0;
				char *tok = eq;

				while (*tok) {
					char *end;
					long v = strtol(tok, &end, 0);

					if (end == tok || v < 0 || v >= ELRS_LI_BITS_MAX || count >= ELRS_LI_BITS_MAX) {
						if (err && err_sz)
							snprintf(err, err_sz, "%s:%d: bad flrc perm entry", path, lineno);
						fclose(f);
						return -1;
					}
					t->flrc_perm[count++] = (uint16_t)v;
					tok = end;
					while (*tok && (isspace((unsigned char)*tok) || *tok == ','))
						tok++;
				}
				t->flrc_perm_len = count;
				t->flrc_has_perm = count > 0;
			} else {
				if (err && err_sz)
					snprintf(err, err_sz, "%s:%d: unknown flrc key '%s'", path, lineno, key);
				fclose(f);
				return -1;
			}
		} else {
			struct elrs_lora_li_entry *e = &t->lora[section];

			if (!strcmp(key, "symbols")) {
				char *end;
				long v = strtol(eq, &end, 10);

				if (end == eq || *end != '\0' || v < 1 || v > MAX_PAYLOAD_SYMS) {
					if (err && err_sz)
						snprintf(err, err_sz, "%s:%d: symbols must be 1..%d",
							 path, lineno, MAX_PAYLOAD_SYMS);
					fclose(f);
					return -1;
				}
				e->n_sym = (int)v;
			} else if (!strcmp(key, "perm")) {
				int count = 0;
				char *tok = eq;

				while (*tok) {
					char *end;
					long v = strtol(tok, &end, 0);

					if (end == tok || v < 0 || v >= ELRS_LI_BITS_MAX || count >= ELRS_LI_BITS_MAX) {
						if (err && err_sz)
							snprintf(err, err_sz, "%s:%d: bad lora perm entry", path, lineno);
						fclose(f);
						return -1;
					}
					e->perm[count++] = (uint16_t)v;
					tok = end;
					while (*tok && (isspace((unsigned char)*tok) || *tok == ','))
						tok++;
				}
				e->perm_len = count;
			} else if (!strcmp(key, "whiten")) {
				int count = 0;
				char *tok = eq;

				while (*tok) {
					char *end;
					long v = strtol(tok, &end, 16);

					if (end == tok || v < 0 || v > 255 || count >= 16) {
						if (err && err_sz)
							snprintf(err, err_sz, "%s:%d: bad whiten hex byte", path, lineno);
						fclose(f);
						return -1;
					}
					e->whiten[count++] = (uint8_t)v;
					tok = end;
					while (*tok && (isspace((unsigned char)*tok) || *tok == ','))
						tok++;
				}
				e->has_whiten = count > 0;
			} else {
				if (err && err_sz)
					snprintf(err, err_sz, "%s:%d: unknown lora key '%s'", path, lineno, key);
				fclose(f);
				return -1;
			}
		}
	}
	fclose(f);
	return 0;
}

/* ---- chirp tables, split-rail NEON FFT, and lifecycle ----------------------------------------- */

static void lora_fft(const struct elrs_lora_rx *rx, int idx, int n, float *restrict re, float *restrict im)
{
	const float *tw_re = rx->tw_re[idx];
	const float *tw_im = rx->tw_im[idx];

#if defined(__ARM_NEON)
	for (int i = 0; i < n; i += 16) {
		float32x4x4_t xr = vld4q_f32(re + i);
		float32x4x4_t xi = vld4q_f32(im + i);
		float32x4_t t0r = vaddq_f32(xr.val[0], xr.val[1]), t0i = vaddq_f32(xi.val[0], xi.val[1]);
		float32x4_t t1r = vsubq_f32(xr.val[0], xr.val[1]), t1i = vsubq_f32(xi.val[0], xi.val[1]);
		float32x4_t t2r = vaddq_f32(xr.val[2], xr.val[3]), t2i = vaddq_f32(xi.val[2], xi.val[3]);
		float32x4_t t3r = vsubq_f32(xr.val[2], xr.val[3]), t3i = vsubq_f32(xi.val[2], xi.val[3]);
		float32x4x4_t or_ = { .val = { vaddq_f32(t0r, t2r), vaddq_f32(t1r, t3i),
					       vsubq_f32(t0r, t2r), vsubq_f32(t1r, t3i) } };
		float32x4x4_t oi = { .val = { vaddq_f32(t0i, t2i), vsubq_f32(t1i, t3r),
					      vsubq_f32(t0i, t2i), vaddq_f32(t1i, t3r) } };

		vst4q_f32(re + i, or_);
		vst4q_f32(im + i, oi);
	}
	{
		const float32x4_t wr = vld1q_f32(tw_re + 4);
		const float32x4_t wi = vld1q_f32(tw_im + 4);

		for (int i = 0; i < n; i += 8) {
			float32x4_t ur = vld1q_f32(re + i), ui = vld1q_f32(im + i);
			float32x4_t vr = vld1q_f32(re + i + 4), vi = vld1q_f32(im + i + 4);
			float32x4_t tr = vfmsq_f32(vmulq_f32(vr, wr), vi, wi);
			float32x4_t ti = vfmaq_f32(vmulq_f32(vr, wi), vi, wr);

			vst1q_f32(re + i, vaddq_f32(ur, tr));
			vst1q_f32(im + i, vaddq_f32(ui, ti));
			vst1q_f32(re + i + 4, vsubq_f32(ur, tr));
			vst1q_f32(im + i + 4, vsubq_f32(ui, ti));
		}
	}
	for (int len = 16; len <= n; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = tw_re + half;
		const float *restrict wi_tab = tw_im + half;

		for (int i = 0; i < n; i += len) {
			float *restrict r0 = re + i, *restrict i0 = im + i;
			float *restrict r1 = r0 + half, *restrict i1 = i0 + half;

			for (int j = 0; j < half; j += 4) {
				float32x4_t wr = vld1q_f32(wr_tab + j), wi = vld1q_f32(wi_tab + j);
				float32x4_t ur = vld1q_f32(r0 + j), ui = vld1q_f32(i0 + j);
				float32x4_t vr = vld1q_f32(r1 + j), vi = vld1q_f32(i1 + j);
				float32x4_t tr = vfmsq_f32(vmulq_f32(vr, wr), vi, wi);
				float32x4_t ti = vfmaq_f32(vmulq_f32(vr, wi), vi, wr);

				vst1q_f32(r0 + j, vaddq_f32(ur, tr));
				vst1q_f32(i0 + j, vaddq_f32(ui, ti));
				vst1q_f32(r1 + j, vsubq_f32(ur, tr));
				vst1q_f32(i1 + j, vsubq_f32(ui, ti));
			}
		}
	}
#else
	for (int i = 0; i < n; i += 4) {
		float x0r = re[i], x0i = im[i];
		float x1r = re[i + 1], x1i = im[i + 1];
		float x2r = re[i + 2], x2i = im[i + 2];
		float x3r = re[i + 3], x3i = im[i + 3];
		float t0r = x0r + x1r, t0i = x0i + x1i;
		float t1r = x0r - x1r, t1i = x0i - x1i;
		float t2r = x2r + x3r, t2i = x2i + x3i;
		float t3r = x2r - x3r, t3i = x2i - x3i;

		re[i] = t0r + t2r;
		im[i] = t0i + t2i;
		re[i + 2] = t0r - t2r;
		im[i + 2] = t0i - t2i;
		re[i + 1] = t1r + t3i;
		im[i + 1] = t1i - t3r;
		re[i + 3] = t1r - t3i;
		im[i + 3] = t1i + t3r;
	}
	for (int len = 8; len <= n; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = tw_re + half;
		const float *restrict wi_tab = tw_im + half;

		for (int i = 0; i < n; i += len) {
			float *restrict r0 = re + i, *restrict i0 = im + i;
			float *restrict r1 = r0 + half, *restrict i1 = i0 + half;

			for (int j = 0; j < half; j++) {
				float wr = wr_tab[j], wi = wi_tab[j];
				float vr = r1[j], vi = i1[j];
				float tr = vr * wr - vi * wi;
				float ti = vr * wi + vi * wr;
				float ur = r0[j], ui = i0[j];

				r0[j] = ur + tr;
				i0[j] = ui + ti;
				r1[j] = ur - tr;
				i1[j] = ui - ti;
			}
		}
	}
#endif
}

struct elrs_lora_rx *elrs_lora_new(const struct elrs_li_table *li)
{
	struct elrs_lora_rx *rx = calloc(1, sizeof(*rx));
	const double pi = 3.14159265358979323846;

	if (!rx)
		return NULL;
	if (li)
		rx->li = *li;
	for (int sf = SF_MIN; sf <= SF_MAX; sf++) {
		int idx = sf - SF_MIN;
		int n = 1 << sf;

		for (int i = 0; i < n; i++) {
			int r = 0;

			for (int b = 0; b < sf; b++)
				r = (r << 1) | ((i >> b) & 1);
			rx->bitrev[idx][i] = (uint8_t)r;
		}
		for (int len = 8; len <= n; len <<= 1) {
			int half = len >> 1;

			for (int j = 0; j < half; j++) {
				double a = -2.0 * pi * (double)j / (double)len;

				rx->tw_re[idx][half + j] = (float)cos(a);
				rx->tw_im[idx][half + j] = (float)sin(a);
			}
		}
		for (int k = 0; k < n; k++) {
			double t = (double)k;
			double phase = 2.0 * pi * (t * t / (2.0 * (double)n) - 0.5 * t);
			float c = (float)cos(phase), s = (float)sin(phase);

			rx->up_re[idx][k] = c;
			rx->up_im[idx][k] = s;
			rx->dn_re[idx][k] = c;
			rx->dn_im[idx][k] = -s;
		}
	}
	return rx;
}

void elrs_lora_free(struct elrs_lora_rx *rx)
{
	free(rx);
}

/* ---- Hamming(4, 6) and Hamming(4, 8) decoders ------------------------------------------------- */

/* Extended Hamming(8,4) SECDED: codeword = [d0 d1 d2 d3 p0 p1 p2 p3]
 *   p0 = d0 ^ d1 ^ d2
 *   p1 = d1 ^ d2 ^ d3
 *   p2 = d0 ^ d1 ^ d3
 *   p3 = d0 ^ d2 ^ d3
 * Single-bit data syndromes have weight 3 (0x0D, 0x07, 0x0B, 0x0E); single-bit parity syndromes
 * have weight 1 (0x01, 0x02, 0x04, 0x08); even-weight non-zero syndromes (weight 2 or 4) detect
 * uncorrectable 2-bit errors. */
static uint8_t hamming_decode_4_8(uint8_t cw, int *corr, int *uncorr)
{
	uint8_t d0 = cw & 1u, d1 = (cw >> 1) & 1u, d2 = (cw >> 2) & 1u, d3 = (cw >> 3) & 1u;
	uint8_t p0 = (cw >> 4) & 1u, p1 = (cw >> 5) & 1u, p2 = (cw >> 6) & 1u, p3 = (cw >> 7) & 1u;
	uint8_t s0 = d0 ^ d1 ^ d2 ^ p0;
	uint8_t s1 = d1 ^ d2 ^ d3 ^ p1;
	uint8_t s2 = d0 ^ d1 ^ d3 ^ p2;
	uint8_t s3 = d0 ^ d2 ^ d3 ^ p3;
	uint8_t syn = (uint8_t)(s0 | (s1 << 1) | (s2 << 2) | (s3 << 3));

	if (syn == 0x0Du) {
		d0 ^= 1u;
		if (corr) (*corr)++;
	} else if (syn == 0x07u) {
		d1 ^= 1u;
		if (corr) (*corr)++;
	} else if (syn == 0x0Bu) {
		d2 ^= 1u;
		if (corr) (*corr)++;
	} else if (syn == 0x0Eu) {
		d3 ^= 1u;
		if (corr) (*corr)++;
	} else if (syn == 0x01u || syn == 0x02u || syn == 0x04u || syn == 0x08u) {
		if (corr) (*corr)++;
	} else if (syn != 0u) {
		if (uncorr) (*uncorr)++;
	}
	return (uint8_t)(d0 | (d1 << 1) | (d2 << 2) | (d3 << 3));
}

/* Hamming(6,4): codeword = [d0 d1 d2 d3 p0 p1]
 *   p0 = d0 ^ d1 ^ d2
 *   p1 = d1 ^ d2 ^ d3
 * Non-zero syndrome (s0 | s1) detects any 1-bit error in the codeword (32 parity checks per 8B packet). */
static uint8_t hamming_decode_4_6(uint8_t cw, int *uncorr)
{
	uint8_t d0 = cw & 1u, d1 = (cw >> 1) & 1u, d2 = (cw >> 2) & 1u, d3 = (cw >> 3) & 1u;
	uint8_t p0 = (cw >> 4) & 1u, p1 = (cw >> 5) & 1u;

	if (((d0 ^ d1 ^ d2 ^ p0) | (d1 ^ d2 ^ d3 ^ p1)) && uncorr)
		(*uncorr)++;
	return (uint8_t)(cw & 0x0Fu);
}

/* Standard LoRa whitening sequence (LFSR, verified against SX1280 CR_LI hardware & gr-lora_sdr). */
static const uint8_t lora_whiten_seq[16] = {
	0xFFu, 0xFEu, 0xFCu, 0xF8u, 0xF0u, 0xE1u, 0xC2u, 0x85u,
	0x0Bu, 0x17u, 0x2Fu, 0x5Eu, 0xBCu, 0x78u, 0xF1u, 0xE3u,
};

/* Number of payload symbols for implicit-header SX1280 CR_LI LoRa packet of `ota_bytes` bytes.
 * On SX1280, SF7/SF8 encode the first 8 payload symbols at reduced rate (SF - 2 bits/sym) and the
 * remainder at SF bits/sym; SF5/SF6 encode all payload symbols at SF bits/sym. */
static int lora_payload_symbols(const struct elrs_lora_rx *rx, int rate_id)
{
	const struct elrs_rate_info *ri = &elrs_rates[rate_id];
	const struct elrs_lora_li_entry *li = &rx->li.lora[rate_id];

	if (li->active && li->n_sym > 0)
		return li->n_sym;
	int total_bits = ri->ota_bytes * 2 * ri->cr;

	if (ri->sf >= 7) {
		int rem = total_bits - 8 * (ri->sf - 2);

		return 8 + (rem > 0 ? (rem + ri->sf - 1) / ri->sf : 0);
	}
	return (total_bits + ri->sf - 1) / ri->sf;
}

/* Deinterleave symbols -> codewords -> Hamming decode -> dewhiten -> payload bytes.
 * Returns number of uncorrectable Hamming(8,4) codewords (0 = clean); stores single-bit corrections in *out_corr. */
static int lora_decode_payload(const struct elrs_lora_rx *rx, int rate_id, const uint16_t *syms, int n_sym,
			       uint8_t *out_bytes, int *out_corr)
{
	const struct elrs_rate_info *ri = &elrs_rates[rate_id];
	const struct elrs_lora_li_entry *li = &rx->li.lora[rate_id];
	int sf = ri->sf, cr = ri->cr, ota = ri->ota_bytes;
	int n = 1 << sf;
	int mask = n - 1;
	int nibbles = ota * 2;
	uint8_t raw_bits[ELRS_LI_BITS_MAX] = { 0 };
	uint8_t code_bits[ELRS_LI_BITS_MAX] = { 0 };
	int total_raw = 0;
	int corr = 0, uncorr = 0;

	if (li->active && li->perm_len >= nibbles * cr) {
		/* Pluggable empirical permutation: raw binary Gray labels at full SF bits/sym. */
		total_raw = n_sym * sf;
		if (total_raw > ELRS_LI_BITS_MAX)
			total_raw = ELRS_LI_BITS_MAX;
		for (int s = 0; s < n_sym; s++) {
			uint16_t g = (uint16_t)(syms[s] ^ (syms[s] >> 1));

			for (int b = 0; b < sf; b++) {
				int idx = s * sf + b;

				if (idx < ELRS_LI_BITS_MAX)
					raw_bits[idx] = (uint8_t)((g >> b) & 1u);
			}
		}
		for (int k = 0; k < nibbles * cr; k++) {
			int src = li->perm[k];

			code_bits[k] = src < total_raw ? raw_bits[src] : 0;
		}
	} else {
		/* Native SX1280 LORA_CR_LI decoder:
		 *   1. For SF >= 7, first 8 symbols are reduced-rate (SF - 2 bits/sym) at (4*v + 1) mod N.
		 *      Snap integer bin slip delta in {-2,-1,0,1,2} maximizing ((syms[s]+delta-1) & 3) == 0.
		 *   2. Subtract the 1-bin SX1280 payload offset on SF >= 7 (SF5/SF6 have 0 offset after
		 *      snapping to the 2 extra sync upchirps), Gray-encode, pack LSB-first into raw_bits[].
		 *   3. Rectangular transpose CR_LI deinterleaver: codeword k bit j is raw_bits[k + j * nibbles]. */
		int delta = 0;

		if (sf >= 7 && n_sym >= 8) {
			static const int cand_d[5] = { 0, -1, 1, -2, 2 };
			int best_cnt = -1;

			for (int di = 0; di < 5; di++) {
				int d = cand_d[di];
				int cnt = 0;

				for (int s = 0; s < 8; s++) {
					if ((((int)syms[s] + d - 1) & 3) == 0)
						cnt++;
				}
				if (cnt > best_cnt) {
					best_cnt = cnt;
					delta = d;
				}
			}
		}

		int bin_off = (sf >= 7) ? (delta - 1) : 0;

		for (int s = 0; s < n_sym; s++) {
			uint16_t a = (uint16_t)(((int)syms[s] + bin_off) & mask);
			int reduced = (sf >= 7 && s < 8);
			uint16_t v = reduced ? (uint16_t)(a >> 2) : a;
			int nb = reduced ? (sf - 2) : sf;
			uint16_t g = (uint16_t)(v ^ (v >> 1));

			for (int b = 0; b < nb; b++) {
				if (total_raw < ELRS_LI_BITS_MAX)
					raw_bits[total_raw++] = (uint8_t)((g >> b) & 1u);
			}
		}

		for (int k = 0; k < nibbles; k++) {
			for (int j = 0; j < cr; j++) {
				int src = k + j * nibbles;

				code_bits[k * cr + j] = (src < total_raw) ? raw_bits[src] : 0;
			}
		}
	}

	if (ota <= 0)
		return 0;
	if (ota > 13)
		ota = 13;
	memset(out_bytes, 0, (size_t)ota);
	for (int nib = 0; nib < nibbles; nib++) {
		uint8_t cw = 0;

		for (int b = 0; b < cr; b++)
			cw |= (uint8_t)(code_bits[nib * cr + b] << b);
		uint8_t d = (cr == 8) ? hamming_decode_4_8(cw, &corr, &uncorr) : hamming_decode_4_6(cw, &uncorr);

		if ((nib & 1) == 0)
			out_bytes[nib / 2] = d;
		else
			out_bytes[nib / 2] |= (uint8_t)(d << 4);
	}
	if (li->active && li->has_whiten) {
		for (int i = 0; i < ota; i++)
			out_bytes[i] ^= li->whiten[i];
	} else if (!(li->active && li->perm_len >= nibbles * cr)) {
		for (int i = 0; i < ota; i++)
			out_bytes[i] ^= lora_whiten_seq[i];
	}
	if (out_corr)
		*out_corr = corr;
	return uncorr;
}

/* ---- dechirp FFT helper ----------------------------------------------------------------------- */

static int dechirp_peak_ref(const struct elrs_lora_rx *rx, int sf, const cf *samples, int stride,
			    const float *restrict ref_re, const float *restrict ref_im,
			    float *peak_mag2, float *mean_mag2, float *frac_bin, double *out_pwr)
{
	int idx = sf - SF_MIN;
	int n = 1 << sf;
	float re[N_MAX], im[N_MAX], mag2[N_MAX];
	const uint8_t *br = rx->bitrev[idx];
	double pwr = 0.0;
	int best = 0;
	float best_p = -1.0f, sum_p = 0.0f;

	for (int k = 0; k < n; k++) {
		cf s = samples[k * stride];
		float sr = crealf(s), si = cimagf(s);
		float rr = ref_re[k], ri = ref_im[k];
		int dst = br[k];

		re[dst] = sr * rr - si * ri;
		im[dst] = sr * ri + si * rr;
		if (out_pwr)
			pwr += (double)(sr * sr + si * si);
	}
	lora_fft(rx, idx, n, re, im);
	int k = 0;
#if defined(__ARM_NEON)
	float32x4_t v_sum = vdupq_n_f32(0.0f);

	for (; k + 4 <= n; k += 4) {
		float32x4_t rv = vld1q_f32(re + k);
		float32x4_t iv = vld1q_f32(im + k);
		float32x4_t pv = vfmaq_f32(vmulq_f32(rv, rv), iv, iv);

		vst1q_f32(mag2 + k, pv);
		v_sum = vaddq_f32(v_sum, pv);
	}
	sum_p = vaddvq_f32(v_sum);
	for (int j = 0; j < n; j++) {
		if (mag2[j] > best_p) {
			best_p = mag2[j];
			best = j;
		}
	}
#else
	for (; k < n; k++) {
		float p = re[k] * re[k] + im[k] * im[k];

		mag2[k] = p;
		sum_p += p;
		if (p > best_p) {
			best_p = p;
			best = k;
		}
	}
#endif
	if (out_pwr)
		*out_pwr = pwr;
	if (peak_mag2)
		*peak_mag2 = best_p;
	if (mean_mag2)
		*mean_mag2 = (sum_p - best_p) / (float)(n - 1);
	if (frac_bin) {
		int bm = (best + n - 1) & (n - 1);
		int bp = (best + 1) & (n - 1);
		float am = sqrtf(mag2[bm]);
		float a0 = sqrtf(best_p);
		float ap = sqrtf(mag2[bp]);
		float denom = am - 2.0f * a0 + ap;
		float delta = fabsf(denom) > 1e-9f ? 0.5f * (am - ap) / denom : 0.0f;

		if (delta > 0.5f)
			delta = 0.5f;
		if (delta < -0.5f)
			delta = -0.5f;
		*frac_bin = delta;
	}
	return best;
}

static int dechirp_peak(struct elrs_lora_rx *rx, int sf, const cf *samples, int stride, int downchirp_ref,
			float *peak_mag2, float *mean_mag2, float *frac_bin)
{
	int idx = sf - SF_MIN;
	const float *ref_re = downchirp_ref ? rx->up_re[idx] : rx->dn_re[idx];
	const float *ref_im = downchirp_ref ? rx->up_im[idx] : rx->dn_im[idx];

	return dechirp_peak_ref(rx, sf, samples, stride, ref_re, ref_im, peak_mag2, mean_mag2, frac_bin, NULL);
}

static int wrap_signed(int bin, int n)
{
	bin %= n;
	if (bin < 0)
		bin += n;
	return bin >= n / 2 ? bin - n : bin;
}

/* Try to demodulate all LoRa packets for a given SF across `samples` (at 1.625 Msps, OSR=2). */
static int demod_for_sf(struct elrs_lora_rx *rx, const cf *samples, int n_samples, int sf, unsigned int rate_mask,
			struct elrs_lora_pkt *out, int max_out)
{
	const int n = 1 << sf;
	const int sym_len = 2 * n;	/* samples per symbol at OSR=2 */
	int found = 0;
	int pos = 0;

	/* Which rates use this SF? */
	int cand_rates[2], n_cand = 0;

	for (int r = 0; r < ELRS_RATE_COUNT; r++) {
		if (elrs_rates[r].modem == ELRS_MODEM_LORA && elrs_rates[r].sf == sf &&
		    (!rate_mask || (rate_mask & (1u << r))))
			cand_rates[n_cand++] = r;
	}
	if (!n_cand)
		return 0;

	int min_syms = 999;
	for (int i = 0; i < n_cand; i++) {
		int s = lora_payload_symbols(rx, cand_rates[i]);

		if (s < min_syms)
			min_syms = s;
	}

	while (pos + (6 + 4 + min_syms) * sym_len <= n_samples && found < max_out) {
		float p0 = 0.0f, m0 = 0.0f, fb0 = 0.0f;
		int k0 = dechirp_peak(rx, sf, samples + pos, 2, 0, &p0, &m0, &fb0);

		if (p0 < 6.0f * (m0 + 1e-9f)) {
			pos += n;	/* step half a symbol */
			continue;
		}
		/* Check for >= 4 consecutive matching upchirps. */
		int run = 1;
		int cur = pos + sym_len;

		while (cur + sym_len <= n_samples && run < 18) {
			float pk = 0.0f, mn = 0.0f;
			int kk = dechirp_peak(rx, sf, samples + cur, 2, 0, &pk, &mn, NULL);
			int diff = wrap_signed(kk - k0, n);

			if (pk < 5.0f * (mn + 1e-9f) || abs(diff) > 1)
				break;
			run++;
			cur += sym_len;
		}
		if (run < 5) {
			pos += n;
			continue;
		}

		/* Search forward from `cur` for the 2.25 downchirps (SFD).
		 * Because `cur` is the first symbol after the preamble upchirps, the two sync-word
		 * symbols lie at ~cur and ~cur + sym_len, and the 2.25 downchirps begin near
		 * cur + 2 * sym_len. Step in quarter-symbol increments (n/2 samples) and pick the
		 * earliest strong 2-symbol downchirp run whose preceding symbol is NOT a downchirp. */
		int sfd_search_start = cur + n;
		int sfd_search_end = cur + 4 * sym_len;

		if (sfd_search_end + 2 * sym_len > n_samples)
			sfd_search_end = n_samples - 2 * sym_len;

		int sfd_pos = -1;
		int k_dn = 0;
		float best_dn_score = 0.0f;

		for (int sp = sfd_search_start; sp <= sfd_search_end; sp += n / 2) {
			float pk1 = 0.0f, mn1 = 0.0f, pk2 = 0.0f, mn2 = 0.0f;
			int kd1 = dechirp_peak(rx, sf, samples + sp, 2, 1, &pk1, &mn1, NULL);
			int kd2 = dechirp_peak(rx, sf, samples + sp + sym_len, 2, 1, &pk2, &mn2, NULL);
			float r1 = pk1 / (mn1 + 1e-9f);
			float r2 = pk2 / (mn2 + 1e-9f);

			if (r1 > 6.0f && r2 > 6.0f && abs(wrap_signed(kd2 - kd1, n)) <= 1) {
				/* Reject if sp - sym_len is already a strong downchirp (that would mean sp is 1 sym late). */
				float pk_prev = 0.0f, mn_prev = 0.0f;

				if (sp >= sym_len)
					dechirp_peak(rx, sf, samples + sp - sym_len, 2, 1, &pk_prev, &mn_prev, NULL);
				if (pk_prev > 0.5f * pk1 && pk_prev > 6.0f * (mn_prev + 1e-9f))
					continue;
				float score = r1 + r2;

				if (score > best_dn_score) {
					best_dn_score = score;
					sfd_pos = sp;
					k_dn = kd1;
				}
			}
		}
		if (sfd_pos < 0) {
			pos = cur;
			continue;
		}

		/* Jointly resolve exact SFD start (STO = 0) and CFO on the SAME symbol grid:
		 * Measure ku_here at sfd_pos - 3*sym_len and kd_here at sfd_pos so both share the
		 * exact same STO_here: ku_here = STO_here + CFO, kd_here = -STO_here + CFO.
		 * Shifting sfd_pos by -(ku_here - kd_here) samples aligns STO -> 0 cleanly. */
		float pku0 = 0.0f, mnu0 = 0.0f;
		int ku_here = (sfd_pos >= 3 * sym_len)
				  ? dechirp_peak(rx, sf, samples + sfd_pos - 3 * sym_len, 2, 0, &pku0, &mnu0, NULL)
				  : k0;
		double k_up_init = (double)wrap_signed(ku_here, n);
		double k_dn_init = (double)wrap_signed(k_dn, n);
		int best_sfd = sfd_pos;
		double cfo_bins = 0.0;
		float best_align_score = -1.0f;

		for (int wrap = 0; wrap < 2; wrap++) {
			double diff = (double)wrap_signed(ku_here - k_dn, n);

			if (wrap == 1)
				diff += (diff >= 0.0 ? -(double)n : (double)n);
			(void)k_up_init;
			(void)k_dn_init;
			int cand_base = sfd_pos - (int)llround(diff);

			/* Fine search ±4 samples around cand_base for exact OSR=2 sample alignment. */
			for (int d = -4; d <= 4; d++) {
				int cand = cand_base + d;

				if (cand < 3 * sym_len || cand + 2 * sym_len > n_samples)
					continue;
				float pku = 0.0f, mnu = 0.0f, fbu = 0.0f;
				float pk1 = 0.0f, mn1 = 0.0f, fb1 = 0.0f;
				float pk2 = 0.0f, mn2 = 0.0f;
				float pks0 = 0.0f, mns0 = 0.0f;
				int ku = dechirp_peak(rx, sf, samples + cand - 3 * sym_len, 2, 0, &pku, &mnu, &fbu);
				int ks0 = dechirp_peak(rx, sf, samples + cand - 2 * sym_len, 2, 0, &pks0, &mns0, NULL);
				int kd1 = dechirp_peak(rx, sf, samples + cand, 2, 1, &pk1, &mn1, &fb1);
				dechirp_peak(rx, sf, samples + cand + sym_len, 2, 1, &pk2, &mn2, NULL);

				/* At true SFD start:
				 * 1. cand - 3*sym_len (preamble upchirp) has ku ≈ kd1 (both equal CFO, small!)
				 * 2. cand - 2*sym_len (sync0) differs from ku by ~+8 (not 0!). */
				int cfo_diff = abs(wrap_signed(ku - kd1, n));
				int s0_diff = wrap_signed(ks0 - ku, n);
				double cfo_est = 0.5 * ((double)wrap_signed(ku, n) + fbu +
							(double)wrap_signed(kd1, n) + fb1);

				if (cfo_diff > 1 || fabs(cfo_est) > (double)n * 0.25)
					continue;
				float score = pk1 + pk2 + pku;
				if (abs(s0_diff - 8) <= 1)
					score *= 2.0f;
				if (score > best_align_score) {
					best_align_score = score;
					best_sfd = cand;
					cfo_bins = cfo_est;
				}
			}
		}
		if (best_align_score < 0.0f) {
			pos = cur;
			continue;
		}

		double cfo_hz = cfo_bins * (ELRS_LORA_BW_HZ / (double)n);
		double phase_step = -6.28318530717958647692 * cfo_bins / (double)n;
		int max_cand_syms = 0;

		for (int i = 0; i < n_cand; i++) {
			int ns = lora_payload_symbols(rx, cand_rates[i]);

			if (ns > max_cand_syms)
				max_cand_syms = ns;
		}
		if (max_cand_syms > MAX_PAYLOAD_SYMS)
			max_cand_syms = MAX_PAYLOAD_SYMS;

		/* Precompute fused CFO-derotation * downchirp reference ONCE per packet via phasor recurrence. */
		float cfo_ref_re[N_MAX], cfo_ref_im[N_MAX];
		{
			int sf_idx = sf - SF_MIN;
			const float *dnr = rx->dn_re[sf_idx];
			const float *dni = rx->dn_im[sf_idx];
			double sr = cos(phase_step), si = sin(phase_step);
			double cr = 1.0, ci = 0.0;

			for (int k = 0; k < n; k++) {
				if ((k & 63) == 0 && k > 0) {
					double ang = phase_step * (double)k;

					cr = cos(ang);
					ci = sin(ang);
				}
				float rr = (float)cr, ri = (float)ci;

				cfo_ref_re[k] = dnr[k] * rr - dni[k] * ri;
				cfo_ref_im[k] = dnr[k] * ri + dni[k] * rr;
				double nr = cr * sr - ci * si;
				double ni = cr * si + ci * sr;

				cr = nr;
				ci = ni;
			}
		}

		/* Payload start after best_sfd:
		 * - SF >= 7: 2.25 symbols (= 4*n + n/2 samples at OSR=2) after SFD.
		 * - SF <= 6: SX1280 transmits 2 extra unmodulated upchirps right after the 2.25-sym SFD
		 *   (total 4.25 symbols = 8*n + n/2 samples). Dechirp those 2 upchirps with the
		 *   CFO-derotated reference to snap the payload grid to sub-chip accuracy. */
		int payload_start = best_sfd + 4 * n + n / 2;

		if (sf <= 6) {
			int ext_pos = payload_start;

			payload_start = best_sfd + 8 * n + n / 2;
			if (ext_pos >= 0 && ext_pos + 2 * sym_len <= n_samples) {
				float pke0 = 0.0f, mne0 = 0.0f, fbe0 = 0.0f;
				float pke1 = 0.0f, mne1 = 0.0f, fbe1 = 0.0f;
				int ke0 = dechirp_peak_ref(rx, sf, samples + ext_pos, 2, cfo_ref_re, cfo_ref_im,
							   &pke0, &mne0, &fbe0, NULL);
				int ke1 = dechirp_peak_ref(rx, sf, samples + ext_pos + sym_len, 2, cfo_ref_re,
							   cfo_ref_im, &pke1, &mne1, &fbe1, NULL);

				if (pke0 > 5.0f * (mne0 + 1e-9f) && pke1 > 5.0f * (mne1 + 1e-9f) &&
				    abs(wrap_signed(ke1 - ke0, n)) <= 1) {
					double dt_chips = 0.5 * ((double)wrap_signed(ke0, n) + (double)fbe0 +
								 (double)wrap_signed(ke1, n) + (double)fbe1);

					if (fabs(dt_chips) <= 4.0) {
						int snapped = payload_start - (int)llround(2.0 * dt_chips);

						if (snapped >= 0)
							payload_start = snapped;
					}
				}
			}
		}

		/* Extract payload symbols with fused CFO derotation + dechirp. */
		uint16_t syms[MAX_PAYLOAD_SYMS];
		double sym_snr[MAX_PAYLOAD_SYMS], sym_pwr[MAX_PAYLOAD_SYMS];
		int extracted = 0;

		for (int s = 0; s < max_cand_syms; s++) {
			int sp = payload_start + s * sym_len;

			if (sp + sym_len > n_samples)
				break;
			float pk = 0.0f, mn = 0.0f;
			double pwr = 0.0;
			int bin = dechirp_peak_ref(rx, sf, samples + sp, 2, cfo_ref_re, cfo_ref_im,
						   &pk, &mn, NULL, &pwr);

			syms[s] = (uint16_t)bin;
			sym_snr[s] = (double)pk / ((double)mn + 1e-9);
			sym_pwr[s] = pwr / (double)n;
			extracted++;
		}

		/* Choose matching rate(s) for this SF (when both OTA4 and OTA8 share an SF, e.g.,
		 * L500 vs L333 at SF5 or L150 vs L100 at SF7, select by continuous symbol energy).
		 * Requiring active energy immediately across best_syms..best_syms+1 as well as the
		 * tail prevents a back-to-back downlink L500 packet from being misclassified as L333. */
		int chosen = -1;
		int best_syms = 0;

		for (int i = 0; i < n_cand; i++) {
			int r = cand_rates[i];
			int ns = lora_payload_symbols(rx, r);

			if (extracted < ns)
				continue;
			if (chosen < 0) {
				chosen = r;
				best_syms = ns;
			} else if (ns > best_syms) {
				int extra = ns - best_syms;
				int active = 0;
				int bridge_ok = (sym_snr[best_syms] > 6.0 &&
						 (best_syms + 1 >= ns || sym_snr[best_syms + 1] > 6.0));
				int tail_ok = (sym_snr[ns - 1] > 6.0);

				for (int s = best_syms; s < ns; s++)
					if (sym_snr[s] > 6.0)
						active++;
				if (bridge_ok && tail_ok && active * 4 >= extra * 3) {
					chosen = r;
					best_syms = ns;
				}
			}
		}

		if (chosen >= 0 && found < max_out) {
			struct elrs_lora_pkt *pkt = &out[found++];
			int preamble_start = best_sfd - (elrs_rates[chosen].preamble_syms + 2) * sym_len;
			double pwr_sum = 0.0, snr_sum = 0.0;

			for (int s = 0; s < best_syms; s++) {
				pwr_sum += sym_pwr[s];
				snr_sum += sym_snr[s];
			}
			if (preamble_start < 0)
				preamble_start = pos;
			memset(pkt, 0, sizeof(*pkt));
			pkt->rate_id = chosen;
			pkt->sf = sf;
			pkt->cr = elrs_rates[chosen].cr;
			pkt->len = elrs_rates[chosen].ota_bytes;
			pkt->sample_offset = preamble_start;
			pkt->end_offset = payload_start + best_syms * sym_len;
			pkt->cfo_hz = (float)cfo_hz;
			pkt->power = (float)(pwr_sum / (double)(best_syms > 0 ? best_syms : 1));
			/* Processing gain of N-point dechirp FFT is N; linear SNR ≈ (peak/mean - 1) / N. */
			double lin_snr = (snr_sum / (double)(best_syms > 0 ? best_syms : 1) - 1.0) / (double)n;
			pkt->snr_db = (float)(10.0 * log10(lin_snr > 1e-4 ? lin_snr : 1e-4));
			int best_corr = 0;
			int best_uncorr = lora_decode_payload(rx, chosen, syms, best_syms, pkt->bytes, &best_corr);

			/* If Hamming FEC detected uncorrectable errors (or >= 3 single-bit corrections on CR 4/8),
			 * retry the adjacent OSR=2 half-chip sample alignments (+/- 1 sample) to recover from
			 * half-chip STO boundary straddling on real RF bursts. */
			if ((pkt->cr == 8 && (best_uncorr > 0 || best_corr >= 3)) ||
			    (pkt->cr == 6 && best_uncorr > 0)) {
				static const int shifts[2] = { 1, -1 };

				for (int si = 0; si < 2 && (best_uncorr > 0 || best_corr > 0); si++) {
					int sh = shifts[si];
					int alt_start = payload_start + sh;

					if (alt_start < 0 || alt_start + best_syms * sym_len > n_samples)
						continue;
					uint16_t alt_syms[MAX_PAYLOAD_SYMS];

					for (int s = 0; s < best_syms; s++) {
						alt_syms[s] = (uint16_t)dechirp_peak_ref(
							rx, sf, samples + alt_start + s * sym_len, 2,
							cfo_ref_re, cfo_ref_im, NULL, NULL, NULL, NULL);
					}
					uint8_t alt_bytes[13];
					int alt_corr = 0;
					int alt_uncorr = lora_decode_payload(rx, chosen, alt_syms, best_syms,
									     alt_bytes, &alt_corr);

					if (alt_uncorr < best_uncorr ||
					    (alt_uncorr == best_uncorr && alt_corr < best_corr)) {
						memcpy(pkt->bytes, alt_bytes, (size_t)pkt->len);
						best_uncorr = alt_uncorr;
						best_corr = alt_corr;
					}
				}
			}
			pkt->fec_uncorr = best_uncorr;
			pos = (int)pkt->end_offset;
		} else {
			pos = best_sfd + 2 * sym_len;
		}
	}
	return found;
}

int elrs_lora_demod(struct elrs_lora_rx *rx, const cf *samples, int n_samples, unsigned int rate_mask,
		    struct elrs_lora_pkt *out, int max_out)
{
	int total = 0;
	int order[SF_MAX - SF_MIN + 1];
	int n_order = 0;

	if (!rx || !samples || n_samples < 512 || max_out <= 0)
		return 0;

	/* Try last locked SF first during blind search to skip redundant full-buffer scans. */
	if (!rate_mask && rx->last_sf >= SF_MIN && rx->last_sf <= SF_MAX)
		order[n_order++] = rx->last_sf;
	for (int sf = SF_MIN; sf <= SF_MAX; sf++) {
		if (!n_order || sf != order[0])
			order[n_order++] = sf;
	}

	for (int i = 0; i < n_order && total < max_out; i++) {
		int sf = order[i];
		int got = demod_for_sf(rx, samples, n_samples, sf, rate_mask, out + total, max_out - total);

		total += got;
		if (got > 0) {
			rx->last_sf = sf;
			/* If we found a clean packet during blind search, stop scanning other SFs on the same burst. */
			if (!rate_mask)
				break;
		}
	}
	return total;
}
