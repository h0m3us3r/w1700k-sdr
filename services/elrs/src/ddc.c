// SPDX-License-Identifier: MIT
/* On-demand digital down-converter (elrs.h): extracts one 2.4 GHz ELRS channel window from the
 * wideband capture ring into baseband complex samples at the target modem rate (1.625 Msps for
 * LoRa or 2.6 Msps for FLRC).
 *
 * NCO_MAX is 1600 so at 160 Msps with LO = 2437.9 MHz (100 kHz grid: every channel offset is an
 * integer multiple of 100 kHz), every channel oscillator is exact, periodic, and lazily cached.
 *
 * Decimation path:
 *   - 160 Msps: fused 14-bit unpack + Q15 8-lane NEON NCO + 15-tap CIC-2 (/8) -> 20 Msps
 *     (0.012 dB passband droop, >67 dB alias rejection across ±406 kHz), followed by 2 float
 *     4-accumulator NEON half-band stages (20 -> 10 -> 5.0 Msps: first, wide).
 *   - 80 / 40 Msps: fused float NEON mix_to_pairs + 4 / 3 NEON half-band stages -> 5.0 Msps.
 *   - 5.0 Msps intermediate buffer (`mid_re`/`mid_im`) is cached per burst key so ELRS_HINT_BOTH
 *     LoRa -> FLRC fallback skips the entire wideband DDC and only re-runs the NEON 16-tap
 *     symmetric Blackman windowed-sinc polyphase resampler.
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
#include "elrs.h"

#define STAGES_MAX 4			/* 3 HB stages @ 160/40 Msps, 4 HB stages @ 80 Msps */
#define NCO_MAX 1600			/* exact 100 kHz grid at 160 Msps (160e6 / 100e3 = 1600) */
#define SIDE_MAX DDC_HB_WIDE_SIDE
#define LEAD_SAMPLES 512		/* capture samples before burst to prime filters */
#define WAIT_US 50000
#define WAIT_STEP_US 100
#define MID_FS 5000000.0		/* intermediate rate after decimation cascade */

/* Windowed-sinc polyphase resampler from 5.0 Msps to target rate: 64 phases, 16 taps per phase.
 * Passband ~430 kHz (LoRa ±406 kHz, FLRC ±300 kHz), stopband > 55 dB at adjacent ±1 MHz channel. */
#define RESAMP_PHASES 64
#define RESAMP_TAPS 16
#define RESAMP_HALF (RESAMP_TAPS / 2)

struct stage {
	const float *side;
	int n_side, taps;
	float *ev_re, *ev_im, *od_re, *od_im;
};

struct nco_cached {
	int nco_n;
	float *re, *im;
	int16_t *re16, *im16;
};

struct elrs_ddc {
	const struct elrs_ring_view *v;
	double fs, lo_hz;
	int use_cic8;			/* 1 at 160 Msps: fused Q15 NCO + 15-tap CIC-2 (/8) -> 20 Msps */
	int n_stages, decim, delay;
	struct stage st[STAGES_MAX];
	struct nco_cached *nco_cache[ELRS_CHANNELS];
	const float *nco_re, *nco_im;
	const int16_t *nco_re16, *nco_im16;
	int nco_n, last_channel;
	float *mid_re, *mid_im;
	int mid_cap;
	/* Single-entry 5.0 Msps mid buffer cache for LoRa -> FLRC fallback on the same burst. */
	int cache_valid;
	int cache_channel;
	int64_t cache_first, cache_last, cache_in_first;
	float cache_dc_i, cache_dc_q;
	int cache_mid_n;
	float resamp_lora[RESAMP_PHASES][RESAMP_TAPS];
	float resamp_flrc[RESAMP_PHASES][RESAMP_TAPS];
	_Atomic int lapped;
	_Atomic int64_t converted;
};

static int64_t gcd64(int64_t a, int64_t b)
{
	while (b) {
		int64_t t = a % b;

		a = b;
		b = t;
	}
	return a < 0 ? -a : a;
}

static void build_resamp_bank(float bank[RESAMP_PHASES][RESAMP_TAPS], double cutoff_norm)
{
	const double pi = 3.14159265358979323846;

	for (int p = 0; p < RESAMP_PHASES; p++) {
		double frac = (double)p / (double)RESAMP_PHASES;
		double sum = 0.0;

		for (int k = 0; k < RESAMP_TAPS; k++) {
			double x = (double)(k - RESAMP_HALF + 1) - frac;
			double arg = 2.0 * cutoff_norm * x;
			double sinc = fabs(arg) < 1e-12 ? 1.0 : sin(pi * arg) / (pi * arg);
			/* Symmetric Blackman window centered at x = 0 across [-RESAMP_HALF, +RESAMP_HALF]. */
			double u = (x + (double)RESAMP_HALF) / (double)RESAMP_TAPS;
			double win = (u >= 0.0 && u <= 1.0)
					 ? (0.42 - 0.5 * cos(2.0 * pi * u) + 0.08 * cos(4.0 * pi * u))
					 : 0.0;
			double h = 2.0 * cutoff_norm * sinc * win;

			bank[p][k] = (float)h;
			sum += h;
		}
		if (fabs(sum) > 1e-9) {
			for (int k = 0; k < RESAMP_TAPS; k++)
				bank[p][k] = (float)((double)bank[p][k] / sum);
		}
	}
}

void elrs_ddc_free(struct elrs_ddc *d)
{
	if (!d)
		return;
	for (int i = 0; i < STAGES_MAX; i++) {
		free(d->st[i].ev_re);
		free(d->st[i].ev_im);
		free(d->st[i].od_re);
		free(d->st[i].od_im);
	}
	for (int ch = 0; ch < ELRS_CHANNELS; ch++) {
		if (d->nco_cache[ch]) {
			free(d->nco_cache[ch]->re);
			free(d->nco_cache[ch]->im);
			free(d->nco_cache[ch]->re16);
			free(d->nco_cache[ch]->im16);
			free(d->nco_cache[ch]);
		}
	}
	free(d->mid_re);
	free(d->mid_im);
	free(d);
}

struct elrs_ddc *elrs_ddc_new(const struct elrs_ring_view *v, double fs, double lo_hz)
{
	struct elrs_ddc *d = calloc(1, sizeof(*d));
	int ok = 1, scale = 1;

	if (!d)
		return NULL;
	d->v = v;
	d->fs = fs;
	d->lo_hz = lo_hz;
	d->last_channel = -1;
	d->decim = (int)(fs / MID_FS + 0.5);
	if (d->decim == 32) {
		/* 160 -> 20 Msps via fused Q15 CIC-2 (/8), then 2 HB stages (20->10->5 Msps). */
		d->use_cic8 = 1;
		d->n_stages = 2;
		d->delay = 7;		/* 15-tap symmetric CIC-2 (/8) group delay */
		scale = 8;
	} else if (d->decim == 16) {
		d->n_stages = 4;
	} else if (d->decim == 8) {
		d->n_stages = 3;
	} else {
		free(d);
		return NULL;
	}
	for (int i = 0; i < d->n_stages; i++) {
		struct stage *s = &d->st[i];
		int from_last = d->n_stages - 1 - i;
		size_t room = (size_t)(2 * SIDE_MAX + ELRS_SLICE_SAMPLES / 2 + 8) * sizeof(float);

		/* Final 10->5 Msps stage uses 15-tap ddc_hb_wide (passband to 1.4 MHz, -63.3 dB
		 * stopband from 3.6 MHz), cleanly protecting the ±406 kHz ELRS channel before the
		 * 16-tap polyphase filter; earlier stages use 7-tap ddc_hb_first. */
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
	d->mid_cap = 131072;	/* up to ~26 ms at 5 Msps */
	d->mid_re = malloc((size_t)d->mid_cap * sizeof(float));
	d->mid_im = malloc((size_t)d->mid_cap * sizeof(float));
	if (!ok || !d->mid_re || !d->mid_im) {
		elrs_ddc_free(d);
		return NULL;
	}
	/* Cutoff relative to 5.0 Msps:
	 * LoRa BW = 812.5 kHz -> ±406 kHz, passband 480 kHz (0.096 of 5 Msps).
	 * FLRC BW = 600 kHz   -> ±300 kHz, passband 420 kHz (0.084 of 5 Msps). */
	build_resamp_bank(d->resamp_lora, 0.096);
	build_resamp_bank(d->resamp_flrc, 0.084);
	return d;
}

static void reset_stages(struct elrs_ddc *d)
{
	for (int i = 0; i < d->n_stages; i++) {
		struct stage *s = &d->st[i];
		size_t bytes = (size_t)(2 * s->n_side) * sizeof(float);

		memset(s->ev_re, 0, bytes);
		memset(s->ev_im, 0, bytes);
		memset(s->od_re, 0, bytes);
		memset(s->od_im, 0, bytes);
	}
}

static int prepare_nco(struct elrs_ddc *d, int channel)
{
	if (d->last_channel == channel && d->nco_re)
		return 1;
	struct nco_cached *c = d->nco_cache[channel];

	if (!c) {
		int64_t hz = (int64_t)llround(elrs_channel_hz(channel) - d->lo_hz);
		int64_t rate = (int64_t)llround(d->fs);
		int64_t period = rate / gcd64(hz ? hz : rate, rate);
		int nco_n = period <= NCO_MAX ? (int)period : NCO_MAX;
		size_t len = (size_t)(nco_n + ELRS_SLICE_SAMPLES + 16);

		c = calloc(1, sizeof(*c));
		if (!c)
			return 0;
		c->nco_n = nco_n;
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
		for (int n = nco_n; n < nco_n + ELRS_SLICE_SAMPLES + 16; n++) {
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
	d->last_channel = channel;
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

/* Fused 14-bit unpack + DC subtract + Q15 NCO + 15-tap CIC-2 (/8: [1..8..1]/64) writing
 * even/odd 20 Msps float pairs directly into stage 0's ev/od buffers.
 * `n` must be a multiple of 16; writes n/16 pairs to ev_re/od_re/ev_im/od_im. */
static void cic8_mix_to_pairs(const uint32_t *restrict x, int n,
			      const int16_t *restrict c16, const int16_t *restrict s16,
			      float dc_i, float dc_q, int32_t *wprev_r, int32_t *wprev_i,
			      float *restrict ev_re, float *restrict od_re,
			      float *restrict ev_im, float *restrict od_im)
{
	int i = 0, k = 0;

#if defined(__ARM_NEON)
	static const int16_t w03_a[4] = { 0, 1, 2, 3 };
	static const int16_t w47_a[4] = { 4, 5, 6, 7 };
	const int16x4_t w03 = vld1_s16(w03_a);
	const int16x4_t w47 = vld1_s16(w47_a);
	const int16x8_t v_dci4 = vdupq_n_s16(clamp_s16((int32_t)lrintf(dc_i * 4.0f)));
	const int16x8_t v_dcq4 = vdupq_n_s16(clamp_s16((int32_t)lrintf(dc_q * 4.0f)));
	const float32x4_t v_scale = vdupq_n_f32(1.0f / 128.0f);
	int32_t wpr = *wprev_r, wpi = *wprev_i;

	for (; i + 64 <= n; i += 64, k += 4) {
		int32_t evr[4], odr[4], evi[4], odi[4];

		for (int g = 0; g < 4; g++) {
			int off0 = i + g * 16;
			int off1 = off0 + 8;

			/* Even block (8 samples) */
			int16x8x2_t raw0 = vld2q_s16((const int16_t *)(const void *)(x + off0));
			int16x8_t vq0 = vqsubq_s16(vshlq_n_s16(raw0.val[0], 2), v_dcq4);
			int16x8_t vi0 = vqsubq_s16(vshlq_n_s16(raw0.val[1], 2), v_dci4);
			int16x8_t cv0 = vld1q_s16(c16 + off0);
			int16x8_t sv0 = vld1q_s16(s16 + off0);
			int16x8_t mr0 = vhsubq_s16(vqdmulhq_s16(vi0, cv0), vqdmulhq_s16(vq0, sv0));
			int16x8_t mi0 = vhaddq_s16(vqdmulhq_s16(vi0, sv0), vqdmulhq_s16(vq0, cv0));
			int32_t sr0 = vaddlvq_s16(mr0);
			int32_t si0 = vaddlvq_s16(mi0);
			int32_t wr0 = vaddvq_s32(vmlal_s16(vmull_s16(vget_low_s16(mr0), w03),
							   vget_high_s16(mr0), w47));
			int32_t wi0 = vaddvq_s32(vmlal_s16(vmull_s16(vget_low_s16(mi0), w03),
							   vget_high_s16(mi0), w47));

			/* Odd block (8 samples) */
			int16x8x2_t raw1 = vld2q_s16((const int16_t *)(const void *)(x + off1));
			int16x8_t vq1 = vqsubq_s16(vshlq_n_s16(raw1.val[0], 2), v_dcq4);
			int16x8_t vi1 = vqsubq_s16(vshlq_n_s16(raw1.val[1], 2), v_dci4);
			int16x8_t cv1 = vld1q_s16(c16 + off1);
			int16x8_t sv1 = vld1q_s16(s16 + off1);
			int16x8_t mr1 = vhsubq_s16(vqdmulhq_s16(vi1, cv1), vqdmulhq_s16(vq1, sv1));
			int16x8_t mi1 = vhaddq_s16(vqdmulhq_s16(vi1, sv1), vqdmulhq_s16(vq1, cv1));
			int32_t sr1 = vaddlvq_s16(mr1);
			int32_t si1 = vaddlvq_s16(mi1);
			int32_t wr1 = vaddvq_s32(vmlal_s16(vmull_s16(vget_low_s16(mr1), w03),
							   vget_high_s16(mr1), w47));
			int32_t wi1 = vaddvq_s32(vmlal_s16(vmull_s16(vget_low_s16(mi1), w03),
							   vget_high_s16(mi1), w47));

			evr[g] = wpr + (sr0 << 3) - wr0;
			odr[g] = wr0 + (sr1 << 3) - wr1;
			wpr = wr1;
			evi[g] = wpi + (si0 << 3) - wi0;
			odi[g] = wi0 + (si1 << 3) - wi1;
			wpi = wi1;
		}
		vst1q_f32(ev_re + k, vmulq_f32(vcvtq_f32_s32(vld1q_s32(evr)), v_scale));
		vst1q_f32(od_re + k, vmulq_f32(vcvtq_f32_s32(vld1q_s32(odr)), v_scale));
		vst1q_f32(ev_im + k, vmulq_f32(vcvtq_f32_s32(vld1q_s32(evi)), v_scale));
		vst1q_f32(od_im + k, vmulq_f32(vcvtq_f32_s32(vld1q_s32(odi)), v_scale));
	}
	*wprev_r = wpr;
	*wprev_i = wpi;
#endif
	int32_t wpr_s = *wprev_r, wpi_s = *wprev_i;
	const int32_t dci_s = (int32_t)lrintf(dc_i);
	const int32_t dcq_s = (int32_t)lrintf(dc_q);

	for (; i + 16 <= n; i += 16, k++) {
		int32_t sr0 = 0, si0 = 0, wr0 = 0, wi0 = 0;
		int32_t sr1 = 0, si1 = 0, wr1 = 0, wi1 = 0;

		for (int j = 0; j < 8; j++) {
			uint32_t word = x[i + j];
			int32_t vi = ((int32_t)(word << 2) >> 18) - dci_s;
			int32_t vq = ((int32_t)(word << 18) >> 18) - dcq_s;
			int32_t cv = c16[i + j], sv = s16[i + j];
			int32_t mr = (vi * cv - vq * sv) >> 14;
			int32_t mi = (vi * sv + vq * cv) >> 14;

			sr0 += mr; si0 += mi;
			wr0 += j * mr; wi0 += j * mi;
		}
		for (int j = 0; j < 8; j++) {
			uint32_t word = x[i + 8 + j];
			int32_t vi = ((int32_t)(word << 2) >> 18) - dci_s;
			int32_t vq = ((int32_t)(word << 18) >> 18) - dcq_s;
			int32_t cv = c16[i + 8 + j], sv = s16[i + 8 + j];
			int32_t mr = (vi * cv - vq * sv) >> 14;
			int32_t mi = (vi * sv + vq * cv) >> 14;

			sr1 += mr; si1 += mi;
			wr1 += j * mr; wi1 += j * mi;
		}
		ev_re[k] = (float)(wpr_s + (sr0 << 3) - wr0) * (1.0f / 128.0f);
		od_re[k] = (float)(wr0 + (sr1 << 3) - wr1) * (1.0f / 128.0f);
		wpr_s = wr1;
		ev_im[k] = (float)(wpi_s + (si0 << 3) - wi0) * (1.0f / 128.0f);
		od_im[k] = (float)(wi0 + (si1 << 3) - wi1) * (1.0f / 128.0f);
		wpi_s = wi1;
	}
	*wprev_r = wpr_s;
	*wprev_i = wpi_s;
}

/* Fused unpack + DC subtract + float NCO mix + even/odd split (for 80 / 40 Msps). */
static void mix_to_pairs(const uint32_t *restrict x, const float *restrict c, const float *restrict sn,
			 int n, float dc_i, float dc_q,
			 float *restrict ev_re, float *restrict od_re,
			 float *restrict ev_im, float *restrict od_im)
{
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
		float32x4_t c0 = vld1q_f32(c + i), s0 = vld1q_f32(sn + i);
		float32x4_t c1 = vld1q_f32(c + i + 4), s1 = vld1q_f32(sn + i + 4);
		float32x4_t mr0 = vfmsq_f32(vmulq_f32(vi0, c0), vq0, s0);
		float32x4_t mi0 = vfmaq_f32(vmulq_f32(vi0, s0), vq0, c0);
		float32x4_t mr1 = vfmsq_f32(vmulq_f32(vi1, c1), vq1, s1);
		float32x4_t mi1 = vfmaq_f32(vmulq_f32(vi1, s1), vq1, c1);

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
}

/* 4-accumulator NEON halfband FIR writing linear output arrays. */
static inline __attribute__((always_inline)) void
halfband_ri(const float *restrict ev_re, const float *restrict od_re,
	    const float *restrict ev_im, const float *restrict od_im,
	    float *restrict out_re, float *restrict out_im,
	    int m, const float *h, int n)
{
	int i = 0;

#if defined(__ARM_NEON)
	const float32x4_t v_half = vdupq_n_f32(0.5f);

	for (; i + 8 <= m; i += 8) {
		float32x4_t r0 = vmulq_f32(v_half, vld1q_f32(od_re + i));
		float32x4_t r1 = vmulq_f32(v_half, vld1q_f32(od_re + i + 4));
		float32x4_t m0 = vmulq_f32(v_half, vld1q_f32(od_im + i));
		float32x4_t m1 = vmulq_f32(v_half, vld1q_f32(od_im + i + 4));

		for (int j = 0; j < n; j++) {
			float32x4_t vh = vdupq_n_f32(h[j]);
			float32x4_t sr0 = vaddq_f32(vld1q_f32(ev_re + i + n - 1 - j),
						    vld1q_f32(ev_re + i + n + j));
			float32x4_t sr1 = vaddq_f32(vld1q_f32(ev_re + i + 4 + n - 1 - j),
						    vld1q_f32(ev_re + i + 4 + n + j));
			float32x4_t si0 = vaddq_f32(vld1q_f32(ev_im + i + n - 1 - j),
						    vld1q_f32(ev_im + i + n + j));
			float32x4_t si1 = vaddq_f32(vld1q_f32(ev_im + i + 4 + n - 1 - j),
						    vld1q_f32(ev_im + i + 4 + n + j));

			r0 = vfmaq_f32(r0, sr0, vh);
			r1 = vfmaq_f32(r1, sr1, vh);
			m0 = vfmaq_f32(m0, si0, vh);
			m1 = vfmaq_f32(m1, si1, vh);
		}
		vst1q_f32(out_re + i, r0);
		vst1q_f32(out_re + i + 4, r1);
		vst1q_f32(out_im + i, m0);
		vst1q_f32(out_im + i + 4, m1);
	}
#endif
	for (; i < m; i++) {
		float ar = 0.5f * od_re[i], ai = 0.5f * od_im[i];

		for (int j = 0; j < n; j++) {
			float hj = h[j];

			ar += hj * (ev_re[i + n - 1 - j] + ev_re[i + n + j]);
			ai += hj * (ev_im[i + n - 1 - j] + ev_im[i + n + j]);
		}
		out_re[i] = ar;
		out_im[i] = ai;
	}
}

/* 4-accumulator NEON halfband FIR fused with even/odd de-interleave into next stage. */
static inline __attribute__((always_inline)) void
halfband_pairs_ri(const float *restrict ev_re, const float *restrict od_re,
		  const float *restrict ev_im, const float *restrict od_im,
		  float *restrict dst_ev_re, float *restrict dst_od_re,
		  float *restrict dst_ev_im, float *restrict dst_od_im,
		  int m, const float *h, int n)
{
	int i = 0, k = 0;

#if defined(__ARM_NEON)
	const float32x4_t v_half = vdupq_n_f32(0.5f);

	for (; i + 8 <= m; i += 8, k += 4) {
		float32x4_t r0 = vmulq_f32(v_half, vld1q_f32(od_re + i));
		float32x4_t r1 = vmulq_f32(v_half, vld1q_f32(od_re + i + 4));
		float32x4_t m0 = vmulq_f32(v_half, vld1q_f32(od_im + i));
		float32x4_t m1 = vmulq_f32(v_half, vld1q_f32(od_im + i + 4));

		for (int j = 0; j < n; j++) {
			float32x4_t vh = vdupq_n_f32(h[j]);
			float32x4_t sr0 = vaddq_f32(vld1q_f32(ev_re + i + n - 1 - j),
						    vld1q_f32(ev_re + i + n + j));
			float32x4_t sr1 = vaddq_f32(vld1q_f32(ev_re + i + 4 + n - 1 - j),
						    vld1q_f32(ev_re + i + 4 + n + j));
			float32x4_t si0 = vaddq_f32(vld1q_f32(ev_im + i + n - 1 - j),
						    vld1q_f32(ev_im + i + n + j));
			float32x4_t si1 = vaddq_f32(vld1q_f32(ev_im + i + 4 + n - 1 - j),
						    vld1q_f32(ev_im + i + 4 + n + j));

			r0 = vfmaq_f32(r0, sr0, vh);
			r1 = vfmaq_f32(r1, sr1, vh);
			m0 = vfmaq_f32(m0, si0, vh);
			m1 = vfmaq_f32(m1, si1, vh);
		}
		vst1q_f32(dst_ev_re + k, vuzp1q_f32(r0, r1));
		vst1q_f32(dst_od_re + k, vuzp2q_f32(r0, r1));
		vst1q_f32(dst_ev_im + k, vuzp1q_f32(m0, m1));
		vst1q_f32(dst_od_im + k, vuzp2q_f32(m0, m1));
	}
#endif
	for (; i < m; i += 2, k++) {
		float r0 = 0.5f * od_re[i], r1 = 0.5f * od_re[i + 1];
		float m0 = 0.5f * od_im[i], m1 = 0.5f * od_im[i + 1];

		for (int j = 0; j < n; j++) {
			float hj = h[j];

			r0 += hj * (ev_re[i + n - 1 - j] + ev_re[i + n + j]);
			r1 += hj * (ev_re[i + 1 + n - 1 - j] + ev_re[i + 1 + n + j]);
			m0 += hj * (ev_im[i + n - 1 - j] + ev_im[i + n + j]);
			m1 += hj * (ev_im[i + 1 + n - 1 - j] + ev_im[i + 1 + n + j]);
		}
		dst_ev_re[k] = r0;
		dst_od_re[k] = r1;
		dst_ev_im[k] = m0;
		dst_od_im[k] = m1;
	}
}

static void halve(struct stage *s, int m, float *restrict ore, float *restrict oim)
{
	int n = s->n_side;

	if (n == DDC_HB_FIRST_SIDE)
		halfband_ri(s->ev_re, s->od_re, s->ev_im, s->od_im, ore, oim, m, s->side, DDC_HB_FIRST_SIDE);
	else
		halfband_ri(s->ev_re, s->od_re, s->ev_im, s->od_im, ore, oim, m, s->side, DDC_HB_WIDE_SIDE);
	memmove(s->ev_re, s->ev_re + m, (size_t)(2 * n - 1) * sizeof(float));
	memmove(s->ev_im, s->ev_im + m, (size_t)(2 * n - 1) * sizeof(float));
	memmove(s->od_re, s->od_re + m, (size_t)n * sizeof(float));
	memmove(s->od_im, s->od_im + m, (size_t)n * sizeof(float));
}

static void halve_to_next(struct stage *s, int m, struct stage *next)
{
	int n = s->n_side;
	float *nev_re = next->ev_re + 2 * next->n_side - 1;
	float *nod_re = next->od_re + next->n_side;
	float *nev_im = next->ev_im + 2 * next->n_side - 1;
	float *nod_im = next->od_im + next->n_side;

	if (n == DDC_HB_FIRST_SIDE)
		halfband_pairs_ri(s->ev_re, s->od_re, s->ev_im, s->od_im,
				  nev_re, nod_re, nev_im, nod_im, m, s->side, DDC_HB_FIRST_SIDE);
	else
		halfband_pairs_ri(s->ev_re, s->od_re, s->ev_im, s->od_im,
				  nev_re, nod_re, nev_im, nod_im, m, s->side, DDC_HB_WIDE_SIDE);
	memmove(s->ev_re, s->ev_re + m, (size_t)(2 * n - 1) * sizeof(float));
	memmove(s->ev_im, s->ev_im + m, (size_t)(2 * n - 1) * sizeof(float));
	memmove(s->od_re, s->od_re + m, (size_t)n * sizeof(float));
	memmove(s->od_im, s->od_im + m, (size_t)n * sizeof(float));
}

int elrs_ddc_lapped(const struct elrs_ddc *d)
{
	return atomic_load_explicit(&d->lapped, memory_order_relaxed);
}

int64_t elrs_ddc_converted(const struct elrs_ddc *d)
{
	return atomic_load_explicit(&d->converted, memory_order_relaxed);
}

int elrs_ddc_extract(struct elrs_ddc *d, int channel, int64_t first, int64_t last, float dc_i, float dc_q,
		     double out_fs, cf *out, int max_out, int64_t *out_start_sample)
{
	int64_t in_first, in_pos, in_last;
	int mid_n = 0;
	const float (*bank)[RESAMP_TAPS] = (out_fs > 2.0e6) ? d->resamp_flrc : d->resamp_lora;
	double step = MID_FS / out_fs;
	int out_n = 0;

	if (channel < 0 || channel >= ELRS_CHANNELS || max_out <= 0 || last <= first)
		return 0;
	{
		int64_t max_span = (int64_t)llround(0.06 * d->fs);

		if (last - first > max_span)
			last = first + max_span;
	}

	atomic_store_explicit(&d->lapped, 0, memory_order_relaxed);
	atomic_store_explicit(&d->converted, 0, memory_order_relaxed);

	/* Fast cache hit when re-extracting the exact same burst at another modem rate (e.g. LoRa -> FLRC). */
	if (d->cache_valid && d->cache_channel == channel && d->cache_first == first && d->cache_last == last &&
	    d->cache_dc_i == dc_i && d->cache_dc_q == dc_q) {
		in_first = d->cache_in_first;
		mid_n = d->cache_mid_n;
	} else {
		d->cache_valid = 0;
		if (!prepare_nco(d, channel))
			return 0;
		reset_stages(d);

		in_first = first > LEAD_SAMPLES ? first - LEAD_SAMPLES : 0;
		in_first -= in_first % d->decim;
		in_pos = in_first;
		in_last = last + d->delay + (int64_t)(RESAMP_TAPS * d->decim);
		in_last += (d->decim - (in_last % d->decim)) % d->decim;

		/* Ensure mid buffer holds the entire window at 5.0 Msps. */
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

		int32_t wprev_r = 0, wprev_i = 0;
		int64_t converted = 0;
		int lapped = 0;

		while (in_pos < in_last) {
			struct stage *s0 = &d->st[0];
			uint64_t seq = (uint64_t)(in_pos / ELRS_SLICE_SAMPLES);
			int at = (int)(in_pos % ELRS_SLICE_SAMPLES);
			int n = ELRS_SLICE_SAMPLES - at;
			const uint32_t *w = elrs_ring_slice(d->v, seq);

			for (int waited = 0; !w && !d->v->final && seq >= elrs_ring_completed(d->v) && waited < WAIT_US;
			     waited += WAIT_STEP_US) {
				const struct timespec nap = { 0, WAIT_STEP_US * 1000L };

				nanosleep(&nap, NULL);
				w = elrs_ring_slice(d->v, seq);
			}
			if (!w) {
				lapped = seq < elrs_ring_completed(d->v);
				break;
			}
			if (n > in_last - in_pos)
				n = (int)(in_last - in_pos);
			n -= n % d->decim;
			if (n <= 0)
				break;

			if (in_pos + n < in_last) {
				uint64_t nseq = (uint64_t)((in_pos + n) / ELRS_SLICE_SAMPLES);
				const uint8_t *nxt = d->v->slices +
						     (nseq % d->v->n_slices) * (uint64_t)ELRS_SLICE_BYTES;

				__builtin_prefetch(nxt, 0, 1);
				__builtin_prefetch(nxt + 64, 0, 1);
			}

			int nco_off = (int)(in_pos % d->nco_n);
			int m;

			if (d->use_cic8) {
				cic8_mix_to_pairs(w + at, n, d->nco_re16 + nco_off, d->nco_im16 + nco_off,
						  dc_i, dc_q, &wprev_r, &wprev_i,
						  s0->ev_re + 2 * s0->n_side - 1, s0->od_re + s0->n_side,
						  s0->ev_im + 2 * s0->n_side - 1, s0->od_im + s0->n_side);
				m = n / 16;
			} else {
				mix_to_pairs(w + at, d->nco_re + nco_off, d->nco_im + nco_off, n, dc_i, dc_q,
					     s0->ev_re + 2 * s0->n_side - 1, s0->od_re + s0->n_side,
					     s0->ev_im + 2 * s0->n_side - 1, s0->od_im + s0->n_side);
				m = n / 2;
			}
			/* Ensure all slice reads complete before checking whether the ring lapped. */
			atomic_thread_fence(memory_order_acquire);
			if (!elrs_ring_slice(d->v, seq)) {
				lapped = 1;
				break;
			}
			in_pos += n;
			converted += n;

			for (int i = 0; i < d->n_stages; i++, m /= 2) {
				struct stage *s = &d->st[i];
				struct stage *next = i + 1 < d->n_stages ? &d->st[i + 1] : NULL;

				if (!next) {
					halve(s, m, d->mid_re + mid_n, d->mid_im + mid_n);
					mid_n += m;
					break;
				}
				halve_to_next(s, m, next);
			}
		}

		atomic_store_explicit(&d->lapped, lapped, memory_order_relaxed);
		atomic_store_explicit(&d->converted, converted, memory_order_relaxed);
		if (lapped)
			return 0;
		if (mid_n > RESAMP_TAPS) {
			d->cache_valid = 1;
			d->cache_channel = channel;
			d->cache_first = first;
			d->cache_last = last;
			d->cache_in_first = in_first;
			d->cache_dc_i = dc_i;
			d->cache_dc_q = dc_q;
			d->cache_mid_n = mid_n;
		}
	}

	if (mid_n <= RESAMP_TAPS)
		return 0;

	/* Skip lead-in so output starts at or just before `first`.
	 * mid[k] corresponds to capture sample: in_first + k * d->decim - d->delay. */
	double start_mid = (double)(first - in_first + d->delay) / (double)d->decim;

	if (start_mid < (double)RESAMP_HALF)
		start_mid = (double)RESAMP_HALF;
	if (out_start_sample)
		*out_start_sample = in_first + (int64_t)llround(start_mid * (double)d->decim) - d->delay;

	double pos = start_mid;
	double end_mid = (double)(mid_n - RESAMP_HALF - 1);

	while (pos <= end_mid && out_n < max_out) {
		int idx = (int)floor(pos);
		double frac = pos - (double)idx;
		int phase = (int)floor(frac * (double)RESAMP_PHASES + 0.5);

		if (phase >= RESAMP_PHASES) {
			phase = 0;
			idx++;
		}
		if (idx - RESAMP_HALF + 1 < 0 || idx + RESAMP_HALF >= mid_n)
			break;
		const float *restrict h = bank[phase];
		const float *restrict re = d->mid_re + (idx - RESAMP_HALF + 1);
		const float *restrict im = d->mid_im + (idx - RESAMP_HALF + 1);
		float acc_re, acc_im;

#if defined(__ARM_NEON)
		float32x4_t vr0 = vmulq_f32(vld1q_f32(h), vld1q_f32(re));
		float32x4_t vi0 = vmulq_f32(vld1q_f32(h), vld1q_f32(im));
		float32x4_t vr1 = vmulq_f32(vld1q_f32(h + 4), vld1q_f32(re + 4));
		float32x4_t vi1 = vmulq_f32(vld1q_f32(h + 4), vld1q_f32(im + 4));

		vr0 = vfmaq_f32(vr0, vld1q_f32(h + 8), vld1q_f32(re + 8));
		vi0 = vfmaq_f32(vi0, vld1q_f32(h + 8), vld1q_f32(im + 8));
		vr1 = vfmaq_f32(vr1, vld1q_f32(h + 12), vld1q_f32(re + 12));
		vi1 = vfmaq_f32(vi1, vld1q_f32(h + 12), vld1q_f32(im + 12));
		acc_re = vaddvq_f32(vaddq_f32(vr0, vr1));
		acc_im = vaddvq_f32(vaddq_f32(vi0, vi1));
#else
		acc_re = 0.0f;
		acc_im = 0.0f;
		for (int k = 0; k < RESAMP_TAPS; k++) {
			acc_re += h[k] * re[k];
			acc_im += h[k] * im[k];
		}
#endif
		out[out_n++] = acc_re + I * acc_im;
		pos += step;
	}
	return out_n;
}
