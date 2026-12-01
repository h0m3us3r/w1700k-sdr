// SPDX-License-Identifier: MIT
/* Wideband sparse burst detector across all 80 ExpressLRS 2.4 GHz channels (elrs.h).
 *
 * At 160 Msps (LO = 2437.9 MHz), a 512-point Hann-windowed FFT yields 312.5 kHz bins:
 * each 1 MHz ELRS channel spans 3 bins (937.5 kHz), cleanly separated from adjacent channels
 * (3.2 bins apart). One look is taken every 4 slices (51.2 us = 8192 samples; 1 sample in 16
 * inspected), catching every burst >= 389 us (FLRC gets ~7 looks, L500 ~29 looks).
 *
 * Uses an in-place split-rail radix-4/2 DIT FFT with ARM64 NEON vector butterflies, 128-bit
 * vld2q_s16 integer unpack/DC/peak/clip tracking, cached inverse-quarter thresholds, 16-bin
 * whole-band floor-lift compensation, compact active/open channel lists, and branchless NEON
 * lower-quartile noise tracking.
 */
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "elrs.h"

#define N_MAX 512
#define HALF_BINS 1			/* 3 bins per channel: centre - 1 .. centre + 1 (937.5 kHz) */
#define QUARTER 0.2877f
#define INV_QUARTER (1.0f / QUARTER)
#define ETA 0.015f
#define LOOK_S 51.2e-6			/* 4 slices at 160 Msps -> ~51.2 us per look */
#define QUIET_LOOKS 2			/* 102 us quiet closes burst */
#define KEEP_DB 3.0f
#define KEEP_MIN 1.4f
#define IMAGE_OVER 12.0f
#define IMAGE_COHERENCE2 0.30f
#define MAX_LOOKS 600			/* ~30.7 ms max burst (longest L50 TOA is 10.8 ms) */
#define PRIME_LOOKS 32			/* ~1.6 ms priming */
#define CLIP_LEVEL 7800.0f
#define PUBLISH_MASK 15u		/* publish atomic channel floors every 16 looks (~0.82 ms) */

struct elrs_open {
	int open, n_active, strong;
	uint64_t first, last;
	double power;
	double own, mirror;
	double dot_re, dot_im;
};

struct elrs_detect {
	struct elrs_detect_cfg cfg;
	elrs_burst_fn fn;
	void *ctx;
	int n, log2n;			/* FFT size (512 at 160 Msps, 256 at 80, 128 at 40) */
	int slice_stride;		/* slices between looks (4 at 160 Msps) */
	int look_samples;		/* capture samples per look */
	uint16_t bitrev[N_MAX];
	float tw_re[N_MAX], tw_im[N_MAX];
	int centre[ELRS_CHANNELS];
	int usable[ELRS_CHANNELS];
	int usable_ch[ELRS_CHANNELS];
	int n_usable;
	int open_ch[ELRS_CHANNELS];
	int open_pos[ELRS_CHANNELS];
	int n_open;
	float window[N_MAX], scale, keep;
	float quarter[N_MAX], inv_quarter[N_MAX];
	float ch_qsum[ELRS_CHANNELS], ch_open_thr[ELRS_CHANNELS];
	float ch_keep_thr[ELRS_CHANNELS], ch_inv_floor[ELRS_CHANNELS];
	_Atomic float ch_floor[ELRS_CHANNELS];
	float (*prime)[N_MAX];
	float dc_i, dc_q;
	_Atomic int peak;
	_Atomic int clip_looks;
	_Atomic uint64_t images;
	int primed;
	int has_last_look;
	uint64_t look_idx;
	uint64_t look_count;
	struct elrs_open at[ELRS_CHANNELS];
};

static inline void open_add(struct elrs_detect *d, int ch)
{
	if (d->open_pos[ch] < 0) {
		d->open_pos[ch] = d->n_open;
		d->open_ch[d->n_open++] = ch;
	}
}

static inline void open_remove(struct elrs_detect *d, int ch)
{
	int pos = d->open_pos[ch];

	if (pos >= 0) {
		int last_ch = d->open_ch[--d->n_open];

		d->open_ch[pos] = last_ch;
		d->open_pos[last_ch] = pos;
		d->open_pos[ch] = -1;
	}
}

/* Fast in-place split-rail radix-4/2 DIT FFT for N in {64, 128, 256, 512}. */
static void fast_fft(const struct elrs_detect *d, float *restrict re, float *restrict im)
{
	const int n = d->n;

#if defined(__ARM_NEON)
	/* Fused radix-4 pass (stages len=2 and len=4 with zero twiddle multiplies). */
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
	/* Stage len=8 (half=4): twiddles hoisted once. */
	{
		const float32x4_t wr = vld1q_f32(d->tw_re + 4);
		const float32x4_t wi = vld1q_f32(d->tw_im + 4);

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
	/* Stage len=16 (half=8): twiddles hoisted once. */
	{
		const float32x4_t wr0 = vld1q_f32(d->tw_re + 8), wi0 = vld1q_f32(d->tw_im + 8);
		const float32x4_t wr1 = vld1q_f32(d->tw_re + 12), wi1 = vld1q_f32(d->tw_im + 12);

		for (int i = 0; i < n; i += 16) {
			float32x4_t ur0 = vld1q_f32(re + i), ui0 = vld1q_f32(im + i);
			float32x4_t vr0 = vld1q_f32(re + i + 8), vi0 = vld1q_f32(im + i + 8);
			float32x4_t tr0 = vfmsq_f32(vmulq_f32(vr0, wr0), vi0, wi0);
			float32x4_t ti0 = vfmaq_f32(vmulq_f32(vr0, wi0), vi0, wr0);

			vst1q_f32(re + i, vaddq_f32(ur0, tr0));
			vst1q_f32(im + i, vaddq_f32(ui0, ti0));
			vst1q_f32(re + i + 8, vsubq_f32(ur0, tr0));
			vst1q_f32(im + i + 8, vsubq_f32(ui0, ti0));

			float32x4_t ur1 = vld1q_f32(re + i + 4), ui1 = vld1q_f32(im + i + 4);
			float32x4_t vr1 = vld1q_f32(re + i + 12), vi1 = vld1q_f32(im + i + 12);
			float32x4_t tr1 = vfmsq_f32(vmulq_f32(vr1, wr1), vi1, wi1);
			float32x4_t ti1 = vfmaq_f32(vmulq_f32(vr1, wi1), vi1, wr1);

			vst1q_f32(re + i + 4, vaddq_f32(ur1, tr1));
			vst1q_f32(im + i + 4, vaddq_f32(ui1, ti1));
			vst1q_f32(re + i + 12, vsubq_f32(ur1, tr1));
			vst1q_f32(im + i + 12, vsubq_f32(ui1, ti1));
		}
	}
	for (int len = 32; len <= n; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = d->tw_re + half;
		const float *restrict wi_tab = d->tw_im + half;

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
		const float *restrict wr_tab = d->tw_re + half;
		const float *restrict wi_tab = d->tw_im + half;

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

static void refresh_ch_qsum(struct elrs_detect *d)
{
	const float open_thr = d->cfg.open_db * INV_QUARTER;
	const float keep_thr = d->keep * INV_QUARTER;

#if defined(__ARM_NEON)
	for (int b = 0; b < d->n; b += 4) {
		float32x4_t qv = vld1q_f32(d->quarter + b);
		float32x4_t iv = vrecpeq_f32(qv);

		iv = vmulq_f32(iv, vrecpsq_f32(qv, iv));
		vst1q_f32(d->inv_quarter + b, iv);
	}
#else
	for (int b = 0; b < d->n; b++)
		d->inv_quarter[b] = 1.0f / d->quarter[b];
#endif
	for (int ui = 0; ui < d->n_usable; ui++) {
		int ch = d->usable_ch[ui];
		int c = d->centre[ch];
		float qs = d->quarter[c - 1] + d->quarter[c] + d->quarter[c + 1];

		d->ch_qsum[ch] = qs;
		d->ch_open_thr[ch] = qs * open_thr;
		d->ch_keep_thr[ch] = qs * keep_thr;
		d->ch_inv_floor[ch] = QUARTER / qs;
	}
}

static void publish_floors(struct elrs_detect *d)
{
	const float mul = INV_QUARTER * d->scale;

	for (int ui = 0; ui < d->n_usable; ui++) {
		int ch = d->usable_ch[ui];

		atomic_store_explicit(&d->ch_floor[ch], d->ch_qsum[ch] * mul, memory_order_relaxed);
	}
}

struct elrs_detect *elrs_detect_new(const struct elrs_detect_cfg *cfg, elrs_burst_fn fn, void *ctx)
{
	struct elrs_detect *d = calloc(1, sizeof(*d));
	float sum = 0.0f;

	if (!d)
		return NULL;
	d->cfg = *cfg;
	d->cfg.open_db = powf(10.0f, cfg->open_db / 10.0f);
	d->cfg.strong_db = powf(10.0f, cfg->strong_db / 10.0f);
	d->keep = powf(10.0f, (cfg->open_db - KEEP_DB) / 10.0f);
	if (d->keep < KEEP_MIN)
		d->keep = KEEP_MIN;
	if (d->keep > d->cfg.open_db)
		d->keep = d->cfg.open_db;
	d->fn = fn;
	d->ctx = ctx;

	/* Target 312.5 kHz bin spacing at any supported rate (512 @ 160, 256 @ 80, 128 @ 40). */
	d->n = (int)lrint(cfg->fs / 312500.0);
	if (d->n < 64 || d->n > N_MAX || (d->n & (d->n - 1))) {
		free(d);
		return NULL;
	}
	for (int v = d->n; v > 1; v >>= 1)
		d->log2n++;
	for (int i = 0; i < d->n; i++) {
		int r = 0;

		for (int b = 0; b < d->log2n; b++)
			r = (r << 1) | ((i >> b) & 1);
		d->bitrev[i] = (uint16_t)r;
	}
	for (int len = 8; len <= d->n; len <<= 1) {
		int half = len >> 1;

		for (int j = 0; j < half; j++) {
			double a = -6.28318530717958647692 * (double)j / (double)len;

			d->tw_re[half + j] = (float)cos(a);
			d->tw_im[half + j] = (float)sin(a);
		}
	}

	d->slice_stride = (int)lrint((cfg->fs * LOOK_S) / (double)ELRS_SLICE_SAMPLES);
	if (d->slice_stride < 1)
		d->slice_stride = 1;
	d->look_samples = d->slice_stride * ELRS_SLICE_SAMPLES;

	d->prime = calloc(PRIME_LOOKS, sizeof(*d->prime));
	if (!d->prime) {
		free(d);
		return NULL;
	}
	for (int i = 0; i < d->n; i++) {
		d->window[i] = 0.5f - 0.5f * cosf(6.28318530718f * (float)i / (float)d->n);
		sum += d->window[i] * d->window[i];
	}
	d->scale = 1.0f / (sum * (float)d->n);

	double bin_hz = cfg->fs / (double)d->n;
	for (int ch = 0; ch < ELRS_CHANNELS; ch++) {
		double off = elrs_channel_hz(ch) - cfg->lo_hz;

		d->open_pos[ch] = -1;
		d->centre[ch] = d->n / 2 + (int)lrint(off / bin_hz);
		d->usable[ch] = fabs(off) + 0.5e6 <= 0.45 * cfg->fs &&
				d->centre[ch] - HALF_BINS - 1 >= 0 &&
				d->centre[ch] + HALF_BINS + 1 < d->n;
		if (d->usable[ch])
			d->usable_ch[d->n_usable++] = ch;
	}
	return d;
}

void elrs_detect_free(struct elrs_detect *d)
{
	if (!d)
		return;
	free(d->prime);
	free(d);
}

void elrs_detect_reset(struct elrs_detect *d)
{
	if (!d)
		return;
	d->primed = 0;
	d->has_last_look = 0;
	d->look_idx = 0;
	d->look_count = 0;
	d->dc_i = 0.0f;
	d->dc_q = 0.0f;
	d->n_open = 0;
	memset(d->at, 0, sizeof(d->at));
	for (int ch = 0; ch < ELRS_CHANNELS; ch++) {
		d->open_pos[ch] = -1;
		atomic_store_explicit(&d->ch_floor[ch], 0.0f, memory_order_relaxed);
	}
	atomic_store_explicit(&d->peak, 0, memory_order_relaxed);
	atomic_store_explicit(&d->clip_looks, 0, memory_order_relaxed);
}

int elrs_detect_stride(const struct elrs_detect *d)
{
	return d ? d->slice_stride : 1;
}

void elrs_detect_dc(const struct elrs_detect *d, float *i, float *q)
{
	*i = d->dc_i;
	*q = d->dc_q;
}

int elrs_detect_take_peak(struct elrs_detect *d)
{
	return atomic_exchange_explicit(&d->peak, 0, memory_order_relaxed);
}

int elrs_detect_take_clips(struct elrs_detect *d)
{
	return atomic_exchange_explicit(&d->clip_looks, 0, memory_order_relaxed);
}

uint64_t elrs_detect_images(const struct elrs_detect *d)
{
	return atomic_load_explicit(&d->images, memory_order_relaxed);
}

float elrs_detect_floor(const struct elrs_detect *d, int ch)
{
	if (ch < 0 || ch >= ELRS_CHANNELS || !d->usable[ch])
		return 0.0f;
	return atomic_load_explicit(&d->ch_floor[ch], memory_order_relaxed);
}

static void close_burst(struct elrs_detect *d, int ch)
{
	struct elrs_open *o = &d->at[ch];
	struct elrs_burst b;

	o->open = 0;
	open_remove(d, ch);
	if (o->n_active < 4)
		return;
	if (o->mirror > IMAGE_OVER * o->own &&
	    o->dot_re * o->dot_re + o->dot_im * o->dot_im > IMAGE_COHERENCE2 * o->mirror * o->own) {
		atomic_fetch_add_explicit(&d->images, 1, memory_order_relaxed);
		return;
	}
	b.channel = ch;
	b.alt = -1;
	b.first = (int64_t)(o->first > 0 ? o->first - 1 : 0) * d->look_samples;
	b.last = (int64_t)(o->last + 2) * d->look_samples;
	b.power = (float)(o->power / (double)(o->n_active > 0 ? o->n_active : 1)) * d->scale;
	b.floor = d->ch_qsum[ch] * INV_QUARTER * d->scale;

	double dur_us = (double)(b.last - b.first) / d->cfg.fs * 1e6;
	if (dur_us <= 750.0)
		b.hint = ELRS_HINT_FLRC;
	else if (dur_us >= 2600.0)
		b.hint = ELRS_HINT_LORA;
	else
		b.hint = ELRS_HINT_BOTH;

	d->fn(d->ctx, &b);
}

static void close_all_open(struct elrs_detect *d)
{
	while (d->n_open > 0)
		close_burst(d, d->open_ch[d->n_open - 1]);
}

static void look(struct elrs_detect *d, uint64_t idx, const uint32_t *words)
{
	float wr[N_MAX], wi[N_MAX], re[N_MAX], im[N_MAX], p[N_MAX];
	float sum_i = 0.0f, sum_q = 0.0f, top = 0.0f;
	const int n = d->n, half = n >> 1, mask = n - 1;
	const float dc_i = d->dc_i, dc_q = d->dc_q;

#if defined(__ARM_NEON)
	{
		const float32x4_t v_dci = vdupq_n_f32(dc_i);
		const float32x4_t v_dcq = vdupq_n_f32(dc_q);
		int32x4_t v_si = vdupq_n_s32(0), v_sq = vdupq_n_s32(0);
		int16x8_t v_top = vdupq_n_s16(0);

		for (int i = 0; i < n; i += 8) {
			int16x8x2_t raw = vld2q_s16((const int16_t *)(const void *)(words + i));
			int16x8_t q16 = vshrq_n_s16(vshlq_n_s16(raw.val[0], 2), 2);
			int16x8_t i16 = vshrq_n_s16(vshlq_n_s16(raw.val[1], 2), 2);

			v_si = vpadalq_s16(v_si, i16);
			v_sq = vpadalq_s16(v_sq, q16);
			v_top = vmaxq_s16(v_top, vmaxq_s16(vabsq_s16(i16), vabsq_s16(q16)));

			float32x4_t vi0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(i16)));
			float32x4_t vi1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(i16)));
			float32x4_t vq0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(q16)));
			float32x4_t vq1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(q16)));
			float32x4_t w0 = vld1q_f32(d->window + i);
			float32x4_t w1 = vld1q_f32(d->window + i + 4);

			vst1q_f32(wr + i, vmulq_f32(vsubq_f32(vi0, v_dci), w0));
			vst1q_f32(wr + i + 4, vmulq_f32(vsubq_f32(vi1, v_dci), w1));
			vst1q_f32(wi + i, vmulq_f32(vsubq_f32(vq0, v_dcq), w0));
			vst1q_f32(wi + i + 4, vmulq_f32(vsubq_f32(vq1, v_dcq), w1));
		}
		sum_i = (float)vaddvq_s32(v_si);
		sum_q = (float)vaddvq_s32(v_sq);
		top = (float)vmaxvq_s16(v_top);
		for (int i = 0; i < n; i++) {
			int dst = d->bitrev[i];

			re[dst] = wr[i];
			im[dst] = wi[i];
		}
	}
#else
	(void)wr;
	(void)wi;
	for (int i = 0; i < n; i++) {
		uint32_t w = words[i];
		float vi = (float)((int32_t)(w << 2) >> 18);
		float vq = (float)((int32_t)(w << 18) >> 18);
		float ai = fabsf(vi), aq = fabsf(vq);
		int dst = d->bitrev[i];

		sum_i += vi;
		sum_q += vq;
		if (ai > top)
			top = ai;
		if (aq > top)
			top = aq;
		re[dst] = (vi - dc_i) * d->window[i];
		im[dst] = (vq - dc_q) * d->window[i];
	}
#endif
	if ((int)top > atomic_load_explicit(&d->peak, memory_order_relaxed))
		atomic_store_explicit(&d->peak, (int)top, memory_order_relaxed);
	if (top >= CLIP_LEVEL)
		atomic_fetch_add_explicit(&d->clip_looks, 1, memory_order_relaxed);
	{
		float alpha = d->primed ? (d->primed < PRIME_LOOKS ? 1.0f / 16.0f : 1.0f / 256.0f) : 1.0f;

		d->dc_i += (sum_i / (float)n - d->dc_i) * alpha;
		d->dc_q += (sum_q / (float)n - d->dc_q) * alpha;
	}
	fast_fft(d, re, im);
#if defined(__ARM_NEON)
	for (int b = 0; b < half; b += 4) {
		float32x4_t r0 = vld1q_f32(re + b + half);
		float32x4_t i0 = vld1q_f32(im + b + half);
		float32x4_t r1 = vld1q_f32(re + b);
		float32x4_t i1 = vld1q_f32(im + b);

		vst1q_f32(p + b, vfmaq_f32(vmulq_f32(r0, r0), i0, i0));
		vst1q_f32(p + b + half, vfmaq_f32(vmulq_f32(r1, r1), i1, i1));
	}
#else
	for (int b = 0; b < half; b++) {
		float r0 = re[b + half], i0 = im[b + half];
		float r1 = re[b], i1 = im[b];

		p[b] = r0 * r0 + i0 * i0;
		p[b + half] = r1 * r1 + i1 * i1;
	}
#endif
	if (d->primed < PRIME_LOOKS) {
		for (int b = 0; b < n; b++)
			d->prime[d->primed][b] = p[b];
		if (++d->primed == PRIME_LOOKS) {
			for (int b = 0; b < n; b++) {
				float v[PRIME_LOOKS];

				for (int i = 0; i < PRIME_LOOKS; i++) {
					int j = i;

					for (; j > 0 && v[j - 1] > d->prime[i][b]; j--)
						v[j] = v[j - 1];
					v[j] = d->prime[i][b];
				}
				d->quarter[b] = v[PRIME_LOOKS / 4] + 1e-3f;
			}
			refresh_ch_qsum(d);
			publish_floors(d);
		}
		return;
	}

	int active_list[ELRS_CHANNELS];
	float active_sig[ELRS_CHANNELS], active_ratio[ELRS_CHANNELS];
	uint8_t active_solid[ELRS_CHANNELS];
	int n_active = 0;

	for (int ui = 0; ui < d->n_usable; ui++) {
		int ch = d->usable_ch[ui];
		int c = d->centre[ch];
		float s = p[c - 1] + p[c] + p[c + 1];
		int is_solid = s > d->ch_open_thr[ch];

		if (is_solid || (d->at[ch].open && s > d->ch_keep_thr[ch])) {
			active_list[n_active] = ch;
			active_sig[n_active] = s;
			active_ratio[n_active] = s * d->ch_inv_floor[ch];
			active_solid[n_active] = (uint8_t)is_solid;
			n_active++;
		}
	}

	/* Compensate instantaneous broadband floor lift (reciprocal mixing / TX phase noise /
	 * ADC quantization noise raised across the entire band during a strong nearby burst). */
	if (n_active >= 3) {
		float sr[16];
		int step = n >> 4;

		for (int k = 0; k < 16; k++) {
			int b = (step >> 1) + k * step;
			float v = p[b] * d->inv_quarter[b];
			int j = k;

			for (; j > 0 && sr[j - 1] > v; j--)
				sr[j] = sr[j - 1];
			sr[j] = v;
		}
		float lift = sr[4];

		if (lift > 1.5f) {
			float inv_lift = 1.0f / lift;
			int keep_n = 0;

			for (int ai = 0; ai < n_active; ai++) {
				int ch = active_list[ai];
				float adj_r = active_ratio[ai] * inv_lift;
				int is_sol = adj_r > d->cfg.open_db;

				if (is_sol || (d->at[ch].open && adj_r > d->keep)) {
					active_list[keep_n] = ch;
					active_sig[keep_n] = active_sig[ai];
					active_ratio[keep_n] = adj_r;
					active_solid[keep_n] = (uint8_t)is_sol;
					keep_n++;
				}
			}
			n_active = keep_n;
		}
	}

	uint8_t busy[N_MAX];
	int any_busy = 0;

	if (n_active > 0) {
		float sig[ELRS_CHANNELS] = { 0 }, ratio[ELRS_CHANNELS] = { 0 }, orig_ratio[ELRS_CHANNELS] = { 0 };
		uint8_t solid[ELRS_CHANNELS] = { 0 }, taken[ELRS_CHANNELS] = { 0 };

		memset(busy, 0, (size_t)n);
		for (int ai = 0; ai < n_active; ai++) {
			int ch = active_list[ai];

			sig[ch] = active_sig[ai];
			ratio[ch] = active_ratio[ai];
			orig_ratio[ch] = active_ratio[ai];
			solid[ch] = active_solid[ai];
		}

		/* Reject broadband bursts (e.g. 5/10/20/40 MHz Wi-Fi / video OFDM):
		 *   1. Walk left and right across elevated bins (allowing up to 2 dip bins for OFDM DC nulls
		 *      or frequency-selective fading notches); reject contiguous spans >= 16 bins (~5 MHz).
		 *   2. Reject simultaneous multi-channel clusters (>= 4 active channels within ±5 MHz), keeping
		 *      any narrowband ELRS channel that rises > 6 dB above the cluster's median ratio.
		 * Mark rejected broadband bins busy[] so Wi-Fi does not inflate the lower-quartile noise floor. */
		const float keep_inv_q = d->keep * INV_QUARTER;

		for (int ai = 0; ai < n_active; ai++) {
			int ch = active_list[ai];

			if (ratio[ch] <= 0.0f)
				continue;
			int c = d->centre[ch];
			float ch_mean = sig[ch] * (1.0f / (float)(2 * HALF_BINS + 1));
			float p_thresh = 0.20f * ch_mean;
			int l = c, r = c, dips = 0;

			for (int step = 1; step <= 32 && c - step >= 1; step++) {
				int b = c - step;
				int elev = p[b] > d->quarter[b] * keep_inv_q && p[b] > p_thresh;

				if (elev) {
					l = b;
					dips = 0;
				} else if (++dips > 2) {
					break;
				}
			}
			dips = 0;
			for (int step = 1; step <= 32 && c + step < n - 1; step++) {
				int b = c + step;
				int elev = p[b] > d->quarter[b] * keep_inv_q && p[b] > p_thresh;

				if (elev) {
					r = b;
					dips = 0;
				} else if (++dips > 2) {
					break;
				}
			}
			if (r - l + 1 >= 16) {
				ratio[ch] = 0.0f;
				solid[ch] = 0;
				for (int b = l; b <= r; b++)
					busy[b] = 1;
				any_busy = 1;
			}
		}

		if (n_active >= 4) {
			uint8_t bb_sup[ELRS_CHANNELS] = { 0 };

			for (int ai = 0; ai < n_active; ai++) {
				int ch = active_list[ai];

				if (ratio[ch] <= 0.0f)
					continue;
				float nbr[16];
				int cnt = 0;
				int lo = ch > 5 ? ch - 5 : 0;
				int hi = ch + 5 < ELRS_CHANNELS ? ch + 5 : ELRS_CHANNELS - 1;

				for (int nc = lo; nc <= hi; nc++) {
					if (orig_ratio[nc] > 0.0f && cnt < 16) {
						float v = orig_ratio[nc];
						int j = cnt++;

						for (; j > 0 && nbr[j - 1] > v; j--)
							nbr[j] = nbr[j - 1];
						nbr[j] = v;
					}
				}
				if (cnt >= 4 && ratio[ch] <= 4.0f * nbr[cnt / 2])
					bb_sup[ch] = 1;
			}
			for (int ai = 0; ai < n_active; ai++) {
				int ch = active_list[ai];

				if (bb_sup[ch]) {
					ratio[ch] = 0.0f;
					solid[ch] = 0;
					for (int b = d->centre[ch] - HALF_BINS; b <= d->centre[ch] + HALF_BINS; b++)
						busy[b] = 1;
					any_busy = 1;
				}
			}
		}

		/* Suppress spectral leakage into immediately adjacent channels (snapshot before zeroing). */
		uint8_t adj_sup[ELRS_CHANNELS] = { 0 };

		for (int ai = 0; ai < n_active; ai++) {
			int ch = active_list[ai];

			if (ratio[ch] <= 0.0f)
				continue;
			if ((ch > 0 && ratio[ch - 1] > 40.0f * ratio[ch]) ||
			    (ch + 1 < ELRS_CHANNELS && ratio[ch + 1] > 40.0f * ratio[ch]))
				adj_sup[ch] = 1;
		}
		for (int ai = 0; ai < n_active; ai++) {
			int ch = active_list[ai];

			if (adj_sup[ch])
				ratio[ch] = 0.0f;
		}

		/* Assign active channels (strongest first). */
		for (;;) {
			int best = -1;
			float best_r = 0.0f;

			for (int ai = 0; ai < n_active; ai++) {
				int ch = active_list[ai];

				if (!taken[ch] && ratio[ch] > best_r) {
					best_r = ratio[ch];
					best = ch;
				}
			}
			if (best < 0)
				break;
			taken[best] = 1;
			struct elrs_open *o = &d->at[best];

			if (!o->open) {
				if (!solid[best])
					continue;
				*o = (struct elrs_open){ .open = 1, .first = idx };
				open_add(d, best);
			}
			o->last = idx;
			if (!solid[best])
				continue;
			o->n_active++;
			o->strong |= ratio[best] > d->cfg.strong_db;
			o->power += sig[best];
			for (int b = d->centre[best] - HALF_BINS; b <= d->centre[best] + HALF_BINS; b++) {
				int m = n - b;

				busy[b] = 1;
				any_busy = 1;
				if (m > 0 && m < n && m != b) {
					int bi = (b + half) & mask;
					int mi = (m + half) & mask;
					float rb = re[bi], ib = im[bi];
					float rm = re[mi], im_m = im[mi];

					o->own += p[b];
					o->mirror += p[m];
					o->dot_re += (double)(rb * rm - ib * im_m);
					o->dot_im += (double)(rb * im_m + ib * rm);
				}
			}
		}
	}

	for (int oi = d->n_open - 1; oi >= 0; oi--) {
		int ch = d->open_ch[oi];
		struct elrs_open *o = &d->at[ch];

		if (idx - o->last >= QUIET_LOOKS || idx - o->first >= MAX_LOOKS)
			close_burst(d, ch);
	}

	/* Branchless lower-quartile noise update. */
#if defined(__ARM_NEON)
	{
		const float32x4_t v_min = vdupq_n_f32(1e-6f);

		if (!any_busy) {
			const float32x4_t v_up = vdupq_n_f32(1.0f + 0.25f * ETA);
			const float32x4_t v_dn = vdupq_n_f32(1.0f - 0.75f * ETA);

			for (int b = 0; b < n; b += 4) {
				float32x4_t qv = vld1q_f32(d->quarter + b);
				float32x4_t pv = vld1q_f32(p + b);
				float32x4_t mult = vbslq_f32(vcgtq_f32(pv, qv), v_up, v_dn);

				vst1q_f32(d->quarter + b, vmaxq_f32(vmulq_f32(qv, mult), v_min));
			}
		} else {
			const float32x4_t v_up = vdupq_n_f32(1.0f + 0.25f * ETA);
			const float32x4_t v_dn = vdupq_n_f32(1.0f - 0.75f * ETA);
			const float32x4_t v_bup = vdupq_n_f32(1.0f + 0.25f * (ETA / 16.0f));
			const float32x4_t v_bdn = vdupq_n_f32(1.0f - 0.75f * (ETA / 16.0f));

			for (int b = 0; b < n; b += 4) {
				uint32_t bm[4] = {
					busy[b] ? ~0u : 0u, busy[b + 1] ? ~0u : 0u,
					busy[b + 2] ? ~0u : 0u, busy[b + 3] ? ~0u : 0u
				};
				uint32x4_t bmask = vld1q_u32(bm);
				float32x4_t qv = vld1q_f32(d->quarter + b);
				float32x4_t pv = vld1q_f32(p + b);
				uint32x4_t gt = vcgtq_f32(pv, qv);
				float32x4_t m_free = vbslq_f32(gt, v_up, v_dn);
				float32x4_t m_busy = vbslq_f32(gt, v_bup, v_bdn);
				float32x4_t mult = vbslq_f32(bmask, m_busy, m_free);

				vst1q_f32(d->quarter + b, vmaxq_f32(vmulq_f32(qv, mult), v_min));
			}
		}
	}
#else
	if (!any_busy) {
		const float up = 1.0f + 0.25f * ETA;
		const float dn = 1.0f - 0.75f * ETA;

		for (int b = 0; b < n; b++) {
			float q = d->quarter[b] * (p[b] > d->quarter[b] ? up : dn);

			d->quarter[b] = q < 1e-6f ? 1e-6f : q;
		}
	} else {
		for (int b = 0; b < n; b++) {
			float eta = busy[b] ? ETA / 16.0f : ETA;
			float q = d->quarter[b] * (p[b] > d->quarter[b] ? 1.0f + 0.25f * eta : 1.0f - 0.75f * eta);

			d->quarter[b] = q < 1e-6f ? 1e-6f : q;
		}
	}
#endif
	refresh_ch_qsum(d);
	if ((d->look_count++ & PUBLISH_MASK) == 0)
		publish_floors(d);
}

void elrs_detect_slice(struct elrs_detect *d, uint64_t seq, const uint32_t *words)
{
	if (!words) {
		close_all_open(d);
		d->has_last_look = 0;
		return;
	}
	if ((seq % (uint64_t)d->slice_stride) == 0) {
		uint64_t idx = seq / (uint64_t)d->slice_stride;

		if (d->has_last_look && idx != d->look_idx + 1)
			close_all_open(d);
		look(d, idx, words);
		d->look_idx = idx;
		d->has_last_look = 1;
	}
}
