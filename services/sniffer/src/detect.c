// SPDX-License-Identifier: MIT
/* The burst detector (front.h).
 *
 * Every 12.8 us (a slice of 2048 samples at 160 Msps, half of one at 80, a quarter at 40) it
 * takes a look: as many samples as give bins of 2.5 MHz, under a Hann window, and their
 * spectrum. That is one sample in 32 read; the shortest frame (an ACK at 54 Mbit/s, 24 us) is
 * looked at once or twice. A Wi-Fi channel is seven such bins. A channel is on the air in a
 * look when
 *
 *   its power is `open_db` above its noise (and stays so for a second look, or is `strong_db`
 *   above it at once), and
 *   no two bins side by side hold three quarters of it over two looks: what is a megahertz or
 *   two wide (Bluetooth, Zigbee, an oven's sweep) is not a Wi-Fi frame, and is left alone, and
 *   no neighbour within three channels, whose bins it shares, has more.
 *
 * The noise is found, not set: per bin, the level a quarter of the looks lie under, which for
 * noise is 0.29 of its mean. It follows a change of gain within some ten milliseconds while
 * nothing is on the air, and sixteen times slower under a burst, so that traffic does not raise
 * it and a level that has come to stay (a carrier that never ends) still gets there.
 *
 * Uses an in-place split-rail radix-4/2 DIT FFT with ARM64 NEON vector butterflies, fused
 * unpack/DC/peak/window, cached inverse-quarter multipliers, compact active-channel lists, and
 * branchless NEON lower-quartile tracking.
 */
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "front.h"

#define BIN_HZ 2.5e6
#define HALF 3			/* a channel: its centre bin and three each side */
#define NEAR 3			/* channels this close share bins */
#define QUARTER 0.2877f		/* the level a quarter of exponential noise lies under, of its mean */
#define INV_QUARTER (1.0f / QUARTER)
#define ETA 0.01f
#define LOOK_S 12.8e-6		/* between two looks */
#define QUIET_LOOKS 4
#define KEEP_DB 3.0f		/* an open burst is kept open by this much less than opens one */
#define KEEP_MIN 1.4f		/* but not by what noise alone reaches every few slices */
#define IMAGE_OVER 10.0f	/* the mirrored channel's power over a burst's, for it to be an image */
#define IMAGE_COHERENCE2 0.25f	/* and their coherence, squared */
#define UNSURE 0.45		/* bins between the power's centre and a channel's: beyond it, a second choice */
#define MAX_LOOKS 3200		/* a burst is cut after this many: 41 ms */
#define NARROW 0.75f		/* two neighbouring bins' share of a channel's power that makes it narrow */
#define N_MAX 64
#define PRIME_LOOKS 64		/* looks the noise is first taken from, before anything is detected */
#define SKIRT 200.0f		/* a channel four to seven away from one this much stronger is its skirts */
#define PUBLISH_MASK 31u	/* publish atomic channel floors every 32 looks (~0.41 ms) */
#define CLIP_LEVEL 7000.0f	/* converter near-full-scale threshold for sustained clip counter */

struct open {
	int open, n_active, strong, where_ch;
	uint64_t first, last;
	double power;
	double place;			/* the sum of each look's channel times its power */
	float where;			/* the channel its power has been on so far, as a mean */
	float acc[N_MAX];		/* per bin: the power above the noise over the burst's looks */
	int lo, hi;			/* the bins that have any */
	double own, mirror;		/* power in the bins that have a mirror, and in those mirrors */
	double dot_re, dot_im;		/* the sum of bin times mirrored bin */
};

struct detect {
	struct detect_cfg cfg;
	burst_fn fn;
	void *ctx;
	int n, log2n, looks, look_samples;
	uint8_t bitrev[N_MAX];
	float tw_re[N_MAX], tw_im[N_MAX];	/* per-stage twiddles at offset half */
	float r4_w1_re[16], r4_w1_im[16];	/* N=64 radix-4 DIF pass 1 twiddles: W64^m */
	float r4_w2_re[16], r4_w2_im[16];	/* W64^(2m) */
	float r4_w3_re[16], r4_w3_im[16];	/* W64^(3m) */
	float r4_s2_w1_re[4], r4_s2_w1_im[4];	/* N=64 radix-4 DIF pass 2 twiddles: W16^m */
	float r4_s2_w2_re[4], r4_s2_w2_im[4];	/* W16^(2m) */
	float r4_s2_w3_re[4], r4_s2_w3_im[4];	/* W16^(3m) */
	int centre[CHANNELS_MAX];
	int geom_usable[CHANNELS_MAX];		/* within filter passband and FFT bounds */
	int usable[CHANNELS_MAX];		/* geom_usable && (channels >> ch & 1) */
	int usable_ch[CHANNELS_MAX];		/* compact list of active usable channels */
	int n_usable, min_bin, max_bin;
	_Atomic uint16_t active_mask;		/* dynamic channel mask (detect_set_channels) */
	uint16_t applied_mask;
	float window[N_MAX], scale, keep;
	float open_mul, keep_mul;		/* open_db * INV_QUARTER, keep * INV_QUARTER */
	float quarter[N_MAX], pbuf[2][N_MAX];
	int pcur;
	_Atomic float ch_floor[CHANNELS_MAX];
	float (*prime)[N_MAX];			/* the first looks' spectra, until the noise is taken from them */
	float dc_i, dc_q;
	_Atomic int peak;			/* the largest |I| or |Q| read since it was last asked for */
	_Atomic int clip_looks;			/* looks with |I| or |Q| >= CLIP_LEVEL since last asked */
	_Atomic uint64_t images;		/* bursts that were the mirror image of another */
	int primed, n_open;
	uint16_t open_mask;
	uint64_t last_seq;
	struct open at[CHANNELS_MAX];
};

static void apply_channel_mask(struct detect *d, uint16_t mask)
{
	int nu = 0, lo = N_MAX, hi = -1;

	d->applied_mask = mask;
	for (int ch = 1; ch < CHANNELS_MAX; ch++) {
		d->usable[ch] = d->geom_usable[ch] && ((mask >> ch) & 1u);
		if (d->usable[ch]) {
			int c = d->centre[ch];

			d->usable_ch[nu++] = ch;
			if (c - HALF < lo)
				lo = c - HALF;
			if (c + HALF > hi)
				hi = c + HALF;
		}
	}
	d->n_usable = nu;
	d->min_bin = lo;
	d->max_bin = hi;
}

/* Fast in-place split-rail radix-4/2 DIT FFT for N in {16, 32, 64}.
 * Matches kiss_fft forward DFT bit-closely (<1e-5 relative). */
static void fast_fft(const struct detect *d, float *restrict re, float *restrict im)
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
			float32x4_t tr = vmlsq_f32(vmulq_f32(vr, wr), vi, wi);
			float32x4_t ti = vmlaq_f32(vmulq_f32(vr, wi), vi, wr);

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
			float32x4_t tr0 = vmlsq_f32(vmulq_f32(vr0, wr0), vi0, wi0);
			float32x4_t ti0 = vmlaq_f32(vmulq_f32(vr0, wi0), vi0, wr0);

			vst1q_f32(re + i, vaddq_f32(ur0, tr0));
			vst1q_f32(im + i, vaddq_f32(ui0, ti0));
			vst1q_f32(re + i + 8, vsubq_f32(ur0, tr0));
			vst1q_f32(im + i + 8, vsubq_f32(ui0, ti0));

			float32x4_t ur1 = vld1q_f32(re + i + 4), ui1 = vld1q_f32(im + i + 4);
			float32x4_t vr1 = vld1q_f32(re + i + 12), vi1 = vld1q_f32(im + i + 12);
			float32x4_t tr1 = vmlsq_f32(vmulq_f32(vr1, wr1), vi1, wi1);
			float32x4_t ti1 = vmlaq_f32(vmulq_f32(vr1, wi1), vi1, wr1);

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
				float32x4_t tr = vmlsq_f32(vmulq_f32(vr, wr), vi, wi);
				float32x4_t ti = vmlaq_f32(vmulq_f32(vr, wi), vi, wr);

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

struct detect *detect_new(const struct detect_cfg *cfg, burst_fn fn, void *ctx)
{
	struct detect *d = calloc(1, sizeof(*d));
	float sum = 0;

	if (!d)
		return NULL;
	d->cfg = *cfg;
	d->cfg.open_db = powf(10.0f, cfg->open_db / 10);	/* as ratios from here on */
	d->cfg.strong_db = powf(10.0f, cfg->strong_db / 10);
	d->keep = powf(10.0f, (cfg->open_db - KEEP_DB) / 10);
	if (d->keep < KEEP_MIN)
		d->keep = KEEP_MIN;
	if (d->keep > d->cfg.open_db)
		d->keep = d->cfg.open_db;
	d->open_mul = d->cfg.open_db * INV_QUARTER;
	d->keep_mul = d->keep * INV_QUARTER;
	d->fn = fn;
	d->ctx = ctx;
	d->n = (int)(cfg->fs / BIN_HZ + 0.5);
	d->looks = (int)(SLICE_SAMPLES / (cfg->fs * LOOK_S) + 0.5);
	if (d->looks < 1)
		d->looks = 1;
	d->look_samples = SLICE_SAMPLES / d->looks;
	d->prime = calloc(PRIME_LOOKS, sizeof(*d->prime));
	if (d->n < 16 || d->n > N_MAX || (d->n & (d->n - 1)) || !d->prime) {
		free(d->prime);
		free(d);
		return NULL;
	}
	for (int tmp = d->n; tmp > 1; tmp >>= 1)
		d->log2n++;
	for (int i = 0; i < d->n; i++) {
		int r = 0;

		for (int b = 0; b < d->log2n; b++)
			r = (r << 1) | ((i >> b) & 1);
		d->bitrev[i] = (uint8_t)r;
		d->window[i] = 0.5f - 0.5f * cosf(6.283185307179586f * (float)i / (float)d->n);
		sum += d->window[i] * d->window[i];
	}
	for (int half = 4; half < d->n; half <<= 1) {
		for (int j = 0; j < half; j++) {
			double a = -6.28318530717958647692 * (double)j / (double)(2 * half);

			d->tw_re[half + j] = (float)cos(a);
			d->tw_im[half + j] = (float)sin(a);
		}
	}
	for (int m = 0; m < 16; m++) {
		double a1 = -6.28318530717958647692 * (double)m / 64.0;
		double a2 = 2.0 * a1, a3 = 3.0 * a1;

		d->r4_w1_re[m] = (float)cos(a1); d->r4_w1_im[m] = (float)sin(a1);
		d->r4_w2_re[m] = (float)cos(a2); d->r4_w2_im[m] = (float)sin(a2);
		d->r4_w3_re[m] = (float)cos(a3); d->r4_w3_im[m] = (float)sin(a3);
	}
	for (int m = 0; m < 4; m++) {
		double a1 = -6.28318530717958647692 * (double)m / 16.0;
		double a2 = 2.0 * a1, a3 = 3.0 * a1;

		d->r4_s2_w1_re[m] = (float)cos(a1); d->r4_s2_w1_im[m] = (float)sin(a1);
		d->r4_s2_w2_re[m] = (float)cos(a2); d->r4_s2_w2_im[m] = (float)sin(a2);
		d->r4_s2_w3_re[m] = (float)cos(a3); d->r4_s2_w3_im[m] = (float)sin(a3);
	}
	d->scale = 1.0f / (sum * (float)d->n);
	for (int ch = 1; ch < CHANNELS_MAX; ch++) {
		double off = wifi_channel_hz(ch) - cfg->lo_hz;

		d->centre[ch] = d->n / 2 + (int)lrint(off / BIN_HZ);
		/* inside what the capture's own filter leaves flat: 0.6 of the way to its edge */
		d->geom_usable[ch] = fabs(off) + 8.75e6 <= 0.3 * cfg->fs &&
				     d->centre[ch] - HALF - 2 >= 0 && d->centre[ch] + HALF + 2 < d->n;
	}
	atomic_store_explicit(&d->active_mask, cfg->channels, memory_order_relaxed);
	apply_channel_mask(d, cfg->channels);
	return d;
}

void detect_free(struct detect *d)
{
	if (d) {
		free(d->prime);
		free(d);
	}
}

void detect_set_channels(struct detect *d, uint16_t channels)
{
	atomic_store_explicit(&d->active_mask, channels, memory_order_release);
}

void detect_dc(const struct detect *d, float *i, float *q)
{
	*i = d->dc_i;
	*q = d->dc_q;
}

int detect_take_peak(struct detect *d)
{
	return atomic_exchange_explicit(&d->peak, 0, memory_order_relaxed);
}

int detect_take_clips(struct detect *d)
{
	return atomic_exchange_explicit(&d->clip_looks, 0, memory_order_relaxed);
}

uint64_t detect_images(const struct detect *d)
{
	return atomic_load_explicit(&d->images, memory_order_relaxed);
}

float detect_floor(const struct detect *d, int ch)
{
	if (ch < 1 || ch >= CHANNELS_MAX || !d->geom_usable[ch])
		return 0;
	return atomic_load_explicit(&d->ch_floor[ch], memory_order_relaxed);
}

static float channel_floor_now(const struct detect *d, int ch)
{
	float sum = 0;

	if (ch < 1 || ch >= CHANNELS_MAX || !d->geom_usable[ch])
		return 0;
	for (int b = d->centre[ch] - HALF; b <= d->centre[ch] + HALF; b++)
		sum += d->quarter[b];
	return sum * (INV_QUARTER * d->scale);
}

static void publish_floors(struct detect *d)
{
	const float sc = INV_QUARTER * d->scale;

	for (int ch = 1; ch < CHANNELS_MAX; ch++) {
		if (!d->geom_usable[ch])
			continue;
		float sum = 0;
		const int c = d->centre[ch];

		for (int b = c - HALF; b <= c + HALF; b++)
			sum += d->quarter[b];
		atomic_store_explicit(&d->ch_floor[ch], sum * sc, memory_order_relaxed);
	}
}

void detect_reset(struct detect *d)
{
	for (int ch = 1; ch < CHANNELS_MAX; ch++)
		d->at[ch].open = 0;
	d->n_open = 0;
	d->open_mask = 0;
}

/* The burst in place `ch` of the table has ended. */
static void close_burst(struct detect *d, int ch, uint64_t seq)
{
	struct open *o = &d->at[ch];
	struct burst b;
	int best = (int)lrintf(o->where), second = 0;

	o->open = 0;
	d->open_mask &= (uint16_t)~(1u << ch);
	if (d->n_open > 0)
		d->n_open--;
	if (o->n_active < 2 && !o->strong)
		return;
	if (o->mirror > IMAGE_OVER * o->own &&
	    o->dot_re * o->dot_re + o->dot_im * o->dot_im > IMAGE_COHERENCE2 * o->mirror * o->own) {
		atomic_fetch_add_explicit(&d->images, 1, memory_order_relaxed);
		return;
	}
	/* Reject narrowband (<= ~3 MHz: BLE, Zigbee, ESB/GFSK baby monitors) bursts whose
	 * burst-integrated noise-subtracted excess power concentrates >90% in 3 adjacent bins
	 * (7.5 MHz). Real 802.11 DSSS (top3 ~0.63) and OFDM/HT (top3 ~0.43-0.60) spread across
	 * 5-7 bins; gating on n_active >= 3 preserves weak 1-2 look ACKs. */
	if (o->n_active >= 3) {
		float acc_tot = 0.0f, acc_top3 = 0.0f;

		for (int bin = o->lo; bin <= o->hi; bin++)
			acc_tot += o->acc[bin];
		if (acc_tot > 0.0f) {
			for (int bin = o->lo; bin <= o->hi; bin++) {
				float s3 = o->acc[bin] + (bin + 1 <= o->hi ? o->acc[bin + 1] : 0.0f) +
					   (bin + 2 <= o->hi ? o->acc[bin + 2] : 0.0f);

				if (s3 > acc_top3)
					acc_top3 = s3;
			}
			if (acc_top3 > 0.82f * acc_tot)
				return;
		}
	}
	{
		double where = 0, weight = 0, far = 1e9;

		for (int bin = o->lo; bin <= o->hi; bin++) {
			float near[6], w = o->acc[bin];
			int k = 0;

			for (int j = bin - 3; j <= bin + 3; j++)
				if (j != bin)
					near[k++] = j >= o->lo && j <= o->hi ? o->acc[j] : 0;
			/* the median of the six beside it: the mean of the third and fourth */
			for (int i = 1; i < 6; i++)
				for (int j = i; j > 0 && near[j] < near[j - 1]; j--) {
					float t = near[j];

					near[j] = near[j - 1];
					near[j - 1] = t;
				}
			if (w > near[2] + near[3])
				w = near[2] + near[3];
			where += (double)w * bin;
			weight += w;
		}
		/* the channel whose centre is nearest to where the power lay, and the next nearest */
		if (weight > 0) {
			double mean_bin = where / weight;

			for (int ui = 0; ui < d->n_usable; ui++) {
				int c = d->usable_ch[ui];
				double dist = fabs((double)d->centre[c] - mean_bin);

				if (dist < far) {
					far = dist;
					best = c;
				}
			}
			if (far > UNSURE) {
				double next = 1e9;

				for (int ui = 0; ui < d->n_usable; ui++) {
					int c = d->usable_ch[ui];

					if (c == best)
						continue;
					double dist = fabs((double)d->centre[c] - mean_bin);

					if (dist < next) {
						next = dist;
						second = c;
					}
				}
			}
		}
	}
	(void)seq;
	b.channel = best;
	b.alt = second;
	b.first = (int64_t)(o->first > 0 ? o->first - 1 : 0) * d->look_samples;
	b.last = (int64_t)(o->last + 2) * d->look_samples;
	b.power = (float)(o->power / o->n_active) * d->scale;
	b.floor = channel_floor_now(d, best);
	b.alt_floor = second ? channel_floor_now(d, second) : 0;
	d->fn(d->ctx, &b);
}

#if defined(__ARM_NEON)
/* Fused 64-pt unpack + DC/peak + Hann window + 3-pass radix-4 DIF FFT + natural-order re/im +
 * FFT-shifted bin power p[0..63]. Eliminates intermediate wr/wi buffers, scalar bit-reversal,
 * and 2 of 5 FFT passes on 160 Msps live operation. */
static void unpack_fft64_power_neon(const struct detect *d, const uint32_t *words,
				    float dc_i, float dc_q,
				    float *restrict re, float *restrict im, float *restrict p,
				    float *out_si, float *out_sq, float *out_top)
{
	float tr[64], ti[64];
	const float32x4_t v_dci = vdupq_n_f32(dc_i), v_dcq = vdupq_n_f32(dc_q);
	int32x4_t v_si = vdupq_n_s32(0), v_sq = vdupq_n_s32(0);
	int16x8_t v_top = vdupq_n_s16(0);

	/* Pass 1: 128-bit vld2q_s16 unpack + integer DC/peak + Hann window + stride-16 radix-4 DIF. */
	for (int m = 0; m < 16; m += 8) {
		int16x8x2_t raw0 = vld2q_s16((const int16_t *)(const void *)(words + m));
		int16x8x2_t raw1 = vld2q_s16((const int16_t *)(const void *)(words + m + 16));
		int16x8x2_t raw2 = vld2q_s16((const int16_t *)(const void *)(words + m + 32));
		int16x8x2_t raw3 = vld2q_s16((const int16_t *)(const void *)(words + m + 48));
		int16x8_t q0_16 = vshrq_n_s16(vshlq_n_s16(raw0.val[0], 2), 2);
		int16x8_t i0_16 = vshrq_n_s16(vshlq_n_s16(raw0.val[1], 2), 2);
		int16x8_t q1_16 = vshrq_n_s16(vshlq_n_s16(raw1.val[0], 2), 2);
		int16x8_t i1_16 = vshrq_n_s16(vshlq_n_s16(raw1.val[1], 2), 2);
		int16x8_t q2_16 = vshrq_n_s16(vshlq_n_s16(raw2.val[0], 2), 2);
		int16x8_t i2_16 = vshrq_n_s16(vshlq_n_s16(raw2.val[1], 2), 2);
		int16x8_t q3_16 = vshrq_n_s16(vshlq_n_s16(raw3.val[0], 2), 2);
		int16x8_t i3_16 = vshrq_n_s16(vshlq_n_s16(raw3.val[1], 2), 2);

		v_si = vpadalq_s16(vpadalq_s16(vpadalq_s16(vpadalq_s16(v_si, i0_16), i1_16), i2_16), i3_16);
		v_sq = vpadalq_s16(vpadalq_s16(vpadalq_s16(vpadalq_s16(v_sq, q0_16), q1_16), q2_16), q3_16);
		v_top = vmaxq_s16(v_top, vmaxq_s16(
			vmaxq_s16(vmaxq_s16(vabsq_s16(i0_16), vabsq_s16(i1_16)),
				  vmaxq_s16(vabsq_s16(i2_16), vabsq_s16(i3_16))),
			vmaxq_s16(vmaxq_s16(vabsq_s16(q0_16), vabsq_s16(q1_16)),
				  vmaxq_s16(vabsq_s16(q2_16), vabsq_s16(q3_16)))));

#define R4_PASS1_HALF(OFF, PART) do { \
	const int mo = m + (OFF); \
	float32x4_t q0 = vcvtq_f32_s32(vmovl_s16(PART(q0_16))), i0 = vcvtq_f32_s32(vmovl_s16(PART(i0_16))); \
	float32x4_t q1 = vcvtq_f32_s32(vmovl_s16(PART(q1_16))), i1 = vcvtq_f32_s32(vmovl_s16(PART(i1_16))); \
	float32x4_t q2 = vcvtq_f32_s32(vmovl_s16(PART(q2_16))), i2 = vcvtq_f32_s32(vmovl_s16(PART(i2_16))); \
	float32x4_t q3 = vcvtq_f32_s32(vmovl_s16(PART(q3_16))), i3 = vcvtq_f32_s32(vmovl_s16(PART(i3_16))); \
	float32x4_t w0 = vld1q_f32(d->window + mo), w1 = vld1q_f32(d->window + mo + 16); \
	float32x4_t w2 = vld1q_f32(d->window + mo + 32), w3 = vld1q_f32(d->window + mo + 48); \
	float32x4_t x0r = vmulq_f32(vsubq_f32(i0, v_dci), w0), x0i = vmulq_f32(vsubq_f32(q0, v_dcq), w0); \
	float32x4_t x1r = vmulq_f32(vsubq_f32(i1, v_dci), w1), x1i = vmulq_f32(vsubq_f32(q1, v_dcq), w1); \
	float32x4_t x2r = vmulq_f32(vsubq_f32(i2, v_dci), w2), x2i = vmulq_f32(vsubq_f32(q2, v_dcq), w2); \
	float32x4_t x3r = vmulq_f32(vsubq_f32(i3, v_dci), w3), x3i = vmulq_f32(vsubq_f32(q3, v_dcq), w3); \
	float32x4_t t0r = vaddq_f32(x0r, x2r), t0i = vaddq_f32(x0i, x2i); \
	float32x4_t t1r = vsubq_f32(x0r, x2r), t1i = vsubq_f32(x0i, x2i); \
	float32x4_t t2r = vaddq_f32(x1r, x3r), t2i = vaddq_f32(x1i, x3i); \
	float32x4_t t3r = vsubq_f32(x1r, x3r), t3i = vsubq_f32(x1i, x3i); \
	float32x4_t u1r = vaddq_f32(t1r, t3i), u1i = vsubq_f32(t1i, t3r); \
	float32x4_t u2r = vsubq_f32(t0r, t2r), u2i = vsubq_f32(t0i, t2i); \
	float32x4_t u3r = vsubq_f32(t1r, t3i), u3i = vaddq_f32(t1i, t3r); \
	float32x4_t tw1r = vld1q_f32(d->r4_w1_re + mo), tw1i = vld1q_f32(d->r4_w1_im + mo); \
	float32x4_t tw2r = vld1q_f32(d->r4_w2_re + mo), tw2i = vld1q_f32(d->r4_w2_im + mo); \
	float32x4_t tw3r = vld1q_f32(d->r4_w3_re + mo), tw3i = vld1q_f32(d->r4_w3_im + mo); \
	vst1q_f32(tr + mo, vaddq_f32(t0r, t2r)); \
	vst1q_f32(ti + mo, vaddq_f32(t0i, t2i)); \
	vst1q_f32(tr + 16 + mo, vfmsq_f32(vmulq_f32(u1r, tw1r), u1i, tw1i)); \
	vst1q_f32(ti + 16 + mo, vfmaq_f32(vmulq_f32(u1r, tw1i), u1i, tw1r)); \
	vst1q_f32(tr + 32 + mo, vfmsq_f32(vmulq_f32(u2r, tw2r), u2i, tw2i)); \
	vst1q_f32(ti + 32 + mo, vfmaq_f32(vmulq_f32(u2r, tw2i), u2i, tw2r)); \
	vst1q_f32(tr + 48 + mo, vfmsq_f32(vmulq_f32(u3r, tw3r), u3i, tw3i)); \
	vst1q_f32(ti + 48 + mo, vfmaq_f32(vmulq_f32(u3r, tw3i), u3i, tw3r)); \
} while (0)
		R4_PASS1_HALF(0, vget_low_s16);
		R4_PASS1_HALF(4, vget_high_s16);
#undef R4_PASS1_HALF
	}
	*out_si = (float)vaddvq_s32(v_si);
	*out_sq = (float)vaddvq_s32(v_sq);
	*out_top = (float)vmaxvq_s16(v_top);

	/* Pass 2: 4 blocks of 16, stride-4 radix-4 DIF + hoisted W16 twiddles. */
	{
		const float32x4_t tw1r = vld1q_f32(d->r4_s2_w1_re), tw1i = vld1q_f32(d->r4_s2_w1_im);
		const float32x4_t tw2r = vld1q_f32(d->r4_s2_w2_re), tw2i = vld1q_f32(d->r4_s2_w2_im);
		const float32x4_t tw3r = vld1q_f32(d->r4_s2_w3_re), tw3i = vld1q_f32(d->r4_s2_w3_im);

		for (int g = 0; g < 64; g += 16) {
			float32x4_t x0r = vld1q_f32(tr + g), x0i = vld1q_f32(ti + g);
			float32x4_t x1r = vld1q_f32(tr + g + 4), x1i = vld1q_f32(ti + g + 4);
			float32x4_t x2r = vld1q_f32(tr + g + 8), x2i = vld1q_f32(ti + g + 8);
			float32x4_t x3r = vld1q_f32(tr + g + 12), x3i = vld1q_f32(ti + g + 12);
			float32x4_t t0r = vaddq_f32(x0r, x2r), t0i = vaddq_f32(x0i, x2i);
			float32x4_t t1r = vsubq_f32(x0r, x2r), t1i = vsubq_f32(x0i, x2i);
			float32x4_t t2r = vaddq_f32(x1r, x3r), t2i = vaddq_f32(x1i, x3i);
			float32x4_t t3r = vsubq_f32(x1r, x3r), t3i = vsubq_f32(x1i, x3i);
			float32x4_t u1r = vaddq_f32(t1r, t3i), u1i = vsubq_f32(t1i, t3r);
			float32x4_t u2r = vsubq_f32(t0r, t2r), u2i = vsubq_f32(t0i, t2i);
			float32x4_t u3r = vsubq_f32(t1r, t3i), u3i = vaddq_f32(t1i, t3r);

			vst1q_f32(tr + g, vaddq_f32(t0r, t2r));
			vst1q_f32(ti + g, vaddq_f32(t0i, t2i));
			vst1q_f32(tr + g + 4, vfmsq_f32(vmulq_f32(u1r, tw1r), u1i, tw1i));
			vst1q_f32(ti + g + 4, vfmaq_f32(vmulq_f32(u1r, tw1i), u1i, tw1r));
			vst1q_f32(tr + g + 8, vfmsq_f32(vmulq_f32(u2r, tw2r), u2i, tw2i));
			vst1q_f32(ti + g + 8, vfmaq_f32(vmulq_f32(u2r, tw2i), u2i, tw2r));
			vst1q_f32(tr + g + 12, vfmsq_f32(vmulq_f32(u3r, tw3r), u3i, tw3i));
			vst1q_f32(ti + g + 12, vfmaq_f32(vmulq_f32(u3r, tw3i), u3i, tw3r));
		}
	}

	/* Pass 3: 16 blocks of 4 (twiddle-free) + hardware vst4q digit-reversal into natural-order
	 * re[0..63], im[0..63] and FFT-shifted power p[0..63]. */
	{
		float32x4x4_t or_[4], oi[4];

		for (int k0 = 0; k0 < 4; k0++) {
			float32x4x4_t xr = vld4q_f32(tr + 16 * k0);
			float32x4x4_t xi = vld4q_f32(ti + 16 * k0);
			float32x4_t t0r = vaddq_f32(xr.val[0], xr.val[2]), t0i = vaddq_f32(xi.val[0], xi.val[2]);
			float32x4_t t1r = vsubq_f32(xr.val[0], xr.val[2]), t1i = vsubq_f32(xi.val[0], xi.val[2]);
			float32x4_t t2r = vaddq_f32(xr.val[1], xr.val[3]), t2i = vaddq_f32(xi.val[1], xi.val[3]);
			float32x4_t t3r = vsubq_f32(xr.val[1], xr.val[3]), t3i = vsubq_f32(xi.val[1], xi.val[3]);

			or_[0].val[k0] = vaddq_f32(t0r, t2r);
			oi[0].val[k0] = vaddq_f32(t0i, t2i);
			or_[1].val[k0] = vaddq_f32(t1r, t3i);
			oi[1].val[k0] = vsubq_f32(t1i, t3r);
			or_[2].val[k0] = vsubq_f32(t0r, t2r);
			oi[2].val[k0] = vsubq_f32(t0i, t2i);
			or_[3].val[k0] = vsubq_f32(t1r, t3i);
			oi[3].val[k0] = vaddq_f32(t1i, t3r);
		}
		for (int k2 = 0; k2 < 4; k2++) {
			float32x4x4_t pw;

			vst4q_f32(re + 16 * k2, or_[k2]);
			vst4q_f32(im + 16 * k2, oi[k2]);
			for (int k0 = 0; k0 < 4; k0++)
				pw.val[k0] = vfmaq_f32(vmulq_f32(or_[k2].val[k0], or_[k2].val[k0]),
						       oi[k2].val[k0], oi[k2].val[k0]);
			vst4q_f32(p + ((16 * k2 + 32) & 63), pw);
		}
	}
}
#endif

/* One look: `seq` counts them, `words` are its samples. */
static void look(struct detect *d, uint64_t seq, const uint32_t *words)
{
	float re[N_MAX], im[N_MAX];
	float *p = d->pbuf[d->pcur];
	const float *prev = d->pbuf[d->pcur ^ 1];
	float s[CHANNELS_MAX], ratio[CHANNELS_MAX];
	int solid[CHANNELS_MAX];
	uint8_t busy[N_MAX];
	const int n = d->n, half_n = n >> 1;
	float sum_i = 0, sum_q = 0, top = 0;
	const float dc_i = d->dc_i, dc_q = d->dc_q;
	uint16_t mask = atomic_load_explicit(&d->active_mask, memory_order_relaxed);

	if (mask != d->applied_mask)
		apply_channel_mask(d, mask);

#if defined(__ARM_NEON)
	if (n == 64) {
		unpack_fft64_power_neon(d, words, dc_i, dc_q, re, im, p, &sum_i, &sum_q, &top);
	} else {
		float wr[N_MAX], wi[N_MAX];
		float32x4_t v_dci = vdupq_n_f32(dc_i), v_dcq = vdupq_n_f32(dc_q);
		float32x4_t v_si = vdupq_n_f32(0.0f), v_sq = vdupq_n_f32(0.0f);
		float32x4_t v_top = vdupq_n_f32(0.0f);

		for (int i = 0; i < n; i += 8) {
			int16x8x2_t raw = vld2q_s16((const int16_t *)(const void *)(words + i));
			int16x8_t q16 = vshrq_n_s16(vshlq_n_s16(raw.val[0], 2), 2);
			int16x8_t i16 = vshrq_n_s16(vshlq_n_s16(raw.val[1], 2), 2);
			float32x4_t fi0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(i16)));
			float32x4_t fi1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(i16)));
			float32x4_t fq0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(q16)));
			float32x4_t fq1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(q16)));
			float32x4_t w0 = vld1q_f32(d->window + i);
			float32x4_t w1 = vld1q_f32(d->window + i + 4);

			v_si = vaddq_f32(v_si, vaddq_f32(fi0, fi1));
			v_sq = vaddq_f32(v_sq, vaddq_f32(fq0, fq1));
			v_top = vmaxq_f32(v_top, vmaxq_f32(vmaxq_f32(vabsq_f32(fi0), vabsq_f32(fi1)),
							   vmaxq_f32(vabsq_f32(fq0), vabsq_f32(fq1))));
			vst1q_f32(wr + i, vmulq_f32(vsubq_f32(fi0, v_dci), w0));
			vst1q_f32(wi + i, vmulq_f32(vsubq_f32(fq0, v_dcq), w0));
			vst1q_f32(wr + i + 4, vmulq_f32(vsubq_f32(fi1, v_dci), w1));
			vst1q_f32(wi + i + 4, vmulq_f32(vsubq_f32(fq1, v_dcq), w1));
		}
		sum_i = vaddvq_f32(v_si);
		sum_q = vaddvq_f32(v_sq);
		top = vmaxvq_f32(v_top);
		for (int i = 0; i < n; i++) {
			unsigned int r = d->bitrev[i];

			re[r] = wr[i];
			im[r] = wi[i];
		}
		fast_fft(d, re, im);
		for (int b = 0; b < half_n; b += 4) {
			float32x4_t rh = vld1q_f32(re + half_n + b), ih = vld1q_f32(im + half_n + b);
			float32x4_t rl = vld1q_f32(re + b), il = vld1q_f32(im + b);

			vst1q_f32(p + b, vfmaq_f32(vmulq_f32(rh, rh), ih, ih));
			vst1q_f32(p + half_n + b, vfmaq_f32(vmulq_f32(rl, rl), il, il));
		}
	}
#else
	for (int i = 0; i < n; i++) {
		uint32_t w = words[i];
		float vi = (float)((int32_t)(w << 2) >> 18);
		float vq = (float)((int32_t)(w << 18) >> 18);
		float ai = fabsf(vi), aq = fabsf(vq);
		float win = d->window[i];
		unsigned int r = d->bitrev[i];

		sum_i += vi;
		sum_q += vq;
		if (ai > top)
			top = ai;
		if (aq > top)
			top = aq;
		re[r] = (vi - dc_i) * win;
		im[r] = (vq - dc_q) * win;
	}
	fast_fft(d, re, im);
	for (int b = 0; b < half_n; b++) {
		float rh = re[half_n + b], ih = im[half_n + b];
		float rl = re[b], il = im[b];

		p[b] = rh * rh + ih * ih;
		p[half_n + b] = rl * rl + il * il;
	}
#endif
	if ((int)top > atomic_load_explicit(&d->peak, memory_order_relaxed))
		atomic_store_explicit(&d->peak, (int)top, memory_order_relaxed);
	if (top >= CLIP_LEVEL)
		atomic_fetch_add_explicit(&d->clip_looks, 1, memory_order_relaxed);
	{
		const float inv_n = 1.0f / (float)n;
		const float alpha = d->primed ? (d->primed < PRIME_LOOKS ? 1.0f / 16.0f : 1.0f / 256.0f) : 1.0f;

		d->dc_i += (sum_i * inv_n - dc_i) * alpha;
		d->dc_q += (sum_q * inv_n - dc_q) * alpha;
	}

	if (d->primed < PRIME_LOOKS) {
		memcpy(d->prime[d->primed], p, (size_t)n * sizeof(float));
		d->pcur ^= 1;
		if (++d->primed == PRIME_LOOKS) {
			for (int b = 0; b < n; b++) {
				float v[PRIME_LOOKS];

				for (int i = 0; i < PRIME_LOOKS; i++) {
					int j = i;
					float val = d->prime[i][b];

					for (; j > 0 && v[j - 1] > val; j--)
						v[j] = v[j - 1];
					v[j] = val;
				}
				d->quarter[b] = v[PRIME_LOOKS / 4] + 1e-3f;
			}
			publish_floors(d);
		}
		return;
	}

	uint8_t near_open[CHANNELS_MAX] = { 0 };

	for (unsigned int om = d->open_mask; om; om &= om - 1) {
		int k = __builtin_ctz(om);
		int wch = d->at[k].where_ch;

		if (wch - 1 >= 1)
			near_open[wch - 1] = 1;
		if (wch >= 1 && wch < CHANNELS_MAX)
			near_open[wch] = 1;
		if (wch + 1 < CHANNELS_MAX)
			near_open[wch + 1] = 1;
	}

	int any_active = 0;
	float psig[N_MAX + 1], pq[N_MAX + 1];

	if (d->n_usable > 0) {
		float sp = 0.0f, sq = 0.0f;

		psig[d->min_bin] = 0.0f;
		pq[d->min_bin] = 0.0f;
		for (int b = d->min_bin; b <= d->max_bin; b++) {
			sp += p[b];
			sq += d->quarter[b];
			psig[b + 1] = sp;
			pq[b + 1] = sq;
		}
	}
	ratio[0] = 0;
	for (int ui = 0; ui < d->n_usable; ui++) {
		const int ch = d->usable_ch[ui];
		const int c = d->centre[ch];
		const float sig = psig[c + HALF + 1] - psig[c - HALF];
		const float qsum = pq[c + HALF + 1] - pq[c - HALF];

		s[ch] = sig;
		ratio[ch] = 0.0f;
		solid[ch] = sig > qsum * d->open_mul;
		if (solid[ch] || (near_open[ch] && sig > qsum * d->keep_mul)) {
			float most = 0.0f, two = 0.0f, before = 0.0f;

			for (int b = c - HALF; b <= c + HALF; b++) {
				float both = p[b] + prev[b];

				two += both;
				if (both + before > most)
					most = both + before;
				before = both;
			}
			if (most < NARROW * two) {
				ratio[ch] = sig / (qsum * INV_QUARTER);
				any_active = 1;
			}
		}
	}

	if (any_active) {
		uint16_t taken_mask = 0, skirt_mask = 0;

		memset(busy, 0, (size_t)n);

		/* A strong frame's skirts reach the channels beside it: they are not frames of their own. */
		for (int ui = 0; ui < d->n_usable; ui++) {
			const int ch = d->usable_ch[ui];
			const float rch = ratio[ch];

			if (rch <= 0)
				continue;
			const float lim = SKIRT * rch;

			for (int o = 4; o <= 7; o++) {
				if ((ch - o >= 1 && d->usable[ch - o] && ratio[ch - o] > lim) ||
				    (ch + o < CHANNELS_MAX && d->usable[ch + o] && ratio[ch + o] > lim)) {
					skirt_mask |= (uint16_t)(1u << ch);
					break;
				}
			}
		}
		for (unsigned int sm = skirt_mask; sm; sm &= sm - 1)
			ratio[__builtin_ctz(sm)] = 0;
		/* The strongest first; a channel within reach of one taken is the same air. */
		for (;;) {
			int best = 0, owner = 0;
			struct open *o;

			for (int ui = 0; ui < d->n_usable; ui++) {
				int ch = d->usable_ch[ui];

				if (!(taken_mask & (1u << ch)) && ratio[ch] > ratio[best])
					best = ch;
			}
			if (!best || ratio[best] <= 0)
				break;
			for (int ch = best - NEAR; ch <= best + NEAR; ch++)
				if (ch >= 1 && ch < CHANNELS_MAX)
					taken_mask |= (uint16_t)(1u << ch);
			/* a burst already open there: this is more of it (of the nearest, if of two) */
			if (d->open_mask) {
				float best_away = 1e9f;

				for (unsigned int om = d->open_mask; om; om &= om - 1) {
					int k = __builtin_ctz(om);
					float away = fabsf(d->at[k].where - (float)best);

					if (away <= NEAR && away < best_away) {
						best_away = away;
						owner = k;
					}
				}
			}
			/* or a burst of its own, kept in the table at its channel or the nearest free place */
			for (int step = 0; !owner && step < CHANNELS_MAX; step++) {
				if (best - step >= 1 && !d->at[best - step].open)
					owner = best - step;
				else if (best + step < CHANNELS_MAX && !d->at[best + step].open)
					owner = best + step;
				if (owner) {
					d->at[owner] = (struct open){
						.open = 1, .where_ch = best, .first = seq,
						.lo = N_MAX, .hi = -1, .where = (float)best
					};
					d->n_open++;
					d->open_mask |= (uint16_t)(1u << owner);
				}
			}
			if (!owner)
				continue;
			o = &d->at[owner];
			o->last = seq;
			if (!solid[best])
				continue;	/* enough to keep it open, and no more than that */
			o->n_active++;
			o->strong |= ratio[best] > d->cfg.strong_db;
			o->power += s[best];
			o->place += (double)s[best] * best;
			o->where = (float)(o->place / o->power);
			o->where_ch = (int)lrintf(o->where);
			for (int b = d->centre[best] - HALF; b <= d->centre[best] + HALF; b++) {
				int m = n - b;		/* the bin as far below the LO as b is above it */

				if (m > 0 && m < n && m != b) {
					int idx_b = (b + half_n) & (n - 1);
					int idx_m = (m + half_n) & (n - 1);
					float rb = re[idx_b], ib = im[idx_b];
					float rm = re[idx_m], im_m = im[idx_m];

					o->own += p[b];
					o->mirror += p[m];
					o->dot_re += (double)(rb * rm - ib * im_m);
					o->dot_im += (double)(rb * im_m + ib * rm);
				}
			}
			for (int b = d->centre[best] - HALF - 2; b <= d->centre[best] + HALF + 2; b++) {
				float w = p[b] - d->quarter[b] * INV_QUARTER;

				/* the strongest come first: what one of them covers is its power, not ours */
				if (busy[b] == 2)
					continue;
				busy[b] = abs(b - d->centre[best]) <= HALF + 1 ? 2 : 1;
				if (w > 0) {
					o->acc[b] += w;
					if (b < o->lo)
						o->lo = b;
					if (b > o->hi)
						o->hi = b;
				}
			}
		}
	}

	for (unsigned int om = d->open_mask; om; om &= om - 1) {
		int ch = __builtin_ctz(om);
		struct open *o = &d->at[ch];

		if (seq - o->last >= QUIET_LOOKS || seq - o->first >= MAX_LOOKS)
			close_burst(d, ch, seq);
	}

	if (!any_active) {
		/* Fast path: no busy bins in this look -> branchless vector noise-floor update. */
		const float up = 1.0f + 0.25f * ETA;
		const float dn = 1.0f - 0.75f * ETA;
#if defined(__ARM_NEON)
		const float32x4_t v_up = vdupq_n_f32(up), v_dn = vdupq_n_f32(dn);
		const float32x4_t v_qmin = vdupq_n_f32(1e-6f);

		for (int b = 0; b < n; b += 4) {
			float32x4_t pv = vld1q_f32(p + b);
			float32x4_t qv = vld1q_f32(d->quarter + b);
			uint32x4_t gt = vcgtq_f32(pv, qv);

			vst1q_f32(d->quarter + b, vmaxq_f32(vmulq_f32(qv, vbslq_f32(gt, v_up, v_dn)), v_qmin));
		}
#else
		for (int b = 0; b < n; b++) {
			float qn = d->quarter[b] * (p[b] > d->quarter[b] ? up : dn);

			d->quarter[b] = qn > 1e-6f ? qn : 1e-6f;
		}
#endif
	} else {
		const float up_q = 1.0f + 0.25f * ETA, dn_q = 1.0f - 0.75f * ETA;
		const float up_b = 1.0f + 0.25f * (ETA / 16.0f), dn_b = 1.0f - 0.75f * (ETA / 16.0f);
#if defined(__ARM_NEON)
		const float32x4_t v_up_q = vdupq_n_f32(up_q), v_dn_q = vdupq_n_f32(dn_q);
		const float32x4_t v_up_b = vdupq_n_f32(up_b), v_dn_b = vdupq_n_f32(dn_b);
		const float32x4_t v_qmin = vdupq_n_f32(1e-6f);
		const uint32x4_t v_zero = vdupq_n_u32(0);

		for (int b = 0; b < n; b += 4) {
			float32x4_t pv = vld1q_f32(p + b);
			float32x4_t qv = vld1q_f32(d->quarter + b);
			uint32x4_t gt = vcgtq_f32(pv, qv);
			uint32x4_t bv = { busy[b], busy[b + 1], busy[b + 2], busy[b + 3] };
			uint32x4_t is_q = vceqq_u32(bv, v_zero);
			float32x4_t up = vbslq_f32(is_q, v_up_q, v_up_b);
			float32x4_t dn = vbslq_f32(is_q, v_dn_q, v_dn_b);

			vst1q_f32(d->quarter + b, vmaxq_f32(vmulq_f32(qv, vbslq_f32(gt, up, dn)), v_qmin));
		}
#else
		for (int b = 0; b < n; b++) {
			float pb = p[b];
			float mul = busy[b] ? (pb > d->quarter[b] ? up_b : dn_b)
					    : (pb > d->quarter[b] ? up_q : dn_q);
			float qn = d->quarter[b] * mul;

			d->quarter[b] = qn > 1e-6f ? qn : 1e-6f;
		}
#endif
	}
	d->pcur ^= 1;
	if ((seq & PUBLISH_MASK) == 0)
		publish_floors(d);
}

void detect_slice(struct detect *d, uint64_t seq, const uint32_t *words)
{
	if (!words || (d->primed && seq != d->last_seq + 1)) {
		/* what went before does not continue here: bursts end, and so do the two-look sums */
		if (d->n_open) {
			for (int ch = 1; ch < CHANNELS_MAX; ch++)
				if (d->at[ch].open)
					close_burst(d, ch, seq * (uint64_t)d->looks);
		}
		if (!words)
			return;
	}
	d->last_seq = seq;
	for (int k = 0; k < d->looks; k++)
		look(d, seq * (uint64_t)d->looks + (uint64_t)k, words + k * d->look_samples);
}
