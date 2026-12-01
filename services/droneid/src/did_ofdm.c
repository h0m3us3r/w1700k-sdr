// SPDX-License-Identifier: MIT
/* Stage 2: DJI OcuSync DroneID OFDM synchronization, Zadoff-Chu correlation,
 * CFO estimation, channel equalization, QPSK demapping, and Gold descrambling.
 *
 * Uses split-rail radix-4/2 DIT NEON 16,384-pt and 1,024-pt FFT/IFFT (zero kiss_fft overhead),
 * NEON CP autocorrelation, NEON chunked phasor CFO rotation, NEON ZC matched-filter multiply,
 * and NEON MRC equalization.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "droneid.h"

#define CORR_FFT 16384			/* covers up to ~1.06 ms at 15.36 Msps in one FFT */
#define CORR_LOG2 14
#define SYM_LOG2 10
#define ZC_PEAK_MIN_SNR_DB 8.0f

struct did_ofdm {
	int max_icfo_bins;
	int turbo_iters;

	/* Split-rail FFT tables for 1024-pt symbol FFT and 16384-pt ZC matched filter. */
	uint16_t br1024[DID_FFT_SIZE];
	float tw1024_re[DID_FFT_SIZE], tw1024_im[DID_FFT_SIZE];
	uint16_t *br16k;
	float *tw16k_re, *tw16k_im;

	cf zc600_freq[DID_ZC_LEN];
	cf zc147_freq[DID_ZC_LEN];
	cf zc600_time[DID_FFT_SIZE];
	cf zc147_time[DID_FFT_SIZE];
	float *zc147_fft_re, *zc147_fft_im;	/* conj(FFT(zc147_time)) / CORR_FFT in split rails */

	uint8_t gold[DID_CODED_BITS];

	/* Reusable per-worker scratch buffers (zero per-burst mallocs; keeps stack < 4 KiB on musl). */
	cf *buf_shift;
	float *buf_fft_re, *buf_fft_im;
	float *buf_out_re, *buf_out_im;
	float sym_re[DID_FFT_SIZE], sym_im[DID_FFT_SIZE];
	cf z4_rx[DID_DATA_SC];
	cf z6_rx[DID_DATA_SC];
	cf ch_est[DID_DATA_SC];
	cf ch_smooth[DID_DATA_SC];
	cf raw_syms[DID_DATA_SYMS][DID_DATA_SC];
	cf eq_syms[DID_DATA_SYMS][DID_DATA_SC];
	float llr[DID_CODED_BITS];
	struct did_turbo_ws *turbo_ws;
};

static void init_fft_tables(int n, int log2n, uint16_t *bitrev, float *tw_re, float *tw_im)
{
	for (int i = 0; i < n; i++) {
		int r = 0;

		for (int b = 0; b < log2n; b++)
			r = (r << 1) | ((i >> b) & 1);
		bitrev[i] = (uint16_t)r;
	}
	for (int len = 8; len <= n; len <<= 1) {
		int half = len >> 1;

		for (int j = 0; j < half; j++) {
			double a = -6.28318530717958647692 * (double)j / (double)len;

			tw_re[half + j] = (float)cos(a);
			tw_im[half + j] = (float)sin(a);
		}
	}
}

/* Split-rail radix-4/2 DIT FFT (bit-reversed input -> natural-order forward DFT). */
static void dit_fft(float *restrict re, float *restrict im, int n,
		    const float *restrict tw_re, const float *restrict tw_im)
{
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

static void sym_fft1024_extract600(struct did_ofdm *o, const cf *in, cf sc600[DID_DATA_SC])
{
	float *re = o->sym_re, *im = o->sym_im;

	for (int i = 0; i < DID_FFT_SIZE; i++) {
		int dst = o->br1024[i];

		re[dst] = crealf(in[i]);
		im[dst] = cimagf(in[i]);
	}
	dit_fft(re, im, DID_FFT_SIZE, o->tw1024_re, o->tw1024_im);
	for (int k = 0; k < 300; k++) {
		sc600[k] = re[DID_FFT_SIZE - 300 + k] + I * im[DID_FFT_SIZE - 300 + k];
		sc600[300 + k] = re[1 + k] + I * im[1 + k];
	}
}

void did_zc_seq(int root, cf out_601[DID_ZC_LEN])
{
	for (int n = 0; n < DID_ZC_LEN; n++) {
		double angle = -3.14159265358979323846 * (double)root * (double)n * (double)(n + 1) / (double)DID_ZC_LEN;

		out_601[n] = (float)cos(angle) + I * (float)sin(angle);
	}
	out_601[DID_ZC_LEN / 2] = 0.0f;	/* DC subcarrier is zeroed */
}

void did_gold_seq(uint32_t c_init, uint8_t out_7200[DID_CODED_BITS])
{
	/* 3GPP TS 36.211 §7.2 Gold sequence via two 31-bit shift registers (zero heap allocations). */
	const int Nc = 1600;
	uint32_t x1 = 1u;
	uint32_t x2 = c_init & 0x7fffffffu;

	for (int n = 0; n < Nc; n++) {
		uint32_t b1 = ((x1 >> 3) ^ x1) & 1u;
		uint32_t b2 = ((x2 >> 3) ^ (x2 >> 2) ^ (x2 >> 1) ^ x2) & 1u;

		x1 = (x1 >> 1) | (b1 << 30);
		x2 = (x2 >> 1) | (b2 << 30);
	}
	for (int n = 0; n < DID_CODED_BITS; n++) {
		out_7200[n] = (uint8_t)((x1 ^ x2) & 1u);
		uint32_t b1 = ((x1 >> 3) ^ x1) & 1u;
		uint32_t b2 = ((x2 >> 3) ^ (x2 >> 2) ^ (x2 >> 1) ^ x2) & 1u;

		x1 = (x1 >> 1) | (b1 << 30);
		x2 = (x2 >> 1) | (b2 << 30);
	}
}

static void make_zc_time(struct did_ofdm *o, const cf zc_freq[DID_ZC_LEN], cf out_time[DID_FFT_SIZE])
{
	cf grid[DID_FFT_SIZE];
	float *re = o->sym_re, *im = o->sym_im;

	memset(grid, 0, sizeof(grid));
	/* Subcarriers -300..-1 -> bins 724..1023; +1..+300 -> bins 1..300; DC bin 0 = 0. */
	for (int k = 0; k < 300; k++) {
		grid[DID_FFT_SIZE - 300 + k] = zc_freq[k];
		grid[1 + k] = zc_freq[301 + k];
	}
	/* Unscaled IFFT via conj(FFT(conj(grid))). */
	for (int i = 0; i < DID_FFT_SIZE; i++) {
		int dst = o->br1024[i];

		re[dst] = crealf(grid[i]);
		im[dst] = -cimagf(grid[i]);
	}
	dit_fft(re, im, DID_FFT_SIZE, o->tw1024_re, o->tw1024_im);
	double e = 0.0;

	for (int n = 0; n < DID_FFT_SIZE; n++) {
		im[n] = -im[n];
		e += (double)(re[n] * re[n] + im[n] * im[n]);
	}
	float inv = e > 0.0 ? (float)(1.0 / sqrt(e)) : 1.0f;

	for (int n = 0; n < DID_FFT_SIZE; n++)
		out_time[n] = (re[n] * inv) + I * (im[n] * inv);
}

struct did_ofdm *did_ofdm_new(int max_icfo_bins, int turbo_iters)
{
	struct did_ofdm *o = calloc(1, sizeof(*o));

	if (!o)
		return NULL;
	o->max_icfo_bins = max_icfo_bins >= 0 ? max_icfo_bins : 10;
	o->turbo_iters = turbo_iters >= 0 ? turbo_iters : 8;

	o->br16k = malloc(CORR_FFT * sizeof(uint16_t));
	o->tw16k_re = malloc(CORR_FFT * sizeof(float));
	o->tw16k_im = malloc(CORR_FFT * sizeof(float));
	o->zc147_fft_re = malloc(CORR_FFT * sizeof(float));
	o->zc147_fft_im = malloc(CORR_FFT * sizeof(float));
	o->buf_shift = malloc(CORR_FFT * sizeof(cf));
	o->buf_fft_re = malloc(CORR_FFT * sizeof(float));
	o->buf_fft_im = malloc(CORR_FFT * sizeof(float));
	o->buf_out_re = malloc(CORR_FFT * sizeof(float));
	o->buf_out_im = malloc(CORR_FFT * sizeof(float));
	o->turbo_ws = did_turbo_ws_new();
	if (!o->br16k || !o->tw16k_re || !o->tw16k_im || !o->zc147_fft_re || !o->zc147_fft_im ||
	    !o->buf_shift || !o->buf_fft_re || !o->buf_fft_im || !o->buf_out_re || !o->buf_out_im || !o->turbo_ws) {
		did_ofdm_free(o);
		return NULL;
	}

	init_fft_tables(DID_FFT_SIZE, SYM_LOG2, o->br1024, o->tw1024_re, o->tw1024_im);
	init_fft_tables(CORR_FFT, CORR_LOG2, o->br16k, o->tw16k_re, o->tw16k_im);

	did_zc_seq(DID_ZC_ROOT_SYM4, o->zc600_freq);
	did_zc_seq(DID_ZC_ROOT_SYM6, o->zc147_freq);
	make_zc_time(o, o->zc600_freq, o->zc600_time);
	make_zc_time(o, o->zc147_freq, o->zc147_time);
	did_gold_seq(DID_GOLD_C_INIT, o->gold);

	/* Precompute conj(FFT(zc147_time)) / CORR_FFT in split rails for fast matched filter correlation. */
	memset(o->zc147_fft_re, 0, CORR_FFT * sizeof(float));
	memset(o->zc147_fft_im, 0, CORR_FFT * sizeof(float));
	for (int i = 0; i < DID_FFT_SIZE; i++) {
		int dst = o->br16k[i];

		o->zc147_fft_re[dst] = crealf(o->zc147_time[i]);
		o->zc147_fft_im[dst] = cimagf(o->zc147_time[i]);
	}
	dit_fft(o->zc147_fft_re, o->zc147_fft_im, CORR_FFT, o->tw16k_re, o->tw16k_im);
	const float inv_corr = 1.0f / (float)CORR_FFT;

	for (int i = 0; i < CORR_FFT; i++) {
		o->zc147_fft_re[i] *= inv_corr;
		o->zc147_fft_im[i] = -o->zc147_fft_im[i] * inv_corr;
	}
	return o;
}

void did_ofdm_set_turbo_iters(struct did_ofdm *o, int turbo_iters)
{
	if (o && turbo_iters >= 0)
		o->turbo_iters = turbo_iters;
}

void did_ofdm_free(struct did_ofdm *o)
{
	if (!o)
		return;
	free(o->br16k);
	free(o->tw16k_re);
	free(o->tw16k_im);
	free(o->zc147_fft_re);
	free(o->zc147_fft_im);
	free(o->buf_shift);
	free(o->buf_fft_re);
	free(o->buf_fft_im);
	free(o->buf_out_re);
	free(o->buf_out_im);
	did_turbo_ws_free(o->turbo_ws);
	free(o);
}

/* Estimate fractional CFO (|ffo| < 7.5 kHz) via cyclic-prefix autocorrelation at lag = 1024. */
static double estimate_cp_ffo(const cf *iq, int nsamp)
{
	double re = 0.0, im = 0.0;
	int n = 0;
	const int limit = nsamp - DID_FFT_SIZE;

#if defined(__ARM_NEON)
	const float *iqf = (const float *)(const void *)iq;

	for (; n + 4 <= limit; ) {
		int blk_end = n + 1024;

		if (blk_end > (limit & ~3))
			blk_end = limit & ~3;
		float32x4_t vre = vdupq_n_f32(0.0f), vim = vdupq_n_f32(0.0f);

		for (; n < blk_end; n += 4) {
			float32x4x2_t a = vld2q_f32(iqf + 2 * (n + DID_FFT_SIZE));
			float32x4x2_t b = vld2q_f32(iqf + 2 * n);

			vre = vfmaq_f32(vfmaq_f32(vre, a.val[0], b.val[0]), a.val[1], b.val[1]);
			vim = vfmsq_f32(vfmaq_f32(vim, a.val[1], b.val[0]), a.val[0], b.val[1]);
		}
		re += (double)vaddvq_f32(vre);
		im += (double)vaddvq_f32(vim);
	}
#endif
	for (; n < limit; n++) {
		float ar = crealf(iq[n + DID_FFT_SIZE]), ai = cimagf(iq[n + DID_FFT_SIZE]);
		float br = crealf(iq[n]), bi = cimagf(iq[n]);

		re += (double)(ar * br + ai * bi);
		im += (double)(ai * br - ar * bi);
	}
	if (re * re + im * im < 1e-20)
		return 0.0;
	double phi = atan2(im, re);

	return phi * (DID_BASEBAND_FS / (2.0 * M_PI * (double)DID_FFT_SIZE));
}

static void freq_shift(const cf *in, cf *out, int n, double df_hz)
{
	if (fabs(df_hz) < 1e-3) {
		if (out != in)
			memcpy(out, in, (size_t)n * sizeof(cf));
		return;
	}
	double w = -2.0 * M_PI * df_hz / DID_BASEBAND_FS;
	double c = 1.0, s = 0.0;
	double dc = cos(w), ds = sin(w);
	int i = 0;

#if defined(__ARM_NEON)
	if (n >= 8) {
		const float *inf = (const float *)(const void *)in;
		float *outf = (float *)(void *)out;
		double c4 = cos(4.0 * w), s4 = sin(4.0 * w);
		float32x4_t v_c4 = vdupq_n_f32((float)c4);
		float32x4_t v_s4 = vdupq_n_f32((float)s4);
		float a_c[4], a_s[4];

		for (int k = 0; k < 4; k++) {
			a_c[k] = (float)c;
			a_s[k] = (float)s;
			double nc = c * dc - s * ds;
			double ns = s * dc + c * ds;

			c = nc;
			s = ns;
		}
		float32x4_t vc = vld1q_f32(a_c);
		float32x4_t vs = vld1q_f32(a_s);

		for (; i + 4 <= n; i += 4) {
			float32x4x2_t v = vld2q_f32(inf + 2 * i);
			float32x4x2_t o = { .val = {
				vfmsq_f32(vmulq_f32(v.val[0], vc), v.val[1], vs),
				vfmaq_f32(vmulq_f32(v.val[0], vs), v.val[1], vc),
			} };

			vst2q_f32(outf + 2 * i, o);
			if (((i + 4) & 255) == 0 && i + 4 < n) {
				double ang = w * (double)(i + 4);

				c = cos(ang);
				s = sin(ang);
				for (int k = 0; k < 4; k++) {
					a_c[k] = (float)c;
					a_s[k] = (float)s;
					double nc = c * dc - s * ds;
					double ns = s * dc + c * ds;

					c = nc;
					s = ns;
				}
				vc = vld1q_f32(a_c);
				vs = vld1q_f32(a_s);
			} else {
				float32x4_t nvc = vfmsq_f32(vmulq_f32(vc, v_c4), vs, v_s4);
				float32x4_t nvs = vfmaq_f32(vmulq_f32(vs, v_c4), vc, v_s4);

				vc = nvc;
				vs = nvs;
			}
		}
		double ang = w * (double)i;

		c = cos(ang);
		s = sin(ang);
	}
#endif
	for (; i < n; i++) {
		float vi = crealf(in[i]), vq = cimagf(in[i]);

		out[i] = (float)(vi * c - vq * s) + I * (float)(vi * s + vq * c);
		double nc = c * dc - s * ds;
		double ns = s * dc + c * ds;

		if ((i & 255) == 255) {
			double inv = 1.0 / sqrt(nc * nc + ns * ns);

			nc *= inv;
			ns *= inv;
		}
		c = nc;
		s = ns;
	}
}

static cf dot_conj(const cf *a, const cf *b, int n)
{
	double re = 0.0, im = 0.0;
	int i = 0;

#if defined(__ARM_NEON)
	const float *af = (const float *)(const void *)a;
	const float *bf = (const float *)(const void *)b;
	float32x4_t vre = vdupq_n_f32(0.0f), vim = vdupq_n_f32(0.0f);

	for (; i + 4 <= n; i += 4) {
		float32x4x2_t va = vld2q_f32(af + 2 * i);
		float32x4x2_t vb = vld2q_f32(bf + 2 * i);

		vre = vfmaq_f32(vfmaq_f32(vre, va.val[0], vb.val[0]), va.val[1], vb.val[1]);
		vim = vfmsq_f32(vfmaq_f32(vim, va.val[1], vb.val[0]), va.val[0], vb.val[1]);
	}
	re = (double)vaddvq_f32(vre);
	im = (double)vaddvq_f32(vim);
#endif
	for (; i < n; i++) {
		float ar = crealf(a[i]), ai = cimagf(a[i]);
		float br = crealf(b[i]), bi = cimagf(b[i]);

		re += (double)(ar * br + ai * bi);
		im += (double)(ai * br - ar * bi);
	}
	return (float)re + I * (float)im;
}

static double energy_of(const cf *a, int n)
{
	double e = 0.0;
	int i = 0;

#if defined(__ARM_NEON)
	const float *af = (const float *)(const void *)a;
	float32x4_t ve = vdupq_n_f32(0.0f);

	for (; i + 4 <= n; i += 4) {
		float32x4x2_t va = vld2q_f32(af + 2 * i);

		ve = vfmaq_f32(vfmaq_f32(ve, va.val[0], va.val[0]), va.val[1], va.val[1]);
	}
	e = (double)vaddvq_f32(ve);
#endif
	for (; i < n; i++)
		e += (double)(crealf(a[i]) * crealf(a[i]) + cimagf(a[i]) * cimagf(a[i]));
	return e;
}

/* Compute normalized correlation |<iq[pos..pos+1023] * e^{-j 2 pi m k / 1024}, ref>|^2 / E(iq). */
static double check_zc_at(const cf *iq, int pos, int m, const cf ref[DID_FFT_SIZE])
{
	if (m == 0) {
		cf c = dot_conj(iq + pos, ref, DID_FFT_SIZE);
		double e = energy_of(iq + pos, DID_FFT_SIZE);

		return e > 1e-12 ? ((double)(crealf(c) * crealf(c) + cimagf(c) * cimagf(c)) / e) : 0.0;
	}
	double re = 0.0, im = 0.0, e = 0.0;
	double w = -2.0 * M_PI * (double)m / (double)DID_FFT_SIZE;
	double c = 1.0, s = 0.0, dc = cos(w), ds = sin(w);

	for (int k = 0; k < DID_FFT_SIZE; k++) {
		cf v = iq[pos + k];
		float vr = crealf(v), vi = cimagf(v);

		e += (double)(vr * vr + vi * vi);
		float sr = (float)(vr * c - vi * s);
		float si = (float)(vr * s + vi * c);
		float rr = crealf(ref[k]), ri = cimagf(ref[k]);

		re += (double)(sr * rr + si * ri);
		im += (double)(si * rr - sr * ri);
		double nc = c * dc - s * ds;
		double ns = s * dc + c * ds;

		c = nc;
		s = ns;
	}
	return e > 1e-12 ? ((re * re + im * im) / e) : 0.0;
}

/* Search ZC root 147 peak across integer CFO bins m = 0, +1, -1, ..., ±max_icfo_bins.
 * Because ZC sequences exhibit range-Doppler coupling (a shift of m*15 kHz moves the ZC147 peak
 * in time without killing its SNR), we MUST confirm ZC600 at exact offset -2*1096 = -2192
 * samples before accepting or early-exiting on a candidate m! */
static int find_zc_pair(struct did_ofdm *o, const cf *iq, int nsamp,
			int *best_pos, int *best_m, float *best_snr_db)
{
	int n = nsamp < CORR_FFT ? nsamp : CORR_FFT;
	float *fr = o->buf_fft_re, *fi = o->buf_fft_im;
	float *ore = o->buf_out_re, *oim = o->buf_out_im;
	const float *zr = o->zc147_fft_re, *zi = o->zc147_fft_im;
	const uint16_t *br = o->br16k;

	memset(fr, 0, CORR_FFT * sizeof(float));
	memset(fi, 0, CORR_FFT * sizeof(float));
	for (int i = 0; i < n; i++) {
		int dst = br[i];

		fr[dst] = crealf(iq[i]);
		fi[dst] = cimagf(iq[i]);
	}
	dit_fft(fr, fi, CORR_FFT, o->tw16k_re, o->tw16k_im);

	const int bins_per_sc = CORR_FFT / DID_FFT_SIZE;	/* 16 */
	int found_pos = -1, found_m = 0;
	float found_snr = 0.0f;
	double found_score = 0.0;

	int lo = 4 * DID_SYM_SHORT;
	int hi = n - (3 * DID_SYM_SHORT + 8 + DID_FFT_SIZE);

	if (hi <= lo)
		return 0;

	for (int step = 0; step <= 2 * o->max_icfo_bins; step++) {
		int m = (step == 0) ? 0 : ((step & 1) ? ((step + 1) >> 1) : -(step >> 1));
		int shift = (m * bins_per_sc) & (CORR_FFT - 1);

		/* Multiply FFT(iq)[(k+shift) & mask] * conj(FFT(zc147))[k] and bit-reverse scatter
		 * conjugate directly for unscaled IFFT: conj(FFT(conj(prod))). */
		for (int k = 0; k < CORR_FFT; k++) {
			int src = (k + shift) & (CORR_FFT - 1);
			int dst = br[k];
			float xr = fr[src], xi = fi[src];
			float yr = zr[k], yi = zi[k];

			ore[dst] = xr * yr - xi * yi;
			oim[dst] = -(xr * yi + xi * yr);
		}
		dit_fft(ore, oim, CORR_FFT, o->tw16k_re, o->tw16k_im);

		float peak_p = 0.0f;
		int peak_i = lo;
		double sum_p = 0.0;
		int i = lo;

#if defined(__ARM_NEON)
		{
			float32x4_t v_sum = vdupq_n_f32(0.0f);
			float32x4_t v_max = vdupq_n_f32(0.0f);

			for (; i + 4 <= hi + 1; i += 4) {
				float32x4_t vr = vld1q_f32(ore + i);
				float32x4_t vi = vld1q_f32(oim + i);
				float32x4_t vp = vfmaq_f32(vmulq_f32(vr, vr), vi, vi);

				v_sum = vaddq_f32(v_sum, vp);
				v_max = vmaxq_f32(v_max, vp);
			}
			sum_p = (double)vaddvq_f32(v_sum);
			peak_p = vmaxvq_f32(v_max);
			/* Find exact index of peak_p across [lo, i). */
			for (int j = lo; j < i; j++) {
				float v = ore[j] * ore[j] + oim[j] * oim[j];

				if (v >= peak_p) {
					peak_p = v;
					peak_i = j;
					break;
				}
			}
		}
#endif
		for (; i <= hi; i++) {
			float v = ore[i] * ore[i] + oim[i] * oim[i];

			sum_p += (double)v;
			if (v > peak_p) {
				peak_p = v;
				peak_i = i;
			}
		}
		double mean_p = sum_p / (double)(hi - lo + 1);
		float snr_db = mean_p > 1e-20 ? (float)(10.0 * log10((double)peak_p / mean_p)) : 0.0f;

		if (snr_db < ZC_PEAK_MIN_SNR_DB)
			continue;

		/* Disambiguate range-Doppler coupling: confirm ZC600 at exact offset -2*1096! */
		int pos600 = peak_i - 2 * DID_SYM_SHORT;
		double n600 = check_zc_at(iq, pos600, m, o->zc600_time);
		double n147 = check_zc_at(iq, peak_i, m, o->zc147_time);
		double score = n600 * n147;

		if (n600 >= 0.04 && n147 >= 0.04 && score > found_score) {
			found_score = score;
			found_pos = peak_i;
			found_m = m;
			found_snr = snr_db;
			/* Strong unambiguous lock on BOTH ZC600 and ZC147 -> safe early exit. */
			if (n600 >= 0.20 && n147 >= 0.20)
				break;
		}
	}

	if (found_pos < 0)
		return 0;
	*best_pos = found_pos;
	*best_m = found_m;
	*best_snr_db = found_snr;
	return 1;
}

static void demap_descramble(const cf syms[DID_DATA_SYMS][DID_DATA_SC], const uint8_t gold[DID_CODED_BITS],
			     int rot, float llr[DID_CODED_BITS])
{
	/* Rotation angles: 0=0°, 1=90°, 2=180°, 3=270°. */
	static const float cr[4] = { 1.0f, 0.0f, -1.0f, 0.0f };
	static const float ci[4] = { 0.0f, 1.0f, 0.0f, -1.0f };
	float rc = cr[rot & 3], rs = ci[rot & 3];
	int bi = 0;

	for (int s = 0; s < DID_DATA_SYMS; s++) {
		for (int k = 0; k < DID_DATA_SC; k++) {
			float x = crealf(syms[s][k]);
			float y = cimagf(syms[s][k]);
			float rx = x * rc - y * rs;
			float ry = x * rs + y * rc;

			llr[bi] = gold[bi] ? -rx : rx;
			bi++;
			llr[bi] = gold[bi] ? -ry : ry;
			bi++;
		}
	}
}

int did_ofdm_decode(struct did_ofdm *o, const cf *iq, int nsamp, struct did_packet *pkt,
		    struct did_rx_meta *meta)
{
	if (!o || !iq || nsamp < DID_FRAME8_SAMPLES || !pkt || !meta)
		return 0;

	int n = nsamp < CORR_FFT ? nsamp : CORR_FFT;

	/* 1. Fractional CFO estimation & correction via cyclic-prefix autocorrelation. */
	double ffo_hz = estimate_cp_ffo(iq, n);

	freq_shift(iq, o->buf_shift, n, ffo_hz);

	/* 2. Fast-path ZC root-147 + ZC root-600 pair search across ±max_icfo_bins * 15 kHz. */
	int pos147 = -1, icfo_m = 0;
	float zc_snr_db = 0.0f;

	if (!find_zc_pair(o, o->buf_shift, n, &pos147, &icfo_m, &zc_snr_db))
		return 0;

	/* Apply integer CFO shift if non-zero. */
	double total_cfo = ffo_hz + (double)icfo_m * DID_SUBCARRIER_SP_HZ;

	if (icfo_m != 0)
		freq_shift(iq, o->buf_shift, n, total_cfo);

	/* 3. Confirm Symbol 4 (ZC600) at exact offset -2 * 1096 = -2192 samples before ZC147. */
	int pos600 = pos147 - 2 * DID_SYM_SHORT;

	if (pos600 < 2 * DID_SYM_SHORT || pos600 + 5 * DID_SYM_SHORT + 8 + DID_FFT_SIZE > n)
		return 0;

	cf c600 = dot_conj(o->buf_shift + pos600, o->zc600_time, DID_FFT_SIZE);
	cf c147 = dot_conj(o->buf_shift + pos147, o->zc147_time, DID_FFT_SIZE);
	double e600 = energy_of(o->buf_shift + pos600, DID_FFT_SIZE);
	double e147 = energy_of(o->buf_shift + pos147, DID_FFT_SIZE);

	if (e600 <= 1e-12 || e147 <= 1e-12)
		return 0;

	double norm600 = (double)(crealf(c600) * crealf(c600) + cimagf(c600) * cimagf(c600)) / e600;
	double norm147 = (double)(crealf(c147) * crealf(c147) + cimagf(c147) * cimagf(c147)) / e147;

	if (norm600 < 0.05 || norm147 < 0.05)
		return 0;

	/* 4. Fine residual CFO correction from phase rotation between Symbol 4 and Symbol 6. */
	cf dphase = c147 * conjf(c600);
	double resid_phi = atan2((double)cimagf(dphase), (double)crealf(dphase));
	double resid_cfo = resid_phi * (DID_BASEBAND_FS / (2.0 * M_PI * (double)(2 * DID_SYM_SHORT)));

	if (fabs(resid_cfo) > 1.0 && fabs(resid_cfo) < 3500.0) {
		total_cfo += resid_cfo;
		freq_shift(iq, o->buf_shift, n, total_cfo);
	}

	/* Detect 8-symbol vs 9-symbol frame by checking energy in Symbol 0 position. */
	int pos_sym0 = pos600 - 3 * DID_SYM_SHORT;
	int n_syms = 8;

	if (pos_sym0 >= 0) {
		double e0 = energy_of(o->buf_shift + pos_sym0, DID_FFT_SIZE);

		if (e0 > 0.25 * e600)
			n_syms = 9;
	}

	/* 5. OFDM 1024-pt FFT of ZC600, ZC147, and the 6 QPSK data symbols:
	 *    sym 2 (-2192), sym 3 (-1096), sym 5 (+1096), sym 7 (+3288), sym 8 (+4384), sym 9 (+5488). */
	static const int data_off[DID_DATA_SYMS] = {
		-2 * DID_SYM_SHORT,
		-1 * DID_SYM_SHORT,
		+1 * DID_SYM_SHORT,
		+3 * DID_SYM_SHORT,
		+4 * DID_SYM_SHORT,
		+5 * DID_SYM_SHORT + 8,		/* Symbol 9 has 80-sample CP (+8 over 72) */
	};
	cf *z4_rx = o->z4_rx, *z6_rx = o->z6_rx, *ch_est = o->ch_est, *ch_smooth = o->ch_smooth;

	sym_fft1024_extract600(o, o->buf_shift + pos600, z4_rx);
	sym_fft1024_extract600(o, o->buf_shift + pos147, z6_rx);

	/* Per-subcarrier channel estimate H[k] = 0.5 * (Y4[k]/ZC600[k] + Y6[k]/ZC147[k]). */
	for (int k = 0; k < DID_DATA_SC; k++) {
		int zidx = k < 300 ? k : (k + 1);
		cf h4 = z4_rx[k] * conjf(o->zc600_freq[zidx]);
		cf h6 = z6_rx[k] * conjf(o->zc147_freq[zidx]);

		ch_est[k] = 0.5f * (h4 + h6);
	}

	/* Light 5-tap frequency-domain smoothing on channel estimate for low-SNR robustness. */
	for (int k = 0; k < DID_DATA_SC; k++) {
		cf acc = 0.0f;
		int cnt = 0;

		for (int j = -2; j <= 2; j++) {
			int idx = k + j;

			if (idx >= 0 && idx < DID_DATA_SC) {
				acc += ch_est[idx];
				cnt++;
			}
		}
		ch_smooth[k] = acc / (float)cnt;
	}

	float mean_mag2 = (float)(energy_of(ch_smooth, DID_DATA_SC) / (double)DID_DATA_SC);
	float inv_mean = mean_mag2 > 1e-12f ? 1.0f / mean_mag2 : 0.0f;

	for (int s = 0; s < DID_DATA_SYMS; s++) {
		sym_fft1024_extract600(o, o->buf_shift + pos600 + data_off[s], o->raw_syms[s]);
		int k = 0;
#if defined(__ARM_NEON)
		const float *rawf = (const float *)(const void *)o->raw_syms[s];
		const float *chf = (const float *)(const void *)ch_smooth;
		float *eqf = (float *)(void *)o->eq_syms[s];
		const float32x4_t v_inv = vdupq_n_f32(inv_mean);
		const float32x4_t v_eps = vdupq_n_f32(1e-12f);
		const float32x4_t v_zero = vdupq_n_f32(0.0f);

		for (; k + 4 <= DID_DATA_SC; k += 4) {
			float32x4x2_t vr = vld2q_f32(rawf + 2 * k);
			float32x4x2_t vh = vld2q_f32(chf + 2 * k);
			float32x4_t m2 = vfmaq_f32(vmulq_f32(vh.val[0], vh.val[0]), vh.val[1], vh.val[1]);
			uint32x4_t ok = vcgtq_f32(m2, v_eps);
			float32x4_t er = vmulq_f32(vfmaq_f32(vmulq_f32(vr.val[0], vh.val[0]), vr.val[1], vh.val[1]), v_inv);
			float32x4_t ei = vmulq_f32(vfmsq_f32(vmulq_f32(vr.val[1], vh.val[0]), vr.val[0], vh.val[1]), v_inv);
			float32x4x2_t outv = { .val = { vbslq_f32(ok, er, v_zero), vbslq_f32(ok, ei, v_zero) } };

			vst2q_f32(eqf + 2 * k, outv);
		}
#endif
		for (; k < DID_DATA_SC; k++) {
			float mag2 = crealf(ch_smooth[k]) * crealf(ch_smooth[k]) +
				     cimagf(ch_smooth[k]) * cimagf(ch_smooth[k]);

			/* Normalized MRC weighting: matches ZF in flat channels without amplifying noise in fades. */
			o->eq_syms[s][k] = (mag2 > 1e-12f && inv_mean > 0.0f)
						   ? (o->raw_syms[s][k] * conjf(ch_smooth[k]) * inv_mean)
						   : 0.0f;
		}
	}

	float *llr = o->llr;
	uint8_t raw91[DID_PAYLOAD_BYTES];
	int used_turbo = 0, iters = 0, crc24a_ok = 0;
	int frame_off = pos600 - (n_syms == 9 ? 3 : 2) * DID_SYM_SHORT;

	if (frame_off < 0)
		frame_off = 0;

	/* Path A: ZC-equalized QPSK (resolved channel & phase -> try 0° first, then 90/180/270°). */
	for (int rot = 0; rot < 4; rot++) {
		demap_descramble(o->eq_syms, o->gold, rot, llr);
		if (did_turbo_decode_ex(o->turbo_ws, llr, rot == 0 ? o->turbo_iters : 0, raw91,
					&used_turbo, &iters, &crc24a_ok) &&
		    did_duml_parse(raw91, DID_PAYLOAD_BYTES, pkt) == 0) {
			meta->cfo_hz += total_cfo;
			meta->zc_snr_db = zc_snr_db;
			meta->n_symbols = n_syms;
			meta->used_turbo = used_turbo;
			meta->turbo_iters = iters;
			meta->crc24a_ok = crc24a_ok;
			meta->phase_rot = rot == 0 ? -1 : rot;
			meta->frame_offset = frame_off;
			return 1;
		}
	}

	/* Path B: Raw (non-equalized) QPSK across all 4 phase rotations.
	 * When ZC channel estimates are already strong (norm >= 0.35), skip expensive iterative Turbo
	 * on raw symbols (reduces both CPU and multi-trial CRC-16 false-positive rate). */
	int raw_iters = (norm600 >= 0.35 && norm147 >= 0.35) ? 0 : o->turbo_iters;

	for (int rot = 0; rot < 4; rot++) {
		demap_descramble(o->raw_syms, o->gold, rot, llr);
		if (did_turbo_decode_ex(o->turbo_ws, llr, raw_iters, raw91,
					&used_turbo, &iters, &crc24a_ok) &&
		    did_duml_parse(raw91, DID_PAYLOAD_BYTES, pkt) == 0) {
			meta->cfo_hz += total_cfo;
			meta->zc_snr_db = zc_snr_db;
			meta->n_symbols = n_syms;
			meta->used_turbo = used_turbo;
			meta->turbo_iters = iters;
			meta->crc24a_ok = crc24a_ok;
			meta->phase_rot = rot;
			meta->frame_offset = frame_off;
			return 1;
		}
	}
	/* ZC600 + ZC147 synchronized cleanly, but Turbo/DUML CRC validation failed. */
	return -1;
}
