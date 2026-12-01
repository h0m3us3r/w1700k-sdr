// SPDX-License-Identifier: MIT
/* On-demand cascaded DDC + selective channel filter for ESB (esb.h).
 *
 * Extracts any nRF24 channel (0..125, 2400..2525 MHz) from the wideband capture ring:
 *   160 Msps -> fused 1-shift Q15 NCO + 15-tap CIC-2 (/8) -> 20 Msps -> Q15 32-tap 5:2 polyphase FIR -> 8.0 Msps
 *    80 Msps -> 3 half-band stages (/8)                   -> 10 Msps -> 5:4 polyphase FIR             -> 8.0 Msps
 *    40 Msps -> 2 half-band stages (/4)                   -> 10 Msps -> 5:4 polyphase FIR             -> 8.0 Msps
 *
 * Zero per-burst mallocs, ARM64 NEON vectorization, dual-channel shared-pass extraction at 160 Msps,
 * >24 dB rejection at +-2 MHz (>77 dB at +-2.5 MHz), and exact integer samples/symbol (4, 8, 32).
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "ddc_taps.h"
#include "esb.h"

#define STAGES_MAX 4			/* up to 3 HB stages @ 80 Msps, 2 HB stages @ 160/40 Msps */
#define NCO_MAX 1600			/* exact 100 kHz grid at 160 Msps (including 2462.5 MHz) */
#define SIDE_MAX DDC_HB_WIDE_SIDE
#define LEAD_SAMPLES 256
#define WAIT_US 50000
#define WAIT_STEP_US 100
#define MID_FS 10000000.0		/* 10.0 Msps intermediate stream */

/* Exact 5:4 polyphase resampler (10.0 Msps -> 8.0 Msps, step = 1.25 = 5/4):
 * Only 4 phases (0.00, 0.25, 0.50, 0.75), 24 taps per phase -> sharp ~1.4 MHz channel filter! */
#define RESAMP_PHASES 4
#define RESAMP_TAPS 24
#define RESAMP_HALF (RESAMP_TAPS / 2)

#define FIR20_TAPS 32
#define FIR20_PHASES 2

struct stage {
	const float *side;
	int n_side, taps;
	float *ev_re, *ev_im, *od_re, *od_im;
};

struct nco_cached {
	int nco_n, need_dc;
	float *re, *im;
	int16_t *re16, *im16;
};

struct esb_ddc {
	const struct esb_ring_view *v;
	double fs, lo_hz;
	int use_cic8;			/* 1 at 160 Msps: fused 1-shift NCO + CIC-2 (/8) -> 20 Msps -> 5:2 Q15 FIR -> 8 Msps */
	int need_dc;			/* 1 only when channel is within +-2.5 MHz of LO (ch 60..65) */
	int n_stages, decim, delay;
	struct stage st[STAGES_MAX];
	int16_t fir20[FIR20_PHASES][FIR20_TAPS];	/* 32-tap Q15 20->8 Msps (5:2) polyphase channel filter */
	int16_t *c8_re[2], *c8_im[2];	/* 20 Msps split int16 buffers (2 slots for dual-channel batching) */
	int c8_cap;
	struct nco_cached *nco_cache[ESB_NCHAN];
	const float *nco_re, *nco_im;
	const int16_t *nco_re16, *nco_im16;
	int nco_n, last_ch;
	float *tmp_re, *tmp_im;
	float *mid_re, *mid_im;
	int mid_cap;
	float resamp[RESAMP_PHASES][RESAMP_TAPS];
	_Atomic int lapped;
	_Atomic int64_t converted;
};

static double bessel_i0(double x)
{
	double sum = 1.0, term = 1.0;
	double half = 0.5 * x;

	for (int k = 1; k <= 20; k++) {
		double r = half / (double)k;

		term *= r * r;
		sum += term;
	}
	return sum;
}

static void build_fir20(int16_t fir[FIR20_PHASES][FIR20_TAPS], double cutoff_hz, double beta)
{
	const double fs20 = 20000000.0;
	const double fc = cutoff_hz / fs20;
	const double inv_i0 = 1.0 / bessel_i0(beta);
	const int half = FIR20_TAPS / 2;

	for (int ph = 0; ph < FIR20_PHASES; ph++) {
		double frac = 0.5 * (double)ph;
		double h[FIR20_TAPS];
		double sum = 0.0;

		for (int i = 0; i < FIR20_TAPS; i++) {
			double x = (double)(i - (half - 1)) - frac;
			double r = x / (double)half;
			double arg = 1.0 - r * r;
			double win = (fabs(r) <= 1.0)
					 ? (bessel_i0(beta * sqrt(arg > 0.0 ? arg : 0.0)) * inv_i0)
					 : 0.0;
			double sinc = fabs(x) < 1e-9 ? 2.0 * fc
						     : sin(6.283185307179586 * fc * x) / (3.141592653589793 * x);

			h[i] = sinc * win;
			sum += h[i];
		}
		for (int i = 0; i < FIR20_TAPS; i++)
			fir[ph][i] = (int16_t)lrint((h[i] / sum) * 32767.0);
	}
}

static int64_t gcd64(int64_t a, int64_t b)
{
	while (b) {
		int64_t t = a % b;

		a = b;
		b = t;
	}
	return a < 0 ? -a : a;
}

static void build_resamp_bank(float bank[RESAMP_PHASES][RESAMP_TAPS], double cutoff_hz)
{
	const double fc = cutoff_hz / MID_FS;

	for (int p = 0; p < RESAMP_PHASES; p++) {
		double frac = (double)p / (double)RESAMP_PHASES;
		double sum = 0.0;

		for (int k = 0; k < RESAMP_TAPS; k++) {
			double x = (double)(k - RESAMP_HALF + 1) - frac;
			double u = (x + (double)RESAMP_HALF) / (double)RESAMP_TAPS;
			double win = (u >= 0.0 && u <= 1.0)
					 ? (0.35875 - 0.48829 * cos(6.283185307179586 * u) +
					    0.14128 * cos(12.566370614359172 * u) -
					    0.01168 * cos(18.84955592153876 * u))
					 : 0.0;
			double sinc = fabs(x) < 1e-9 ? 2.0 * fc
						     : sin(6.283185307179586 * fc * x) / (3.141592653589793 * x);
			double tap = sinc * win;

			bank[p][k] = (float)tap;
			sum += tap;
		}
		if (fabs(sum) > 1e-9) {
			for (int k = 0; k < RESAMP_TAPS; k++)
				bank[p][k] = (float)(bank[p][k] / sum);
		}
	}
}

void esb_ddc_free(struct esb_ddc *d)
{
	if (!d)
		return;
	for (int i = 0; i < STAGES_MAX; i++) {
		free(d->st[i].ev_re);
		free(d->st[i].ev_im);
		free(d->st[i].od_re);
		free(d->st[i].od_im);
	}
	for (int i = 0; i < ESB_NCHAN; i++) {
		if (d->nco_cache[i]) {
			free(d->nco_cache[i]->re);
			free(d->nco_cache[i]->im);
			free(d->nco_cache[i]->re16);
			free(d->nco_cache[i]->im16);
			free(d->nco_cache[i]);
		}
	}
	for (int i = 0; i < 2; i++) {
		free(d->c8_re[i]);
		free(d->c8_im[i]);
	}
	free(d->tmp_re);
	free(d->tmp_im);
	free(d->mid_re);
	free(d->mid_im);
	free(d);
}

struct esb_ddc *esb_ddc_new(const struct esb_ring_view *v, double fs, double lo_hz)
{
	struct esb_ddc *d = calloc(1, sizeof(*d));
	int ok = 1, scale = 1;

	if (!d)
		return NULL;
	d->v = v;
	d->fs = fs;
	d->lo_hz = lo_hz;
	d->last_ch = -1;
	d->decim = (int)lrint(fs / MID_FS);
	if (d->decim == 16) {
		/* Direct 160 -> 20.0 Msps (exact 8-lane NEON CIC-2 /8) -> 8.0 Msps (32-tap Q15 5:2 FIR).
		 * Zero stack-buffer copy, zero unaligned /10 loads, >77 dB rejection at +-2.5 MHz. */
		d->use_cic8 = 1;
		d->decim = 20;
		d->n_stages = 0;
		d->c8_cap = 220000;	/* > 10.5 ms @ 20 Msps (no reallocs under normal 10 ms cap) */
		for (int i = 0; i < 2; i++) {
			d->c8_re[i] = malloc((size_t)d->c8_cap * sizeof(int16_t));
			d->c8_im[i] = malloc((size_t)d->c8_cap * sizeof(int16_t));
			ok &= d->c8_re[i] && d->c8_im[i];
		}
		build_fir20(d->fir20, 1280000.0, 6.0);
	} else if (d->decim == 8) {
		d->n_stages = 3;
	} else if (d->decim == 4) {
		d->n_stages = 2;
	} else {
		free(d);
		return NULL;
	}
	for (int i = 0; i < d->n_stages; i++) {
		struct stage *s = &d->st[i];
		int from_last = d->n_stages - 1 - i;
		size_t room = (size_t)(2 * SIDE_MAX + ESB_SLICE_SAMPLES / 2) * sizeof(float);

		/* Passband is <= 1.4 MHz out of 20 Msps (0.070) at final stage: ddc_hb_wide
		 * (15 taps, flat to 2.8 MHz, -63.3 dB stopband from 7.2 MHz) is 3x faster than
		 * 47-tap sharp with identical selectivity after the 1.4 MHz polyphase filter. */
		s->side = from_last == 0 ? ddc_hb_wide : ddc_hb_first;
		s->n_side = from_last == 0 ? DDC_HB_WIDE_SIDE : DDC_HB_FIRST_SIDE;
		s->taps = 4 * s->n_side - 1;
		s->ev_re = malloc(room);
		s->ev_im = malloc(room);
		s->od_re = malloc(room);
		s->od_im = malloc(room);
		ok &= s->ev_re && s->ev_im && s->od_re && s->od_im;
		d->delay += scale * (s->taps - 1) / 2;
		scale *= 2;
	}
	d->tmp_re = malloc(ESB_SLICE_SAMPLES * sizeof(float));
	d->tmp_im = malloc(ESB_SLICE_SAMPLES * sizeof(float));
	d->mid_cap = 32768;
	d->mid_re = malloc((size_t)d->mid_cap * sizeof(float));
	d->mid_im = malloc((size_t)d->mid_cap * sizeof(float));
	if (!ok || !d->tmp_re || !d->tmp_im || !d->mid_re || !d->mid_im) {
		esb_ddc_free(d);
		return NULL;
	}
	/* 1.32 MHz passband cleanly passes 2 Mbps GFSK (±320 kHz + CFO) while rejecting ±2 MHz neighbors. */
	build_resamp_bank(d->resamp, 1320000.0);
	return d;
}

static void reset_stages(struct esb_ddc *d)
{
	for (int i = 0; i < d->n_stages; i++) {
		struct stage *s = &d->st[i];

		memset(s->ev_re, 0, (size_t)(2 * s->n_side) * sizeof(float));
		memset(s->ev_im, 0, (size_t)(2 * s->n_side) * sizeof(float));
		memset(s->od_re, 0, (size_t)(2 * s->n_side) * sizeof(float));
		memset(s->od_im, 0, (size_t)(2 * s->n_side) * sizeof(float));
	}
}

static void pairs(const float *restrict in, int m, float *restrict ev, float *restrict od)
{
	int k = 0;
#if defined(__ARM_NEON)
	for (; k + 4 <= m; k += 4) {
		float32x4x2_t v = vld2q_f32(in + 2 * k);

		vst1q_f32(ev + k, v.val[0]);
		vst1q_f32(od + k, v.val[1]);
	}
#endif
	for (; k < m; k++) {
		ev[k] = in[2 * k];
		od[k] = in[2 * k + 1];
	}
}

static void halve_rail(float *restrict ev, float *restrict od, const float *side, int ns, int m, float *restrict out)
{
	int k = 0;
#if defined(__ARM_NEON)
	const float32x4_t v_half = vdupq_n_f32(0.5f);

	for (; k + 4 <= m; k += 4) {
		float32x4_t sum = vmulq_f32(v_half, vld1q_f32(od + k));

		for (int j = 0; j < ns; j++) {
			float32x4_t a = vld1q_f32(ev + k + ns - 1 - j);
			float32x4_t b = vld1q_f32(ev + k + ns + j);

			sum = vmlaq_n_f32(sum, vaddq_f32(a, b), side[j]);
		}
		vst1q_f32(out + k, sum);
	}
#endif
	for (; k < m; k++) {
		float sum = 0.5f * od[k];

		for (int j = 0; j < ns; j++)
			sum += side[j] * (ev[k + ns - 1 - j] + ev[k + ns + j]);
		out[k] = sum;
	}
	memmove(ev, ev + m, (size_t)(2 * ns - 1) * sizeof(float));
	memmove(od, od + m, (size_t)ns * sizeof(float));
}

static void halve(struct stage *s, int m, float *out_re, float *out_im)
{
	halve_rail(s->ev_re, s->od_re, s->side, s->n_side, m, out_re);
	halve_rail(s->ev_im, s->od_im, s->side, s->n_side, m, out_im);
}

static int prepare_nco(struct esb_ddc *d, int channel)
{
	if (d->last_ch == channel && d->nco_re)
		return 1;
	struct nco_cached *c = d->nco_cache[channel];

	if (!c) {
		int64_t hz = (int64_t)llround(esb_channel_hz(channel) - d->lo_hz);
		int64_t rate = (int64_t)llround(d->fs);
		int64_t period = rate / gcd64(hz ? hz : rate, rate);
		int nco_n = period <= NCO_MAX ? (int)period : NCO_MAX;
		size_t len = (size_t)(nco_n + ESB_SLICE_SAMPLES);

		c = calloc(1, sizeof(*c));
		if (!c)
			return 0;
		c->nco_n = nco_n;
		c->need_dc = llabs(hz) < 2500000ll;
		c->re = malloc(len * sizeof(float));
		c->im = malloc(len * sizeof(float));
		c->re16 = malloc(len * sizeof(int16_t));
		c->im16 = malloc(len * sizeof(int16_t));
		if (!c->re || !c->im || !c->re16 || !c->im16) {
			free(c->re);
			free(c->im);
			free(c->re16);
			free(c->im16);
			free(c);
			return 0;
		}
		double step = -6.28318530717958647692 * (double)hz / (double)rate;
		double sr = cos(step), si = sin(step);
		double cr = 1.0, ci = 0.0;

		for (int n = 0; n < nco_n; n++) {
			if ((n & 63) == 0 && n > 0) {
				double a = -6.28318530717958647692 * (double)((hz * (int64_t)n) % rate) / (double)rate;

				cr = cos(a);
				ci = sin(a);
			}
			c->re[n] = (float)cr;
			c->im[n] = (float)ci;
			c->re16[n] = (int16_t)lrint(cr * 32767.0);
			c->im16[n] = (int16_t)lrint(ci * 32767.0);
			double nr = cr * sr - ci * si;
			double ni = cr * si + ci * sr;

			cr = nr;
			ci = ni;
		}
		for (int n = nco_n; n < nco_n + ESB_SLICE_SAMPLES; n++) {
			c->re[n] = c->re[n - nco_n];
			c->im[n] = c->im[n - nco_n];
			c->re16[n] = c->re16[n - nco_n];
			c->im16[n] = c->im16[n - nco_n];
		}
		d->nco_cache[channel] = c;
	}
	d->nco_re = c->re;
	d->nco_im = c->im;
	d->nco_re16 = c->re16;
	d->nco_im16 = c->im16;
	d->nco_n = c->nco_n;
	d->need_dc = c->need_dc;
	d->last_ch = channel;
	return 1;
}

static int ensure_c8_cap(struct esb_ddc *d, int need)
{
	if (need <= d->c8_cap)
		return 1;
	for (int s = 0; s < 2; s++) {
		int16_t *nr = realloc(d->c8_re[s], (size_t)need * sizeof(int16_t));
		int16_t *ni = realloc(d->c8_im[s], (size_t)need * sizeof(int16_t));

		if (nr)
			d->c8_re[s] = nr;
		if (ni)
			d->c8_im[s] = ni;
		if (!nr || !ni)
			return 0;
	}
	d->c8_cap = need;
	return 1;
}

static inline int16_t clamp_s16(int32_t v)
{
	if (v > 32767)
		return 32767;
	if (v < -32768)
		return -32768;
	return (int16_t)v;
}

/* Fused 1-shift Q15 NCO + 15-tap CIC-2 (/8) over n (multiple of 8) 160 Msps input samples.
 * Output k is centered symmetrically at input sample 8*k (exact 20.0 Msps, 1.0x ADC scale). */
static int cic8_chunk_single(const uint32_t *restrict x, int n,
			     const int16_t *restrict c16, const int16_t *restrict s16,
			     int do_dc, float dc_i, float dc_q,
			     int32_t *wprev_r, int32_t *wprev_i,
			     int16_t *restrict dst_r, int16_t *restrict dst_i)
{
	int out_n = 0;
	int i = 0;
#if defined(__ARM_NEON)
	static const int16_t w03_a[4] = { 0, 1, 2, 3 };
	static const int16_t w47_a[4] = { 4, 5, 6, 7 };
	const int16x4_t w03 = vld1_s16(w03_a);
	const int16x4_t w47 = vld1_s16(w47_a);
	const int16x8_t v_dci4 = vdupq_n_s16(do_dc ? clamp_s16((int32_t)lrintf(dc_i * 4.0f)) : 0);
	const int16x8_t v_dcq4 = vdupq_n_s16(do_dc ? clamp_s16((int32_t)lrintf(dc_q * 4.0f)) : 0);
	int32_t wp_arr[2] = { *wprev_r, *wprev_i };
	int32x2_t wprev = vld1_s32(wp_arr);

	for (; i + 32 <= n; i += 32) {
		int32x4_t y01, y23;

		__builtin_prefetch(x + i + 64, 0, 0);
		for (int half = 0; half < 2; half++) {
			int off = i + half * 16;
			int16x8x2_t raw0 = vld2q_s16((const int16_t *)(const void *)(x + off));
			int16x8x2_t raw1 = vld2q_s16((const int16_t *)(const void *)(x + off + 8));
			int16x8_t vq0 = vshlq_n_s16(raw0.val[0], 2), vi0 = vshlq_n_s16(raw0.val[1], 2);
			int16x8_t vq1 = vshlq_n_s16(raw1.val[0], 2), vi1 = vshlq_n_s16(raw1.val[1], 2);

			if (do_dc) {
				vq0 = vqsubq_s16(vq0, v_dcq4); vi0 = vqsubq_s16(vi0, v_dci4);
				vq1 = vqsubq_s16(vq1, v_dcq4); vi1 = vqsubq_s16(vi1, v_dci4);
			}
			int16x8_t cv0 = vld1q_s16(c16 + off), sv0 = vld1q_s16(s16 + off);
			int16x8_t cv1 = vld1q_s16(c16 + off + 8), sv1 = vld1q_s16(s16 + off + 8);
			int16x8_t mr0 = vhsubq_s16(vqdmulhq_s16(vi0, cv0), vqdmulhq_s16(vq0, sv0));
			int16x8_t mi0 = vhaddq_s16(vqdmulhq_s16(vi0, sv0), vqdmulhq_s16(vq0, cv0));
			int16x8_t mr1 = vhsubq_s16(vqdmulhq_s16(vi1, cv1), vqdmulhq_s16(vq1, sv1));
			int16x8_t mi1 = vhaddq_s16(vqdmulhq_s16(vi1, sv1), vqdmulhq_s16(vq1, cv1));
			int32x4_t sv = vpaddq_s32(vpaddq_s32(vpaddlq_s16(mr0), vpaddlq_s16(mi0)),
						  vpaddq_s32(vpaddlq_s16(mr1), vpaddlq_s16(mi1)));
			int32x4_t wr0 = vmlal_s16(vmull_s16(vget_low_s16(mr0), w03), vget_high_s16(mr0), w47);
			int32x4_t wi0 = vmlal_s16(vmull_s16(vget_low_s16(mi0), w03), vget_high_s16(mi0), w47);
			int32x4_t wr1 = vmlal_s16(vmull_s16(vget_low_s16(mr1), w03), vget_high_s16(mr1), w47);
			int32x4_t wi1 = vmlal_s16(vmull_s16(vget_low_s16(mi1), w03), vget_high_s16(mi1), w47);
			int32x4_t wv = vpaddq_s32(vpaddq_s32(wr0, wi0), vpaddq_s32(wr1, wi1));
			int32x4_t yv = vsubq_s32(vaddq_s32(vcombine_s32(wprev, vget_low_s32(wv)), vshlq_n_s32(sv, 3)), wv);

			wprev = vget_high_s32(wv);
			if (half == 0)
				y01 = yv;
			else
				y23 = yv;
		}
		int16x8_t comb = vcombine_s16(vqrshrn_n_s32(y01, 7), vqrshrn_n_s32(y23, 7));

		vst1_s16(dst_r + out_n, vget_low_s16(vuzp1q_s16(comb, comb)));
		vst1_s16(dst_i + out_n, vget_low_s16(vuzp2q_s16(comb, comb)));
		out_n += 4;
	}
	vst1_s32(wp_arr, wprev);
	*wprev_r = wp_arr[0];
	*wprev_i = wp_arr[1];
#endif
	int32_t wpr = *wprev_r, wpi = *wprev_i;
	const int32_t dci_s = do_dc ? (int32_t)lrintf(dc_i) : 0;
	const int32_t dcq_s = do_dc ? (int32_t)lrintf(dc_q) : 0;

	for (; i + 8 <= n; i += 8) {
		int32_t sr = 0, si = 0, wr = 0, wi = 0;

		for (int j = 0; j < 8; j++) {
			uint32_t word = x[i + j];
			int32_t vi = ((int32_t)(word << 2) >> 18) - dci_s;
			int32_t vq = ((int32_t)(word << 18) >> 18) - dcq_s;
			int32_t cv = c16[i + j], sv = s16[i + j];
			int32_t mr = (vi * cv - vq * sv) >> 14;
			int32_t mi = (vi * sv + vq * cv) >> 14;

			sr += mr; si += mi;
			wr += j * mr; wi += j * mi;
		}
		dst_r[out_n] = clamp_s16((wpr + 8 * sr - wr + 64) >> 7);
		dst_i[out_n] = clamp_s16((wpi + 8 * si - wi + 64) >> 7);
		wpr = wr; wpi = wi;
		out_n++;
	}
	*wprev_r = wpr;
	*wprev_i = wpi;
	return out_n;
}

/* Dual-channel fused 1-shift Q15 NCO + CIC-2 (/8): reads & unpacks 160 Msps IQ ONCE for 2 channels. */
static int cic8_chunk_dual(const uint32_t *restrict x, int n,
			   const int16_t *restrict c0, const int16_t *restrict s0, int do_dc0,
			   const int16_t *restrict c1, const int16_t *restrict s1, int do_dc1,
			   float dc_i, float dc_q,
			   int32_t *wp0_r, int32_t *wp0_i, int16_t *restrict dr0, int16_t *restrict di0,
			   int32_t *wp1_r, int32_t *wp1_i, int16_t *restrict dr1, int16_t *restrict di1)
{
	int out_n = 0;
	int i = 0;
#if defined(__ARM_NEON)
	static const int16_t w03_a[4] = { 0, 1, 2, 3 };
	static const int16_t w47_a[4] = { 4, 5, 6, 7 };
	const int16x4_t w03 = vld1_s16(w03_a);
	const int16x4_t w47 = vld1_s16(w47_a);
	const int16x8_t v_dci4 = vdupq_n_s16(clamp_s16((int32_t)lrintf(dc_i * 4.0f)));
	const int16x8_t v_dcq4 = vdupq_n_s16(clamp_s16((int32_t)lrintf(dc_q * 4.0f)));
	int32_t wp0a[2] = { *wp0_r, *wp0_i }, wp1a[2] = { *wp1_r, *wp1_i };
	int32x2_t wp0 = vld1_s32(wp0a), wp1 = vld1_s32(wp1a);

	for (; i + 32 <= n; i += 32) {
		int32x4_t a01, a23, b01, b23;

		__builtin_prefetch(x + i + 64, 0, 0);
		for (int half = 0; half < 2; half++) {
			int off = i + half * 16;
			int16x8x2_t raw0 = vld2q_s16((const int16_t *)(const void *)(x + off));
			int16x8x2_t raw1 = vld2q_s16((const int16_t *)(const void *)(x + off + 8));
			int16x8_t base_q0 = vshlq_n_s16(raw0.val[0], 2), base_i0 = vshlq_n_s16(raw0.val[1], 2);
			int16x8_t base_q1 = vshlq_n_s16(raw1.val[0], 2), base_i1 = vshlq_n_s16(raw1.val[1], 2);

			/* Channel 0 */
			{
				int16x8_t vq0 = do_dc0 ? vqsubq_s16(base_q0, v_dcq4) : base_q0;
				int16x8_t vi0 = do_dc0 ? vqsubq_s16(base_i0, v_dci4) : base_i0;
				int16x8_t vq1 = do_dc0 ? vqsubq_s16(base_q1, v_dcq4) : base_q1;
				int16x8_t vi1 = do_dc0 ? vqsubq_s16(base_i1, v_dci4) : base_i1;
				int16x8_t cv0 = vld1q_s16(c0 + off), sv0 = vld1q_s16(s0 + off);
				int16x8_t cv1 = vld1q_s16(c0 + off + 8), sv1 = vld1q_s16(s0 + off + 8);
				int16x8_t mr0 = vhsubq_s16(vqdmulhq_s16(vi0, cv0), vqdmulhq_s16(vq0, sv0));
				int16x8_t mi0 = vhaddq_s16(vqdmulhq_s16(vi0, sv0), vqdmulhq_s16(vq0, cv0));
				int16x8_t mr1 = vhsubq_s16(vqdmulhq_s16(vi1, cv1), vqdmulhq_s16(vq1, sv1));
				int16x8_t mi1 = vhaddq_s16(vqdmulhq_s16(vi1, sv1), vqdmulhq_s16(vq1, cv1));
				int32x4_t sv = vpaddq_s32(vpaddq_s32(vpaddlq_s16(mr0), vpaddlq_s16(mi0)),
							  vpaddq_s32(vpaddlq_s16(mr1), vpaddlq_s16(mi1)));
				int32x4_t wr0 = vmlal_s16(vmull_s16(vget_low_s16(mr0), w03), vget_high_s16(mr0), w47);
				int32x4_t wi0 = vmlal_s16(vmull_s16(vget_low_s16(mi0), w03), vget_high_s16(mi0), w47);
				int32x4_t wr1 = vmlal_s16(vmull_s16(vget_low_s16(mr1), w03), vget_high_s16(mr1), w47);
				int32x4_t wi1 = vmlal_s16(vmull_s16(vget_low_s16(mi1), w03), vget_high_s16(mi1), w47);
				int32x4_t wv = vpaddq_s32(vpaddq_s32(wr0, wi0), vpaddq_s32(wr1, wi1));
				int32x4_t yv = vsubq_s32(vaddq_s32(vcombine_s32(wp0, vget_low_s32(wv)), vshlq_n_s32(sv, 3)), wv);

				wp0 = vget_high_s32(wv);
				if (half == 0)
					a01 = yv;
				else
					a23 = yv;
			}
			/* Channel 1 */
			{
				int16x8_t vq0 = do_dc1 ? vqsubq_s16(base_q0, v_dcq4) : base_q0;
				int16x8_t vi0 = do_dc1 ? vqsubq_s16(base_i0, v_dci4) : base_i0;
				int16x8_t vq1 = do_dc1 ? vqsubq_s16(base_q1, v_dcq4) : base_q1;
				int16x8_t vi1 = do_dc1 ? vqsubq_s16(base_i1, v_dci4) : base_i1;
				int16x8_t cv0 = vld1q_s16(c1 + off), sv0 = vld1q_s16(s1 + off);
				int16x8_t cv1 = vld1q_s16(c1 + off + 8), sv1 = vld1q_s16(s1 + off + 8);
				int16x8_t mr0 = vhsubq_s16(vqdmulhq_s16(vi0, cv0), vqdmulhq_s16(vq0, sv0));
				int16x8_t mi0 = vhaddq_s16(vqdmulhq_s16(vi0, sv0), vqdmulhq_s16(vq0, cv0));
				int16x8_t mr1 = vhsubq_s16(vqdmulhq_s16(vi1, cv1), vqdmulhq_s16(vq1, sv1));
				int16x8_t mi1 = vhaddq_s16(vqdmulhq_s16(vi1, sv1), vqdmulhq_s16(vq1, cv1));
				int32x4_t sv = vpaddq_s32(vpaddq_s32(vpaddlq_s16(mr0), vpaddlq_s16(mi0)),
							  vpaddq_s32(vpaddlq_s16(mr1), vpaddlq_s16(mi1)));
				int32x4_t wr0 = vmlal_s16(vmull_s16(vget_low_s16(mr0), w03), vget_high_s16(mr0), w47);
				int32x4_t wi0 = vmlal_s16(vmull_s16(vget_low_s16(mi0), w03), vget_high_s16(mi0), w47);
				int32x4_t wr1 = vmlal_s16(vmull_s16(vget_low_s16(mr1), w03), vget_high_s16(mr1), w47);
				int32x4_t wi1 = vmlal_s16(vmull_s16(vget_low_s16(mi1), w03), vget_high_s16(mi1), w47);
				int32x4_t wv = vpaddq_s32(vpaddq_s32(wr0, wi0), vpaddq_s32(wr1, wi1));
				int32x4_t yv = vsubq_s32(vaddq_s32(vcombine_s32(wp1, vget_low_s32(wv)), vshlq_n_s32(sv, 3)), wv);

				wp1 = vget_high_s32(wv);
				if (half == 0)
					b01 = yv;
				else
					b23 = yv;
			}
		}
		int16x8_t ca = vcombine_s16(vqrshrn_n_s32(a01, 7), vqrshrn_n_s32(a23, 7));
		int16x8_t cb = vcombine_s16(vqrshrn_n_s32(b01, 7), vqrshrn_n_s32(b23, 7));

		vst1_s16(dr0 + out_n, vget_low_s16(vuzp1q_s16(ca, ca)));
		vst1_s16(di0 + out_n, vget_low_s16(vuzp2q_s16(ca, ca)));
		vst1_s16(dr1 + out_n, vget_low_s16(vuzp1q_s16(cb, cb)));
		vst1_s16(di1 + out_n, vget_low_s16(vuzp2q_s16(cb, cb)));
		out_n += 4;
	}
	vst1_s32(wp0a, wp0); *wp0_r = wp0a[0]; *wp0_i = wp0a[1];
	vst1_s32(wp1a, wp1); *wp1_r = wp1a[0]; *wp1_i = wp1a[1];
#endif
	if (i < n) {
		int r0 = cic8_chunk_single(x + i, n - i, c0 + i, s0 + i, do_dc0, dc_i, dc_q,
					   wp0_r, wp0_i, dr0 + out_n, di0 + out_n);
		(void)cic8_chunk_single(x + i, n - i, c1 + i, s1 + i, do_dc1, dc_i, dc_q,
					wp1_r, wp1_i, dr1 + out_n, di1 + out_n);
		out_n += r0;
	}
	return out_n;
}

/* 32-tap Q15 5:2 polyphase channel-select FIR (20.0 Msps -> exact 8.0 Msps).
 * Output 2*k is centered at in_20[5*k + 15] = in_first + 40*k + 120.
 * Output 2*k+1 is centered at in_20[5*k + 17.5] = in_first + 40*k + 140. */
static int fir20_to_8(const int16_t fir[FIR20_PHASES][FIR20_TAPS],
		      const int16_t *restrict re, const int16_t *restrict im, int c8_n,
		      int64_t in_first, int64_t first,
		      cf *out, int max_out, int64_t *out_start_sample)
{
	const int center = FIR20_TAPS / 2 - 1;	/* 15 for 32-tap */

	if (c8_n < FIR20_TAPS + 8)
		return 0;
	int k_start = (int)((first - in_first - center * 8 + 20) / 40);
	int k_end = (c8_n - (FIR20_TAPS + 2)) / 5 + 1;

	if (k_start < 1)
		k_start = 1;
	if (k_start >= k_end)
		return 0;
	if (out_start_sample)
		*out_start_sample = in_first + (int64_t)(5 * k_start + center) * 8;

	int out_n = 0;
	int k = k_start;
	const float inv_q15 = 1.0f / 32767.0f;

#if defined(__ARM_NEON)
	float *out_f = (float *)(void *)out;
	const float32x4_t v_sc = vdupq_n_f32(inv_q15);
	const int16x8_t h00 = vld1q_s16(fir[0]), h01 = vld1q_s16(fir[0] + 8);
	const int16x8_t h02 = vld1q_s16(fir[0] + 16), h03 = vld1q_s16(fir[0] + 24);
	const int16x8_t h10 = vld1q_s16(fir[1]), h11 = vld1q_s16(fir[1] + 8);
	const int16x8_t h12 = vld1q_s16(fir[1] + 16), h13 = vld1q_s16(fir[1] + 24);

	for (; k < k_end && out_n + 2 <= max_out; k++) {
		int i0 = k * 5;
		int i1 = i0 + 2;
		const int16_t *r0 = re + i0, *q0 = im + i0;
		const int16_t *r1 = re + i1, *q1 = im + i1;
		int16x8_t x0, x1, x2, x3;

		x0 = vld1q_s16(r0); x1 = vld1q_s16(r0 + 8); x2 = vld1q_s16(r0 + 16); x3 = vld1q_s16(r0 + 24);
		int32x4_t ar0 = vmlal_s16(vmull_s16(vget_low_s16(x0), vget_low_s16(h00)), vget_high_s16(x0), vget_high_s16(h00));
		ar0 = vmlal_s16(ar0, vget_low_s16(x1), vget_low_s16(h01));
		ar0 = vmlal_s16(ar0, vget_high_s16(x1), vget_high_s16(h01));
		ar0 = vmlal_s16(ar0, vget_low_s16(x2), vget_low_s16(h02));
		ar0 = vmlal_s16(ar0, vget_high_s16(x2), vget_high_s16(h02));
		ar0 = vmlal_s16(ar0, vget_low_s16(x3), vget_low_s16(h03));
		ar0 = vmlal_s16(ar0, vget_high_s16(x3), vget_high_s16(h03));

		x0 = vld1q_s16(q0); x1 = vld1q_s16(q0 + 8); x2 = vld1q_s16(q0 + 16); x3 = vld1q_s16(q0 + 24);
		int32x4_t ai0 = vmlal_s16(vmull_s16(vget_low_s16(x0), vget_low_s16(h00)), vget_high_s16(x0), vget_high_s16(h00));
		ai0 = vmlal_s16(ai0, vget_low_s16(x1), vget_low_s16(h01));
		ai0 = vmlal_s16(ai0, vget_high_s16(x1), vget_high_s16(h01));
		ai0 = vmlal_s16(ai0, vget_low_s16(x2), vget_low_s16(h02));
		ai0 = vmlal_s16(ai0, vget_high_s16(x2), vget_high_s16(h02));
		ai0 = vmlal_s16(ai0, vget_low_s16(x3), vget_low_s16(h03));
		ai0 = vmlal_s16(ai0, vget_high_s16(x3), vget_high_s16(h03));

		x0 = vld1q_s16(r1); x1 = vld1q_s16(r1 + 8); x2 = vld1q_s16(r1 + 16); x3 = vld1q_s16(r1 + 24);
		int32x4_t ar1 = vmlal_s16(vmull_s16(vget_low_s16(x0), vget_low_s16(h10)), vget_high_s16(x0), vget_high_s16(h10));
		ar1 = vmlal_s16(ar1, vget_low_s16(x1), vget_low_s16(h11));
		ar1 = vmlal_s16(ar1, vget_high_s16(x1), vget_high_s16(h11));
		ar1 = vmlal_s16(ar1, vget_low_s16(x2), vget_low_s16(h12));
		ar1 = vmlal_s16(ar1, vget_high_s16(x2), vget_high_s16(h12));
		ar1 = vmlal_s16(ar1, vget_low_s16(x3), vget_low_s16(h13));
		ar1 = vmlal_s16(ar1, vget_high_s16(x3), vget_high_s16(h13));

		x0 = vld1q_s16(q1); x1 = vld1q_s16(q1 + 8); x2 = vld1q_s16(q1 + 16); x3 = vld1q_s16(q1 + 24);
		int32x4_t ai1 = vmlal_s16(vmull_s16(vget_low_s16(x0), vget_low_s16(h10)), vget_high_s16(x0), vget_high_s16(h10));
		ai1 = vmlal_s16(ai1, vget_low_s16(x1), vget_low_s16(h11));
		ai1 = vmlal_s16(ai1, vget_high_s16(x1), vget_high_s16(h11));
		ai1 = vmlal_s16(ai1, vget_low_s16(x2), vget_low_s16(h12));
		ai1 = vmlal_s16(ai1, vget_high_s16(x2), vget_high_s16(h12));
		ai1 = vmlal_s16(ai1, vget_low_s16(x3), vget_low_s16(h13));
		ai1 = vmlal_s16(ai1, vget_high_s16(x3), vget_high_s16(h13));

		int32x4_t o = vpaddq_s32(vpaddq_s32(ar0, ai0), vpaddq_s32(ar1, ai1));

		vst1q_f32(out_f + 2 * out_n, vmulq_f32(vcvtq_f32_s32(o), v_sc));
		out_n += 2;
	}
#endif
	for (; k < k_end && out_n < max_out; k++) {
		int i0 = k * 5;
		int i1 = i0 + 2;
		int32_t sr0 = 0, si0 = 0;

		for (int m = 0; m < FIR20_TAPS; m++) {
			int32_t h = fir[0][m];

			sr0 += h * re[i0 + m];
			si0 += h * im[i0 + m];
		}
		out[out_n++] = (float)sr0 * inv_q15 + I * ((float)si0 * inv_q15);
		if (out_n >= max_out)
			break;
		int32_t sr1 = 0, si1 = 0;

		for (int m = 0; m < FIR20_TAPS; m++) {
			int32_t h = fir[1][m];

			sr1 += h * re[i1 + m];
			si1 += h * im[i1 + m];
		}
		out[out_n++] = (float)sr1 * inv_q15 + I * ((float)si1 * inv_q15);
	}
	return out_n;
}

static int extract_cic8(struct esb_ddc *d, int64_t first, int64_t last, float dc_i, float dc_q,
			cf *out, int max_out, int64_t *out_start_sample)
{
	int64_t in_first = (first > 240 ? first - 240 : 0) & ~7ll;
	int64_t in_last = (last + 280 + 7) & ~7ll;
	int need = (int)((in_last - in_first) >> 3) + 16;

	if (!ensure_c8_cap(d, need))
		return 0;

	int16_t *dst_r = d->c8_re[0], *dst_i = d->c8_im[0];
	int c8_n = 0;
	int32_t wprev_r = 0, wprev_i = 0;
	int64_t in_pos = in_first;

	while (in_pos < in_last) {
		uint64_t seq = (uint64_t)(in_pos / ESB_SLICE_SAMPLES);
		int at = (int)(in_pos % ESB_SLICE_SAMPLES);
		int n = ESB_SLICE_SAMPLES - at;
		const uint32_t *w = esb_ring_slice(d->v, seq);

		for (int waited = 0; !w && !d->v->final && seq >= esb_ring_completed(d->v) && waited < WAIT_US;
		     waited += WAIT_STEP_US) {
			const struct timespec nap = { 0, WAIT_STEP_US * 1000L };

			nanosleep(&nap, NULL);
			w = esb_ring_slice(d->v, seq);
		}
		if (!w) {
			atomic_store_explicit(&d->lapped, seq < esb_ring_completed(d->v), memory_order_relaxed);
			break;
		}
		if (n > in_last - in_pos)
			n = (int)(in_last - in_pos);
		n &= ~7;
		if (n <= 0)
			break;

		const int16_t *c16 = d->nco_re16 + (in_pos % d->nco_n);
		const int16_t *s16 = d->nco_im16 + (in_pos % d->nco_n);

		c8_n += cic8_chunk_single(w + at, n, c16, s16, d->need_dc, dc_i, dc_q,
					  &wprev_r, &wprev_i, dst_r + c8_n, dst_i + c8_n);
		if (!esb_ring_slice(d->v, seq)) {
			atomic_store_explicit(&d->lapped, 1, memory_order_relaxed);
			break;
		}
		in_pos += n;
		atomic_fetch_add_explicit(&d->converted, (int64_t)n, memory_order_relaxed);
	}
	return fir20_to_8(d->fir20, dst_r, dst_i, c8_n, in_first, first, out, max_out, out_start_sample);
}

void esb_ddc_extract2(struct esb_ddc *d,
		      int ch0, int64_t first0, int64_t last0, cf *out0, int max_out0,
		      int64_t *out_start0, int *n_out0,
		      int ch1, int64_t first1, int64_t last1, cf *out1, int max_out1,
		      int64_t *out_start1, int *n_out1,
		      float dc_i, float dc_q)
{
	*n_out0 = 0;
	*n_out1 = 0;
	if (!d || !d->use_cic8 || ch0 < 0 || ch0 >= ESB_NCHAN || ch1 < 0 || ch1 >= ESB_NCHAN ||
	    max_out0 <= 0 || max_out1 <= 0 || last0 <= first0 || last1 <= first1) {
		*n_out0 = esb_ddc_extract(d, ch0, first0, last0, dc_i, dc_q, out0, max_out0, out_start0);
		*n_out1 = esb_ddc_extract(d, ch1, first1, last1, dc_i, dc_q, out1, max_out1, out_start1);
		return;
	}
	int64_t max_span = (int64_t)llround(0.01 * d->fs);

	if (last0 - first0 > max_span)
		last0 = first0 + max_span;
	if (last1 - first1 > max_span)
		last1 = first1 + max_span;

	int64_t f0 = (first0 > 240 ? first0 - 240 : 0) & ~7ll;
	int64_t l0 = (last0 + 280 + 7) & ~7ll;
	int64_t f1 = (first1 > 240 ? first1 - 240 : 0) & ~7ll;
	int64_t l1 = (last1 + 280 + 7) & ~7ll;
	int64_t ov_f = f0 > f1 ? f0 : f1;
	int64_t ov_l = l0 < l1 ? l0 : l1;

	if (ov_l <= ov_f || !prepare_nco(d, ch0) || !prepare_nco(d, ch1)) {
		*n_out0 = esb_ddc_extract(d, ch0, first0, last0, dc_i, dc_q, out0, max_out0, out_start0);
		*n_out1 = esb_ddc_extract(d, ch1, first1, last1, dc_i, dc_q, out1, max_out1, out_start1);
		return;
	}
	struct nco_cached *nc0 = d->nco_cache[ch0];
	struct nco_cached *nc1 = d->nco_cache[ch1];
	int need0 = (int)((l0 - f0) >> 3) + 16;
	int need1 = (int)((l1 - f1) >> 3) + 16;

	if (!ensure_c8_cap(d, need0 > need1 ? need0 : need1))
		return;

	atomic_store_explicit(&d->lapped, 0, memory_order_relaxed);
	int16_t *r0 = d->c8_re[0], *i0 = d->c8_im[0];
	int16_t *r1 = d->c8_re[1], *i1 = d->c8_im[1];
	int n0 = 0, n1 = 0;
	int32_t wp0r = 0, wp0i = 0, wp1r = 0, wp1i = 0;
	int64_t u_first = f0 < f1 ? f0 : f1;
	int64_t u_last = l0 > l1 ? l0 : l1;
	int64_t pos = u_first;

	while (pos < u_last) {
		uint64_t seq = (uint64_t)(pos / ESB_SLICE_SAMPLES);
		int at = (int)(pos % ESB_SLICE_SAMPLES);
		int n = ESB_SLICE_SAMPLES - at;
		const uint32_t *w = esb_ring_slice(d->v, seq);

		for (int waited = 0; !w && !d->v->final && seq >= esb_ring_completed(d->v) && waited < WAIT_US;
		     waited += WAIT_STEP_US) {
			const struct timespec nap = { 0, WAIT_STEP_US * 1000L };

			nanosleep(&nap, NULL);
			w = esb_ring_slice(d->v, seq);
		}
		if (!w) {
			atomic_store_explicit(&d->lapped, seq < esb_ring_completed(d->v), memory_order_relaxed);
			break;
		}
		if (n > u_last - pos)
			n = (int)(u_last - pos);
		n &= ~7;
		if (n <= 0)
			break;

		/* Partition slice [pos, pos+n) by active channel boundaries {f0, l0, f1, l1}. */
		int64_t cur = pos;
		int64_t end = pos + n;
		int64_t conv_add = 0;

		while (cur < end) {
			int a0 = (cur >= f0 && cur < l0);
			int a1 = (cur >= f1 && cur < l1);
			int64_t next = end;

			if (!a0 && f0 > cur && f0 < next) next = f0;
			if (a0 && l0 > cur && l0 < next) next = l0;
			if (!a1 && f1 > cur && f1 < next) next = f1;
			if (a1 && l1 > cur && l1 < next) next = l1;
			int seg = (int)(next - cur);
			const uint32_t *xp = w + (int)(cur - pos) + at;

			if (a0 && a1) {
				int got = cic8_chunk_dual(xp, seg,
							  nc0->re16 + (cur % nc0->nco_n), nc0->im16 + (cur % nc0->nco_n), nc0->need_dc,
							  nc1->re16 + (cur % nc1->nco_n), nc1->im16 + (cur % nc1->nco_n), nc1->need_dc,
							  dc_i, dc_q,
							  &wp0r, &wp0i, r0 + n0, i0 + n0,
							  &wp1r, &wp1i, r1 + n1, i1 + n1);
				n0 += got;
				n1 += got;
				conv_add += (int64_t)seg * 2;
			} else if (a0) {
				n0 += cic8_chunk_single(xp, seg,
							nc0->re16 + (cur % nc0->nco_n), nc0->im16 + (cur % nc0->nco_n), nc0->need_dc,
							dc_i, dc_q, &wp0r, &wp0i, r0 + n0, i0 + n0);
				conv_add += seg;
			} else if (a1) {
				n1 += cic8_chunk_single(xp, seg,
							nc1->re16 + (cur % nc1->nco_n), nc1->im16 + (cur % nc1->nco_n), nc1->need_dc,
							dc_i, dc_q, &wp1r, &wp1i, r1 + n1, i1 + n1);
				conv_add += seg;
			}
			cur = next;
		}
		if (!esb_ring_slice(d->v, seq)) {
			atomic_store_explicit(&d->lapped, 1, memory_order_relaxed);
			break;
		}
		pos = end;
		if (conv_add > 0)
			atomic_fetch_add_explicit(&d->converted, conv_add, memory_order_relaxed);
	}
	*n_out0 = fir20_to_8(d->fir20, r0, i0, n0, f0, first0, out0, max_out0, out_start0);
	*n_out1 = fir20_to_8(d->fir20, r1, i1, n1, f1, first1, out1, max_out1, out_start1);
}

int esb_ddc_lapped(const struct esb_ddc *d)
{
	return atomic_load_explicit(&d->lapped, memory_order_relaxed);
}

int64_t esb_ddc_converted(const struct esb_ddc *d)
{
	return atomic_load_explicit(&d->converted, memory_order_relaxed);
}

int esb_ddc_extract(struct esb_ddc *d, int channel, int64_t first, int64_t last, float dc_i, float dc_q,
		    cf *out, int max_out, int64_t *out_start_sample)
{
	int64_t in_first, in_pos, in_last;
	int mid_n = 0, out_n = 0;

	if (channel < 0 || channel >= ESB_NCHAN || max_out <= 0 || last <= first)
		return 0;
	{
		int64_t max_span = (int64_t)llround(0.01 * d->fs);	/* cap at 10 ms */

		if (last - first > max_span)
			last = first + max_span;
	}
	if (!prepare_nco(d, channel))
		return 0;
	atomic_store_explicit(&d->lapped, 0, memory_order_relaxed);
	if (d->use_cic8)
		return extract_cic8(d, first, last, dc_i, dc_q, out, max_out, out_start_sample);
	reset_stages(d);

	in_first = first > LEAD_SAMPLES ? first - LEAD_SAMPLES : 0;
	in_first -= in_first % d->decim;
	in_pos = in_first;
	in_last = last + d->delay + (int64_t)(RESAMP_TAPS * d->decim);
	in_last += (d->decim - (in_last % d->decim)) % d->decim;

	int64_t need_mid = (in_last - in_first) / d->decim + 64;

	if (need_mid > d->mid_cap) {
		float *nre = realloc(d->mid_re, (size_t)need_mid * sizeof(float));
		float *nim = realloc(d->mid_im, (size_t)need_mid * sizeof(float));

		if (!nre || !nim) {
			if (nre)
				d->mid_re = nre;
			if (nim)
				d->mid_im = nim;
			return 0;
		}
		d->mid_re = nre;
		d->mid_im = nim;
		d->mid_cap = (int)need_mid;
	}

	while (in_pos < in_last) {
		struct stage *s0 = &d->st[0];
		uint64_t seq = (uint64_t)(in_pos / ESB_SLICE_SAMPLES);
		int at = (int)(in_pos % ESB_SLICE_SAMPLES);
		int n = ESB_SLICE_SAMPLES - at;
		const uint32_t *w = esb_ring_slice(d->v, seq);

		for (int waited = 0; !w && !d->v->final && seq >= esb_ring_completed(d->v) && waited < WAIT_US;
		     waited += WAIT_STEP_US) {
			const struct timespec nap = { 0, WAIT_STEP_US * 1000L };

			nanosleep(&nap, NULL);
			w = esb_ring_slice(d->v, seq);
		}
		if (!w) {
			atomic_store_explicit(&d->lapped, seq < esb_ring_completed(d->v), memory_order_relaxed);
			break;
		}
		if (n > in_last - in_pos)
			n = (int)(in_last - in_pos);
		n -= n % d->decim;
		if (n <= 0)
			break;

		int m;

		{
			const uint32_t *restrict x = w + at;
			const float *restrict c = d->nco_re + (in_pos % d->nco_n);
			const float *restrict sn = d->nco_im + (in_pos % d->nco_n);
			float *restrict ev_re = s0->ev_re + 2 * s0->n_side - 1;
			float *restrict od_re = s0->od_re + s0->n_side;
			float *restrict ev_im = s0->ev_im + 2 * s0->n_side - 1;
			float *restrict od_im = s0->od_im + s0->n_side;
			int i = 0, k = 0;
#if defined(__ARM_NEON)
			const float32x4_t v_dci = vdupq_n_f32(dc_i);
			const float32x4_t v_dcq = vdupq_n_f32(dc_q);

			for (; i + 8 <= n; i += 8, k += 4) {
				int16x8x2_t raw = vld2q_s16((const int16_t *)(const void *)(x + i));
				int16x8_t q16 = vshrq_n_s16(vshlq_n_s16(raw.val[0], 2), 2);
				int16x8_t i16 = vshrq_n_s16(vshlq_n_s16(raw.val[1], 2), 2);
				float32x4_t vi0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(i16))), v_dci);
				float32x4_t vi1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(i16))), v_dci);
				float32x4_t vq0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(q16))), v_dcq);
				float32x4_t vq1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(q16))), v_dcq);
				float32x4_t c0 = vld1q_f32(c + i), s0v = vld1q_f32(sn + i);
				float32x4_t c1 = vld1q_f32(c + i + 4), s1v = vld1q_f32(sn + i + 4);
				float32x4_t mr0 = vfmsq_f32(vmulq_f32(vi0, c0), vq0, s0v);
				float32x4_t mi0 = vfmaq_f32(vmulq_f32(vi0, s0v), vq0, c0);
				float32x4_t mr1 = vfmsq_f32(vmulq_f32(vi1, c1), vq1, s1v);
				float32x4_t mi1 = vfmaq_f32(vmulq_f32(vi1, s1v), vq1, c1);

				vst1q_f32(ev_re + k, vuzp1q_f32(mr0, mr1));
				vst1q_f32(od_re + k, vuzp2q_f32(mr0, mr1));
				vst1q_f32(ev_im + k, vuzp1q_f32(mi0, mi1));
				vst1q_f32(od_im + k, vuzp2q_f32(mi0, mi1));
			}
#endif
			for (; i < n; i += 2, k++) {
				uint32_t w0 = x[i], w1 = x[i + 1];
				float vi0 = (float)((int32_t)(w0 << 2) >> 18) - dc_i;
				float vq0 = (float)((int32_t)(w0 << 18) >> 18) - dc_q;
				float vi1 = (float)((int32_t)(w1 << 2) >> 18) - dc_i;
				float vq1 = (float)((int32_t)(w1 << 18) >> 18) - dc_q;

				ev_re[k] = vi0 * c[i] - vq0 * sn[i];
				ev_im[k] = vi0 * sn[i] + vq0 * c[i];
				od_re[k] = vi1 * c[i + 1] - vq1 * sn[i + 1];
				od_im[k] = vi1 * sn[i + 1] + vq1 * c[i + 1];
			}
			m = n / 2;
		}

		if (!esb_ring_slice(d->v, seq)) {
			atomic_store_explicit(&d->lapped, 1, memory_order_relaxed);
			break;
		}
		in_pos += n;
		atomic_fetch_add_explicit(&d->converted, (int64_t)n, memory_order_relaxed);

		for (int i = 0; i < d->n_stages; i++, m /= 2) {
			struct stage *s = &d->st[i];
			struct stage *next = i + 1 < d->n_stages ? &d->st[i + 1] : NULL;

			if (!next) {
				halve(s, m, d->mid_re + mid_n, d->mid_im + mid_n);
				mid_n += m;
				break;
			}
			halve(s, m, d->tmp_re, d->tmp_im);
			pairs(d->tmp_re, m / 2, next->ev_re + 2 * next->n_side - 1, next->od_re + next->n_side);
			pairs(d->tmp_im, m / 2, next->ev_im + 2 * next->n_side - 1, next->od_im + next->n_side);
		}
	}

	if (mid_n <= RESAMP_TAPS)
		return 0;

	/* Exact 5:4 polyphase resample from 10.0 Msps -> 8.0 Msps (step = 5/4 = 1.25). */
	int64_t start_q = (int64_t)llround(((double)(first - in_first + d->delay) / (double)d->decim) * 4.0);

	if (start_q < (int64_t)(RESAMP_HALF * 4))
		start_q = (int64_t)(RESAMP_HALF * 4);
	if (out_start_sample)
		*out_start_sample = in_first + (int64_t)llround(((double)start_q / 4.0) * (double)d->decim) - d->delay;

	int64_t q = start_q;
	int64_t end_q = (int64_t)(mid_n - RESAMP_HALF - 1) * 4;

#if defined(__ARM_NEON)
	/* Pairwise 2-output NEON resampler: halves horizontal reduction stalls and writes 2 cf at once. */
	float *out_f = (float *)(void *)out;

	while (q + 5 <= end_q && out_n + 2 <= max_out) {
		int idx0 = (int)(q >> 2), ph0 = (int)(q & 3);
		int idx1 = (int)((q + 5) >> 2), ph1 = (int)((q + 5) & 3);

		if (idx0 - RESAMP_HALF + 1 < 0 || idx1 + RESAMP_HALF >= mid_n)
			break;
		const float *h0 = d->resamp[ph0], *h1 = d->resamp[ph1];
		const float *r0 = d->mid_re + (idx0 - RESAMP_HALF + 1);
		const float *i0 = d->mid_im + (idx0 - RESAMP_HALF + 1);
		const float *r1 = d->mid_re + (idx1 - RESAMP_HALF + 1);
		const float *i1 = d->mid_im + (idx1 - RESAMP_HALF + 1);
		float32x4_t vr0 = vdupq_n_f32(0.0f), vi0 = vdupq_n_f32(0.0f);
		float32x4_t vr1 = vdupq_n_f32(0.0f), vi1 = vdupq_n_f32(0.0f);

		for (int k = 0; k < RESAMP_TAPS; k += 4) {
			float32x4_t hv0 = vld1q_f32(h0 + k);
			float32x4_t hv1 = vld1q_f32(h1 + k);

			vr0 = vmlaq_f32(vr0, hv0, vld1q_f32(r0 + k));
			vi0 = vmlaq_f32(vi0, hv0, vld1q_f32(i0 + k));
			vr1 = vmlaq_f32(vr1, hv1, vld1q_f32(r1 + k));
			vi1 = vmlaq_f32(vi1, hv1, vld1q_f32(i1 + k));
		}
		float32x4_t p0 = vpaddq_f32(vr0, vi0);
		float32x4_t p1 = vpaddq_f32(vr1, vi1);

		vst1q_f32(out_f + 2 * out_n, vpaddq_f32(p0, p1));
		out_n += 2;
		q += 10;
	}
#endif
	while (q <= end_q && out_n < max_out) {
		int idx = (int)(q >> 2);
		int phase = (int)(q & 3);

		if (idx - RESAMP_HALF + 1 < 0 || idx + RESAMP_HALF >= mid_n)
			break;
		const float *h = d->resamp[phase];
		const float *re = d->mid_re + (idx - RESAMP_HALF + 1);
		const float *im = d->mid_im + (idx - RESAMP_HALF + 1);
		float acc_re = 0.0f, acc_im = 0.0f;

		for (int k = 0; k < RESAMP_TAPS; k++) {
			acc_re += h[k] * re[k];
			acc_im += h[k] * im[k];
		}
		out[out_n++] = acc_re + I * acc_im;
		q += 5;				/* +1.25 input samples per output sample */
	}
	return out_n;
}
