// SPDX-License-Identifier: MIT
/* Stage 1: Wideband DroneID burst detector & passive 3-state RF link classifier (droneid.h).
 *
 * Uses an in-place split-rail radix-4/2 DIT FFT with ARM64 NEON vector butterflies, 128-bit
 * vld2q_s16 integer unpack/DC/peak/clip tracking, double-buffered spectra, 16-bin whole-band
 * floor-lift compensation (at >= 80 Msps), and branchless NEON lower-quartile noise floors.
 *
 * Groups contiguous active spectral bins into bursts:
 *   - Narrowband bursts (0.8..4.0 MHz): classified as DJI FHSS C2 uplink activity
 *     (enables `controller_only` state without false aircraft confirmation).
 *   - Wideband OFDM bursts (5.5..26 MHz): marks active downlink (`linked` state).
 *   - DroneID candidates (5.5..15.0 MHz occupied BW, 420..880 us duration):
 *     passed through conjugate IQ mirror rejection and emitted to workers.
 */
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "droneid.h"

#define N_MAX 256
#define MAX_OPEN 32
#define QUARTER 0.2877f
#define INV_QUARTER (1.0f / QUARTER)
#define ETA 0.015f
#define PRIME_LOOKS 32
#define QUIET_LOOKS 3			/* 3 quiet looks (~76.8 us) avoids splitting bursts; merged TDD pairs split in close_cluster */
#define LOOK_TARGET_S 25.6e-6		/* 2 slices @ 160 Msps -> 25 looks/frame */
#define IMAGE_OVER 12.0f
#define IMAGE_COHERENCE2 0.30f
#define CLIP_LEVEL 7800.0f

struct open_cluster {
	int used;
	uint64_t first, last;
	int n_active;
	double center_hz_sum;
	double bw_hz_sum;
	double bins_sum;
	double power_sum;
	double floor_sum;
	double own, mirror;
	double dot_re, dot_im;
};

struct did_detect {
	struct did_detect_cfg cfg;
	did_burst_fn cb;
	void *ctx;
	int n, log2n;			/* FFT size (32..256) */
	int slice_stride;		/* slices between looks (>= 1; 2 @ 160 Msps) */
	int looks;			/* looks per strided slice (>= 1) */
	int look_samples;
	double bin_hz;
	uint8_t bitrev[N_MAX];
	float tw_re[N_MAX], tw_im[N_MAX];
	float window[N_MAX], scale;
	float open_lin, keep_lin;
	float quarter[N_MAX], inv_quarter[N_MAX];
	float pbuf[2][N_MAX];
	int pcur;
	int have_prev;
	float (*prime)[N_MAX];
	float dc_i, dc_q;
	_Atomic int peak;
	_Atomic int clip_looks;
	_Atomic float median_floor;
	_Atomic uint64_t images;
	_Atomic uint64_t nb_bursts, wb_bursts;
	_Atomic int64_t last_nb_sample, last_wb_sample;
	int primed;
	int has_last_seq, has_last_look;
	uint64_t last_seq;
	uint64_t look_idx;
	struct open_cluster open[MAX_OPEN];
};

/* Fast in-place split-rail radix-4/2 DIT FFT for N in {32, 64, 128, 256}. */
static void fast_fft(const struct did_detect *d, float *restrict re, float *restrict im)
{
	const int n = d->n;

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
	for (int len = 16; len <= n; len <<= 1) {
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

static void refresh_inv_quarter(struct did_detect *d)
{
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
}

struct did_detect *did_detect_new(const struct did_detect_cfg *cfg, did_burst_fn cb, void *ctx)
{
	struct did_detect *d = calloc(1, sizeof(*d));
	float sum = 0.0f;

	if (!d || !cfg || cfg->fs <= 0.0) {
		free(d);
		return NULL;
	}
	d->cfg = *cfg;
	if (d->cfg.open_db <= 0.0f)
		d->cfg.open_db = 6.0f;
	if (d->cfg.min_us <= 0.0)
		d->cfg.min_us = 420.0;
	if (d->cfg.max_us <= 0.0)
		d->cfg.max_us = 880.0;

	d->open_lin = powf(10.0f, d->cfg.open_db / 10.0f);
	d->keep_lin = powf(10.0f, (d->cfg.open_db - 2.5f) / 10.0f);
	if (d->keep_lin < 1.5f)
		d->keep_lin = 1.5f;
	d->cb = cb;
	d->ctx = ctx;

	if (cfg->fs >= 120e6)
		d->n = 256;
	else if (cfg->fs >= 60e6)
		d->n = 128;
	else if (cfg->fs >= 22e6)
		d->n = 64;
	else
		d->n = 32;

	for (int v = d->n; v > 1; v >>= 1)
		d->log2n++;
	for (int i = 0; i < d->n; i++) {
		int r = 0;

		for (int b = 0; b < d->log2n; b++)
			r = (r << 1) | ((i >> b) & 1);
		d->bitrev[i] = (uint8_t)r;
	}
	for (int len = 8; len <= d->n; len <<= 1) {
		int half = len >> 1;

		for (int j = 0; j < half; j++) {
			double a = -6.28318530717958647692 * (double)j / (double)len;

			d->tw_re[half + j] = (float)cos(a);
			d->tw_im[half + j] = (float)sin(a);
		}
	}

	d->bin_hz = cfg->fs / (double)d->n;
	double slice_s = (double)DID_SLICE_SAMPLES / cfg->fs;

	if (slice_s < LOOK_TARGET_S * 0.75) {
		/* High sample rates (80/160 Msps): stride across slices to keep ~25.6 us/look. */
		d->slice_stride = (int)lrint(LOOK_TARGET_S / slice_s);
		if (d->slice_stride < 1)
			d->slice_stride = 1;
		d->looks = 1;
		d->look_samples = d->slice_stride * DID_SLICE_SAMPLES;
	} else {
		/* Lower sample rates (15.36..40 Msps): 1+ looks per slice, exact divisor of 2048. */
		d->slice_stride = 1;
		d->looks = (int)lrint(slice_s / LOOK_TARGET_S);
		if (d->looks < 1)
			d->looks = 1;
		if (d->looks > DID_SLICE_SAMPLES / d->n)
			d->looks = DID_SLICE_SAMPLES / d->n;
		int p2 = 1;

		while (p2 * 2 <= d->looks)
			p2 *= 2;
		d->looks = p2;
		d->look_samples = DID_SLICE_SAMPLES / d->looks;
	}

	d->prime = calloc(PRIME_LOOKS, sizeof(*d->prime));
	if (!d->prime) {
		did_detect_free(d);
		return NULL;
	}
	for (int i = 0; i < d->n; i++) {
		double a = 6.28318530717958647692 * (double)i / (double)(d->n - 1);
		float w = (float)(0.35875 - 0.48829 * cos(a) + 0.14128 * cos(2.0 * a) - 0.01168 * cos(3.0 * a));

		d->window[i] = w;
		sum += w * w;
	}
	d->scale = 1.0f / (sum * (float)d->n);
	atomic_store(&d->last_nb_sample, -1);
	atomic_store(&d->last_wb_sample, -1);
	return d;
}

void did_detect_free(struct did_detect *d)
{
	if (!d)
		return;
	free(d->prime);
	free(d);
}

static void close_cluster(struct did_detect *d, struct open_cluster *c)
{
	c->used = 0;
	if (c->n_active < 4)
		return;

	double dur_us = (double)((c->last - c->first + 1) * (uint64_t)d->look_samples) / d->cfg.fs * 1e6;
	double bw_hz = c->bw_hz_sum / (double)c->n_active;
	double center_hz = c->center_hz_sum / (double)c->n_active;
	int64_t end_sample = (int64_t)((c->last + 1) * (uint64_t)d->look_samples);

	/* Reject conjugate IQ mirror images around the LO. */
	if (c->mirror > IMAGE_OVER * c->own &&
	    c->dot_re * c->dot_re + c->dot_im * c->dot_im > IMAGE_COHERENCE2 * c->mirror * c->own) {
		atomic_fetch_add_explicit(&d->images, 1, memory_order_relaxed);
		return;
	}

	/* Passive RF link classification: narrowband C2 vs wideband OFDM downlink. */
	if (bw_hz >= 0.8e6 && bw_hz <= 4.0e6 && dur_us >= 150.0 && c->n_active >= 4 &&
	    c->power_sum >= c->floor_sum * (double)d->open_lin * 1.5) {
		atomic_fetch_add_explicit(&d->nb_bursts, 1, memory_order_relaxed);
		atomic_store_explicit(&d->last_nb_sample, end_sample, memory_order_relaxed);
		return;
	}
	if (bw_hz >= 5.5e6 && bw_hz <= 26.0e6 && dur_us >= 250.0) {
		atomic_fetch_add_explicit(&d->wb_bursts, 1, memory_order_relaxed);
		atomic_store_explicit(&d->last_wb_sample, end_sample, memory_order_relaxed);
	}

	/* DroneID burst gate: ~8-11 MHz occupied BW (relaxed to 5.5-15.0 MHz before Welch PSD check)
	 * and duration 420-880 us (covers 8-sym 571 us and 9-sym 643 us frames).
	 * If a DroneID burst merged with an adjacent OcuSync downlink slot (< 50 us gap, total
	 * 880..1700 us), emit front & back ~820 us overlapping windows instead of dropping both. */
	if (bw_hz < 5.5e6 || bw_hz > 15.0e6)
		return;
	if (dur_us < d->cfg.min_us || dur_us > 1700.0)
		return;

	struct did_burst b = {
		.first = (int64_t)(c->first > 1 ? c->first - 1 : 0) * d->look_samples,
		.last = (int64_t)(c->last + 2) * d->look_samples,
		.center_hz = center_hz,
		.bw_hz = bw_hz,
		.power = (float)(c->power_sum / (double)c->n_active) * d->scale,
		.floor = (float)(c->floor_sum / (double)c->n_active) * d->scale,
		.n_bins = (float)(c->bins_sum / (double)c->n_active),
	};

	if (!d->cb)
		return;
	if (dur_us <= d->cfg.max_us) {
		d->cb(d->ctx, &b);
		return;
	}
	int64_t win = (int64_t)llround(820e-6 * d->cfg.fs);
	struct did_burst b1 = b, b2 = b;

	if (b1.last - b1.first > win)
		b1.last = b1.first + win;
	if (b2.last - b2.first > win)
		b2.first = b2.last - win;
	d->cb(d->ctx, &b1);
	if (b2.first > b1.first)
		d->cb(d->ctx, &b2);
}

void did_detect_reset(struct did_detect *d)
{
	if (!d)
		return;
	d->have_prev = 0;
	d->has_last_seq = 0;
	d->has_last_look = 0;
	for (int i = 0; i < MAX_OPEN; i++) {
		if (d->open[i].used)
			close_cluster(d, &d->open[i]);
	}
}

void did_detect_set_lo(struct did_detect *d, double lo_hz)
{
	if (!d)
		return;
	did_detect_reset(d);
	d->cfg.lo_hz = lo_hz;
}

int did_detect_stride(const struct did_detect *d)
{
	return d ? d->slice_stride : 1;
}

void did_detect_dc(const struct did_detect *d, float *i, float *q)
{
	*i = d->dc_i;
	*q = d->dc_q;
}

int did_detect_take_peak(struct did_detect *d)
{
	return atomic_exchange_explicit(&d->peak, 0, memory_order_relaxed);
}

int did_detect_take_clips(struct did_detect *d)
{
	return atomic_exchange_explicit(&d->clip_looks, 0, memory_order_relaxed);
}

uint64_t did_detect_images(const struct did_detect *d)
{
	return atomic_load_explicit(&d->images, memory_order_relaxed);
}

float did_detect_floor(const struct did_detect *d)
{
	return d ? atomic_load_explicit(&d->median_floor, memory_order_relaxed) : 0.0f;
}

void did_detect_rf_activity(const struct did_detect *d, uint64_t *nb_bursts, uint64_t *wb_bursts,
			    int64_t *last_nb_sample, int64_t *last_wb_sample)
{
	if (nb_bursts)
		*nb_bursts = atomic_load_explicit(&d->nb_bursts, memory_order_relaxed);
	if (wb_bursts)
		*wb_bursts = atomic_load_explicit(&d->wb_bursts, memory_order_relaxed);
	if (last_nb_sample)
		*last_nb_sample = atomic_load_explicit(&d->last_nb_sample, memory_order_relaxed);
	if (last_wb_sample)
		*last_wb_sample = atomic_load_explicit(&d->last_wb_sample, memory_order_relaxed);
}

static void look(struct did_detect *d, uint64_t idx, const uint32_t *words)
{
	float wr[N_MAX], wi[N_MAX], re[N_MAX], im[N_MAX], fl[N_MAX], p2[N_MAX];
	uint8_t active[N_MAX], busy[N_MAX];
	float *p = d->pbuf[d->pcur];
	const float *prev = d->pbuf[d->pcur ^ 1];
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
			refresh_inv_quarter(d);
			double sum_f = 0.0;
			int cnt_f = 0;

			for (int b = n / 8; b < n - n / 8; b++) {
				sum_f += (double)(d->quarter[b] * INV_QUARTER);
				cnt_f++;
			}
			if (cnt_f > 0)
				atomic_store_explicit(&d->median_floor,
						      (float)(sum_f / (double)cnt_f) * d->scale,
						      memory_order_relaxed);
		}
		return;
	}

	/* Compensate instantaneous broadband floor lift ONLY at wideband capture rates (>= 80 Msps)
	 * where a 10 MHz DroneID burst occupies <= 12.5% of the band; narrower replay rates can
	 * have a single 10 MHz DroneID signal occupying 25..65% of the band. */
	float lift = 1.0f;

	if (d->cfg.fs >= 80e6) {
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
		if (sr[4] > 1.5f)
			lift = sr[4];
	}

	memset(active, 0, (size_t)n);
	memset(busy, 0, (size_t)n);
	const float fl_mul = INV_QUARTER * lift;

#if defined(__ARM_NEON)
	{
		const float32x4_t v_flm = vdupq_n_f32(fl_mul);
		const float32x4_t v_half = vdupq_n_f32(0.5f);

		if (d->have_prev) {
			for (int b = 0; b < n; b += 4) {
				vst1q_f32(fl + b, vmulq_f32(vld1q_f32(d->quarter + b), v_flm));
				vst1q_f32(p2 + b, vmulq_f32(v_half, vaddq_f32(vld1q_f32(p + b), vld1q_f32(prev + b))));
			}
		} else {
			for (int b = 0; b < n; b += 4) {
				vst1q_f32(fl + b, vmulq_f32(vld1q_f32(d->quarter + b), v_flm));
				vst1q_f32(p2 + b, vld1q_f32(p + b));
			}
		}
	}
#else
	for (int b = 0; b < n; b++) {
		fl[b] = d->quarter[b] * fl_mul;
		p2[b] = d->have_prev ? 0.5f * (p[b] + prev[b]) : p[b];
	}
#endif
	d->have_prev = 1;
	d->pcur ^= 1;

	/* 2-look x 3-bin smoothing (12 DOF) detects low-SNR (+2..3 dB Es/N0) DroneID bursts
	 * cleanly without splitting, while suppressing pure-noise false alarms. */
	int any_active = 0;

	for (int b = 1; b < n - 1; b++) {
		float sp = p2[b - 1] + p2[b] + p2[b + 1];
		float sf = fl[b - 1] + fl[b] + fl[b + 1];

		if (sp > sf * d->open_lin) {
			active[b] = 1;
			any_active = 1;
		}
	}

	int any_busy = 0;

	if (any_active) {
		/* Bridge up to 2-bin dips (zeroed DC subcarrier or fade inside a 10 MHz burst). */
		for (int b = 2; b < n - 3; b++) {
			if (!active[b] && active[b - 1] && (active[b + 1] || active[b + 2]))
				active[b] = 1;
		}

		/* Extract contiguous active frequency clusters. */
		for (int b = 1; b < n - 1; ) {
			if (!active[b]) {
				b++;
				continue;
			}
			int start = b;

			while (b < n - 1 && active[b])
				b++;
			int end = b - 1;

			/* Compute cluster power, noise floor, weighted center, and -10 dB relative-to-peak BW
			 * (so strong narrowband C2 bursts never inflate into wideband bandwidths via window skirts). */
			double psum = 0.0, fsum = 0.0, wbin = 0.0;
			double own = 0.0, mir = 0.0, dre = 0.0, dim = 0.0;
			float peak_sp = 0.0f;

			for (int k = start; k <= end; k++) {
				float sp = p[k - 1] + p[k] + p[k + 1];

				if (sp > peak_sp)
					peak_sp = sp;
				busy[k] = 1;
				any_busy = 1;
				psum += (double)p[k];
				fsum += (double)(d->quarter[k] * INV_QUARTER);
				wbin += (double)p[k] * (double)(k - half);
				int m = n - k;

				if (m > 0 && m < n && m != k) {
					int ki = (k + half) & mask;
					int mi = (m + half) & mask;
					float rk = re[ki], ik = im[ki];
					float rm = re[mi], im_m = im[mi];

					own += (double)p[k];
					mir += (double)p[m];
					dre += (double)(rk * rm - ik * im_m);
					dim += (double)(rk * im_m + ik * rm);
				}
			}
			int bw_lo = start, bw_hi = end;
			float bw_thr = peak_sp * 0.10f;

			while (bw_lo < end && (p[bw_lo - 1] + p[bw_lo] + p[bw_lo + 1]) < bw_thr)
				bw_lo++;
			while (bw_hi > bw_lo && (p[bw_hi - 1] + p[bw_hi] + p[bw_hi + 1]) < bw_thr)
				bw_hi--;
			double mean_bin = psum > 0.0 ? (wbin / psum) : (0.5 * (double)(bw_lo + bw_hi) - (double)half);
			double center_hz = d->cfg.lo_hz + mean_bin * d->bin_hz;
			double bw_hz = (double)(bw_hi - bw_lo + 1) * d->bin_hz;

			/* Match to an existing open cluster within ±3.5 MHz, or allocate a new one. */
			struct open_cluster *best = NULL;
			double best_dist = 3.5e6;
			int free_i = -1;

			for (int i = 0; i < MAX_OPEN; i++) {
				if (!d->open[i].used) {
					if (free_i < 0)
						free_i = i;
					continue;
				}
				double avg_c = d->open[i].center_hz_sum / (double)d->open[i].n_active;
				double dist = fabs(center_hz - avg_c);

				if (dist < best_dist) {
					best_dist = dist;
					best = &d->open[i];
				}
			}
			if (!best && free_i >= 0) {
				best = &d->open[free_i];
				memset(best, 0, sizeof(*best));
				best->used = 1;
				best->first = idx;
			}
			if (best) {
				best->last = idx;
				best->n_active++;
				best->center_hz_sum += center_hz;
				best->bw_hz_sum += bw_hz;
				best->bins_sum += (double)(end - start + 1);
				best->power_sum += psum;
				best->floor_sum += fsum;
				best->own += own;
				best->mirror += mir;
				best->dot_re += dre;
				best->dot_im += dim;
			}
		}
	}

	/* Close clusters that went quiet or exceeded max burst duration (~1.5 ms cap). */
	uint64_t max_looks = (uint64_t)ceil(1.5e-3 * d->cfg.fs / (double)d->look_samples);

	if (max_looks < 20)
		max_looks = 20;
	for (int i = 0; i < MAX_OPEN; i++) {
		struct open_cluster *c = &d->open[i];

		if (c->used && (idx - c->last >= QUIET_LOOKS || idx - c->first >= max_looks))
			close_cluster(d, c);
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
				float32x4_t mult = vbslq_f32(bmask,
							     vbslq_f32(gt, v_bup, v_bdn),
							     vbslq_f32(gt, v_up, v_dn));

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
	refresh_inv_quarter(d);
	if ((idx & 31u) == 0) {
		double sum_f = 0.0;
		int cnt_f = 0;

		for (int b = n / 8; b < n - n / 8; b++) {
			sum_f += (double)(d->quarter[b] * INV_QUARTER);
			cnt_f++;
		}
		if (cnt_f > 0)
			atomic_store_explicit(&d->median_floor,
					      (float)(sum_f / (double)cnt_f) * d->scale,
					      memory_order_relaxed);
	}
}

void did_detect_slice(struct did_detect *d, uint64_t seq, const uint32_t *words)
{
	if (!words) {
		did_detect_reset(d);
		return;
	}
	if (d->slice_stride > 1) {
		if ((seq % (uint64_t)d->slice_stride) != 0)
			return;
		uint64_t idx = seq / (uint64_t)d->slice_stride;

		if (d->has_last_look && idx != d->look_idx + 1)
			did_detect_reset(d);
		look(d, idx, words);
		d->look_idx = idx;
		d->has_last_look = 1;
		return;
	}
	if (d->has_last_seq && seq != d->last_seq + 1)
		did_detect_reset(d);
	d->last_seq = seq;
	d->has_last_seq = 1;
	for (int k = 0; k < d->looks; k++)
		look(d, seq * (uint64_t)d->looks + (uint64_t)k, words + k * d->look_samples);
}
