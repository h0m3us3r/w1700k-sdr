// SPDX-License-Identifier: MIT
/* Wideband 126-channel short-burst detector for nRF24/ESB/XN297 (esb.h).
 *
 * Uses an in-place split-rail radix-2 DIT FFT (256-pt at 160 Msps = 625 kHz bins; 128-pt at 80;
 * 64-pt at 40) with a 4-term Blackman-Harris window (-92 dB sidelobes) and ARM64 NEON stages.
 * Takes 1 look every 25.6 us (every 2nd slice at 160 Msps = 39k FFTs/s -> fits comfortably on a
 * single Cortex-A53 core while catching even the shortest 36.5 us 2 Mbps ACK and giving ~6-7 looks
 * on a 32-byte 2 Mbps packet).
 *
 * Per-bin noise floor uses the lower-quartile estimator (same as sniffer/src/detect.c and
 * elrs/src/detect.c) updated branchlessly every 2nd look so bursts never pull the floor up and
 * gain steps settle within ~6 ms.
 * Channel floors are published atomically for race-free stats/worker reads.
 * IQ mirror images around the LO are rejected via conjugate spectral coherence.
 */
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "esb.h"

#define N_MAX 256
#define HALF_BINS 1			/* 3 bins per channel = 1.875 MHz (covers 250k/1M/2M) */
#define QUARTER 0.2877f
#define ETA 0.065f			/* updated every 4th look (153.6 us @ 160M) -> -11.4 dB settles in ~8 ms */
#define LOOK_S 25.6e-6			/* 25.6 us @ 40/80 Msps; 38.4 us (stride 3) @ 160 Msps */
#define QUIET_LOOKS 5			/* ~128-192 us quiet closes burst (bridges 1-pkt fades on -74 dBm video) */
#define KEEP_DB 3.5f
#define KEEP_MIN 1.5f
#define IMAGE_OVER 12.0f
#define IMAGE_COHERENCE2 0.30f
#define PRIME_LOOKS 48			/* ~1.84 ms @ 160 Msps (1.23 ms @ 40/80) noise floor priming */
#define WIDE_MIN_SPAN 12		/* >= 12 MHz contiguous active span = wideband (20/40 MHz Wi-Fi) */
#define WIDE_MIN_COUNT 10		/* at least 10 active channels in that span */
#define WIDE_FLAT_MIN 6			/* >= 6 channels within 10 dB of peak = flat wideband OFDM (weak Wi-Fi) */
#define WIDE_SPIKE_RATIO 25.0f		/* keep narrowband ESB burst sitting >= +14.0 dB above wideband median */
#define WIDE_OPEN_RATIO 4.0f		/* keep already-open narrowband burst alive if >= +6.0 dB above Wi-Fi */
#define CLIP_LEVEL 7800.0f		/* near full-scale (8191) threshold for sustained clip counter */

struct esb_open {
	int open, n_active, strong;
	uint64_t first, last;
	double power;
	double own, mirror;
	double dot_re, dot_im;
};

struct esb_detect {
	struct esb_detect_cfg cfg;
	esb_burst_fn cb;
	void *ctx;
	int n;				/* FFT size (256 @ 160, 128 @ 80, 64 @ 40) */
	int log2n;
	int slice_stride;		/* slices between looks (2 @ 160, 1 @ 80/40) */
	int looks;			/* looks per inspected slice (1 @ 160/80, 2 @ 40) */
	int look_samples;		/* capture samples per look */
	int max_looks;			/* max burst length in looks (~1600 us default) */
	uint16_t bitrev[N_MAX];
	float tw_re[N_MAX / 2], tw_im[N_MAX / 2];
	float tw_stage_re[N_MAX], tw_stage_im[N_MAX];	/* contiguous per-stage twiddles at offset half */
	int centre[ESB_NCHAN];
	int bin_lo[ESB_NCHAN];
	float bin_w0[ESB_NCHAN], bin_w1[ESB_NCHAN];
	int usable[ESB_NCHAN];
	int usable_ch[ESB_NCHAN];	/* compact list of active usable channels */
	int n_usable;
	float window[N_MAX], scale, keep;
	float quarter[N_MAX];
	float inv_quarter[N_MAX];	/* precomputed 1.0f / quarter[b] (eliminates per-look fdivs) */
	float ch_qsum[ESB_NCHAN];	/* precomputed quarter[c-1] + quarter[c] + quarter[c+1] */
	float ch_open_thr[ESB_NCHAN];	/* precomputed ch_qsum[ch] * open_db / QUARTER */
	float ch_keep_thr[ESB_NCHAN];	/* precomputed ch_qsum[ch] * keep / QUARTER */
	float ch_inv_floor[ESB_NCHAN];	/* precomputed QUARTER / ch_qsum[ch] */
	_Atomic float ch_floor[ESB_NCHAN];
	float (*prime)[N_MAX];
	float dc_i, dc_q;
	_Atomic int peak;
	_Atomic int clip_looks;
	_Atomic uint64_t images;
	int primed;
	int n_open;
	int open_ch[ESB_NCHAN];		/* compact list of currently open channels */
	int open_pos[ESB_NCHAN];	/* index into open_ch[], or -1 when closed */
	int had_wide;
	uint64_t last_seq;
	uint8_t wide_prev[ESB_NCHAN];
	/* Persistent zeroed scratch arrays (cleared sparsely per active look instead of 1.6 KB memset). */
	float sc_sig[ESB_NCHAN], sc_ratio[ESB_NCHAN], sc_peak[ESB_NCHAN];
	uint8_t sc_solid[ESB_NCHAN], sc_suppressed[ESB_NCHAN], sc_wide_now[ESB_NCHAN];
	struct esb_open at[ESB_NCHAN];
};

/* Fast in-place split-rail radix-2 DIT FFT:
 * - Stages len=2 and len=4 are specialized with zero twiddle multiplies.
 * - All stages half >= 4 use 4-lane ARM64 NEON vector butterflies. */
static void fast_fft(const struct esb_detect *d, float *restrict re, float *restrict im)
{
	const int n = d->n;

	/* Fused radix-4 pass (stages len=2 and len=4 with zero twiddle multiplies). */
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
#endif

#if defined(__ARM_NEON)
	/* Specialized stage len=8 (half=4): hoist twiddles once outside the outer loop. */
	if (n >= 8) {
		const float32x4_t wr = vld1q_f32(d->tw_stage_re + 4);
		const float32x4_t wi = vld1q_f32(d->tw_stage_im + 4);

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
	/* Specialized stage len=16 (half=8): hoist twiddles once outside the outer loop. */
	if (n >= 16) {
		const float32x4_t wr0 = vld1q_f32(d->tw_stage_re + 8), wi0 = vld1q_f32(d->tw_stage_im + 8);
		const float32x4_t wr1 = vld1q_f32(d->tw_stage_re + 12), wi1 = vld1q_f32(d->tw_stage_im + 12);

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
	/* Fused radix-4 DIT stages for pairs of remaining stages (e.g. len=32+64, len=128+256),
	 * cutting memory passes in half on 256-pt live 160 Msps operation. */
	int len = 32;

	for (; len * 2 <= n; len <<= 2) {
		const int q = len >> 1;			/* quarter of 4*q = len2 */
		const int len2 = len << 1;
		const float *restrict w1r_tab = d->tw_stage_re + q;
		const float *restrict w1i_tab = d->tw_stage_im + q;
		const float *restrict w2r_tab = d->tw_stage_re + len;
		const float *restrict w2i_tab = d->tw_stage_im + len;

		for (int i = 0; i < n; i += len2) {
			float *restrict r0 = re + i, *restrict i0 = im + i;
			float *restrict r1 = r0 + q, *restrict i1 = i0 + q;
			float *restrict r2 = r0 + 2 * q, *restrict i2 = i0 + 2 * q;
			float *restrict r3 = r0 + 3 * q, *restrict i3 = i0 + 3 * q;

			for (int j = 0; j < q; j += 4) {
				float32x4_t w1r = vld1q_f32(w1r_tab + j), w1i = vld1q_f32(w1i_tab + j);
				float32x4_t w2r = vld1q_f32(w2r_tab + j), w2i = vld1q_f32(w2i_tab + j);
				float32x4_t x0r = vld1q_f32(r0 + j), x0i = vld1q_f32(i0 + j);
				float32x4_t x1r = vld1q_f32(r1 + j), x1i = vld1q_f32(i1 + j);
				float32x4_t x2r = vld1q_f32(r2 + j), x2i = vld1q_f32(i2 + j);
				float32x4_t x3r = vld1q_f32(r3 + j), x3i = vld1q_f32(i3 + j);

				float32x4_t u1r = vfmsq_f32(vmulq_f32(x1r, w1r), x1i, w1i);
				float32x4_t u1i = vfmaq_f32(vmulq_f32(x1r, w1i), x1i, w1r);
				float32x4_t u3r = vfmsq_f32(vmulq_f32(x3r, w1r), x3i, w1i);
				float32x4_t u3i = vfmaq_f32(vmulq_f32(x3r, w1i), x3i, w1r);

				float32x4_t a0r = vaddq_f32(x0r, u1r), a0i = vaddq_f32(x0i, u1i);
				float32x4_t a1r = vsubq_f32(x0r, u1r), a1i = vsubq_f32(x0i, u1i);
				float32x4_t b0r = vaddq_f32(x2r, u3r), b0i = vaddq_f32(x2i, u3i);
				float32x4_t b1r = vsubq_f32(x2r, u3r), b1i = vsubq_f32(x2i, u3i);

				float32x4_t v0r = vfmsq_f32(vmulq_f32(b0r, w2r), b0i, w2i);
				float32x4_t v0i = vfmaq_f32(vmulq_f32(b0r, w2i), b0i, w2r);
				float32x4_t t1r = vfmsq_f32(vmulq_f32(b1r, w2r), b1i, w2i);
				float32x4_t t1i = vfmaq_f32(vmulq_f32(b1r, w2i), b1i, w2r);

				vst1q_f32(r0 + j, vaddq_f32(a0r, v0r));
				vst1q_f32(i0 + j, vaddq_f32(a0i, v0i));
				vst1q_f32(r2 + j, vsubq_f32(a0r, v0r));
				vst1q_f32(i2 + j, vsubq_f32(a0i, v0i));
				vst1q_f32(r1 + j, vaddq_f32(a1r, t1i));
				vst1q_f32(i1 + j, vsubq_f32(a1i, t1r));
				vst1q_f32(r3 + j, vsubq_f32(a1r, t1i));
				vst1q_f32(i3 + j, vaddq_f32(a1i, t1r));
			}
		}
	}
	for (; len <= n; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = d->tw_stage_re + half;
		const float *restrict wi_tab = d->tw_stage_im + half;

		for (int i = 0; i < n; i += len) {
			float *restrict r0 = re + i;
			float *restrict i0 = im + i;
			float *restrict r1 = r0 + half;
			float *restrict i1 = i0 + half;

			for (int j = 0; j < half; j += 4) {
				float32x4_t wr = vld1q_f32(wr_tab + j);
				float32x4_t wi = vld1q_f32(wi_tab + j);
				float32x4_t ur = vld1q_f32(r0 + j);
				float32x4_t ui = vld1q_f32(i0 + j);
				float32x4_t vr = vld1q_f32(r1 + j);
				float32x4_t vi = vld1q_f32(i1 + j);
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
	for (int len = 8; len <= n; len <<= 1) {
		const int half = len >> 1;
		const float *restrict wr_tab = d->tw_stage_re + half;
		const float *restrict wi_tab = d->tw_stage_im + half;

		for (int i = 0; i < n; i += len) {
			float *restrict r0 = re + i;
			float *restrict i0 = im + i;
			float *restrict r1 = r0 + half;
			float *restrict i1 = i0 + half;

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

static int mask_any(const uint8_t mask[16])
{
	for (int i = 0; i < 16; i++)
		if (mask[i])
			return 1;
	return 0;
}

static void refresh_ch_qsum(struct esb_detect *d)
{
	const float inv_q = 1.0f / QUARTER;
	const float open_thr = d->cfg.open_db * inv_q;
	const float keep_thr = d->keep * inv_q;

#if defined(__ARM_NEON)
	for (int b = 0; b < d->n; b += 4) {
		float32x4_t qv = vld1q_f32(d->quarter + b);
		float32x4_t iv = vrecpeq_f32(qv);

		iv = vmulq_f32(iv, vrecpsq_f32(qv, iv));
		vst1q_f32(d->inv_quarter + b, iv);
	}
	const float32x4_t v_open = vdupq_n_f32(open_thr);
	const float32x4_t v_keep = vdupq_n_f32(keep_thr);
	const float32x4_t v_q = vdupq_n_f32(QUARTER);
	int ui = 0;

	for (; ui + 4 <= d->n_usable; ui += 4) {
		int c0 = d->usable_ch[ui], c1 = d->usable_ch[ui + 1];
		int c2 = d->usable_ch[ui + 2], c3 = d->usable_ch[ui + 3];
		int b0 = d->centre[c0], b1 = d->centre[c1], b2 = d->centre[c2], b3 = d->centre[c3];
		float qsa[4] = {
			d->quarter[b0 - 1] + d->quarter[b0] + d->quarter[b0 + 1],
			d->quarter[b1 - 1] + d->quarter[b1] + d->quarter[b1 + 1],
			d->quarter[b2 - 1] + d->quarter[b2] + d->quarter[b2 + 1],
			d->quarter[b3 - 1] + d->quarter[b3] + d->quarter[b3 + 1],
		};
		float32x4_t qv = vld1q_f32(qsa);
		float32x4_t ov = vmulq_f32(qv, v_open);
		float32x4_t kv = vmulq_f32(qv, v_keep);
		float32x4_t iv = vrecpeq_f32(qv);

		iv = vmulq_f32(iv, vrecpsq_f32(qv, iv));
		float32x4_t ifv = vmulq_f32(v_q, iv);
		float oa[4], ka[4], ifa[4];

		vst1q_f32(oa, ov);
		vst1q_f32(ka, kv);
		vst1q_f32(ifa, ifv);
		d->ch_qsum[c0] = qsa[0]; d->ch_open_thr[c0] = oa[0]; d->ch_keep_thr[c0] = ka[0]; d->ch_inv_floor[c0] = ifa[0];
		d->ch_qsum[c1] = qsa[1]; d->ch_open_thr[c1] = oa[1]; d->ch_keep_thr[c1] = ka[1]; d->ch_inv_floor[c1] = ifa[1];
		d->ch_qsum[c2] = qsa[2]; d->ch_open_thr[c2] = oa[2]; d->ch_keep_thr[c2] = ka[2]; d->ch_inv_floor[c2] = ifa[2];
		d->ch_qsum[c3] = qsa[3]; d->ch_open_thr[c3] = oa[3]; d->ch_keep_thr[c3] = ka[3]; d->ch_inv_floor[c3] = ifa[3];
	}
	for (; ui < d->n_usable; ui++) {
		int ch = d->usable_ch[ui];
		int c = d->centre[ch];
		float qs = d->quarter[c - 1] + d->quarter[c] + d->quarter[c + 1];

		d->ch_qsum[ch] = qs;
		d->ch_open_thr[ch] = qs * open_thr;
		d->ch_keep_thr[ch] = qs * keep_thr;
		d->ch_inv_floor[ch] = QUARTER / qs;
	}
#else
	for (int b = 0; b < d->n; b++)
		d->inv_quarter[b] = 1.0f / d->quarter[b];
	for (int ui = 0; ui < d->n_usable; ui++) {
		int ch = d->usable_ch[ui];
		int c = d->centre[ch];
		float qs = d->quarter[c - 1] + d->quarter[c] + d->quarter[c + 1];

		d->ch_qsum[ch] = qs;
		d->ch_open_thr[ch] = qs * open_thr;
		d->ch_keep_thr[ch] = qs * keep_thr;
		d->ch_inv_floor[ch] = QUARTER / qs;
	}
#endif
}

static void publish_floors(struct esb_detect *d)
{
	for (int ui = 0; ui < d->n_usable; ui++) {
		int ch = d->usable_ch[ui];

		atomic_store_explicit(&d->ch_floor[ch], d->ch_qsum[ch] / QUARTER * d->scale, memory_order_relaxed);
	}
}

static inline void open_add(struct esb_detect *d, int ch)
{
	if (d->open_pos[ch] < 0) {
		d->open_pos[ch] = d->n_open;
		d->open_ch[d->n_open++] = ch;
	}
}

static inline void open_remove(struct esb_detect *d, int ch)
{
	int pos = d->open_pos[ch];

	if (pos >= 0) {
		int last_ch = d->open_ch[--d->n_open];

		d->open_ch[pos] = last_ch;
		d->open_pos[last_ch] = pos;
		d->open_pos[ch] = -1;
	}
}

struct esb_detect *esb_detect_new(const struct esb_detect_cfg *cfg, esb_burst_fn cb, void *ctx)
{
	struct esb_detect *d = calloc(1, sizeof(*d));
	float sum = 0.0f;

	if (!d)
		return NULL;
	d->cfg = *cfg;
	if (d->cfg.max_us <= 0.0)
		d->cfg.max_us = 3800.0;
	d->cfg.open_db = powf(10.0f, cfg->open_db / 10.0f);
	d->cfg.strong_db = powf(10.0f, cfg->strong_db / 10.0f);
	d->keep = powf(10.0f, (cfg->open_db - KEEP_DB) / 10.0f);
	if (d->keep < KEEP_MIN)
		d->keep = KEEP_MIN;
	if (d->keep > d->cfg.open_db)
		d->keep = d->cfg.open_db;
	d->cb = cb;
	d->ctx = ctx;

	/* Target 625 kHz bin spacing at any supported rate (256 @ 160, 128 @ 80, 64 @ 40). */
	d->n = (int)lrint(cfg->fs / 625000.0);
	if (d->n < 32 || d->n > N_MAX || (d->n & (d->n - 1))) {
		free(d);
		return NULL;
	}
	{
		double slices_per_look = (cfg->fs * LOOK_S) / (double)ESB_SLICE_SAMPLES;

		if (cfg->fs >= 150000000.0) {
			/* At 160 Msps, 1 look every 3 slices (38.4 us = 26k FFTs/s) catches even 32 us
			 * 0-byte 2M ACKs while giving 4.2 looks per 32B 2M video packet. */
			d->slice_stride = 3;
			d->looks = 1;
			d->look_samples = d->slice_stride * ESB_SLICE_SAMPLES;
		} else if (slices_per_look >= 1.5) {
			d->slice_stride = (int)lrint(slices_per_look);
			d->looks = 1;
			d->look_samples = d->slice_stride * ESB_SLICE_SAMPLES;
		} else {
			d->slice_stride = 1;
			d->looks = (int)lrint((double)ESB_SLICE_SAMPLES / (cfg->fs * LOOK_S));
			if (d->looks < 1)
				d->looks = 1;
			if (d->looks > ESB_SLICE_SAMPLES / d->n)
				d->looks = ESB_SLICE_SAMPLES / d->n;
			d->look_samples = ESB_SLICE_SAMPLES / d->looks;
		}
	}
	d->max_looks = (int)ceil((d->cfg.max_us * 1e-6 * cfg->fs) / (double)d->look_samples);
	if (d->max_looks < 10)
		d->max_looks = 10;

	d->prime = calloc(PRIME_LOOKS, sizeof(*d->prime));
	if (!d->prime) {
		free(d);
		return NULL;
	}

	d->log2n = 0;
	for (int t = d->n; t > 1; t >>= 1)
		d->log2n++;
	for (int i = 0; i < d->n; i++) {
		int r = 0, x = i;

		for (int b = 0; b < d->log2n; b++) {
			r = (r << 1) | (x & 1);
			x >>= 1;
		}
		d->bitrev[i] = (uint16_t)r;
	}
	for (int k = 0; k < d->n / 2; k++) {
		double a = -6.28318530717958647692 * (double)k / (double)d->n;

		d->tw_re[k] = (float)cos(a);
		d->tw_im[k] = (float)sin(a);
	}
	for (int half = 1; half <= d->n / 2; half <<= 1) {
		int step = d->n / (2 * half);

		for (int j = 0; j < half; j++) {
			d->tw_stage_re[half + j] = d->tw_re[j * step];
			d->tw_stage_im[half + j] = d->tw_im[j * step];
		}
	}

	/* 4-term Blackman-Harris window (~-92 dB sidelobes). */
	for (int i = 0; i < d->n; i++) {
		double a = 6.28318530717958647692 * (double)i / (double)(d->n - 1);
		float w = (float)(0.35875 - 0.48829 * cos(a) + 0.14128 * cos(2.0 * a) - 0.01168 * cos(3.0 * a));

		d->window[i] = w;
		sum += w * w;
	}
	d->scale = 1.0f / (sum * (float)d->n);

	double bin_hz = cfg->fs / (double)d->n;
	int use_mask = mask_any(cfg->chan_mask);

	d->n_usable = 0;
	for (int ch = 0; ch < ESB_NCHAN; ch++) {
		d->open_pos[ch] = -1;
		double off = esb_channel_hz(ch) - cfg->lo_hz;
		double pos = (double)(d->n / 2) + off / bin_hz;
		int c = d->n / 2 + (int)lrint(off / bin_hz);
		int lo = (int)floor(pos);
		float frac = (float)(pos - (double)lo);
		int allowed = !use_mask || ((cfg->chan_mask[ch >> 3] >> (ch & 7)) & 1u);

		d->centre[ch] = c;
		d->bin_lo[ch] = lo;
		d->bin_w0[ch] = 1.0f - frac;
		d->bin_w1[ch] = frac;
		/* Keep channel and its ±1 neighbor bins safely inside Nyquist (±0.45 * fs). */
		d->usable[ch] = allowed && fabs(off) <= 0.45 * cfg->fs &&
				c - HALF_BINS >= 1 && c + HALF_BINS < d->n - 1 &&
				lo >= 1 && lo + 1 < d->n - 1;
		if (d->usable[ch])
			d->usable_ch[d->n_usable++] = ch;
	}
	return d;
}

void esb_detect_free(struct esb_detect *d)
{
	if (!d)
		return;
	free(d->prime);
	free(d);
}

int esb_detect_stride(const struct esb_detect *d)
{
	return d ? d->slice_stride : 1;
}

void esb_detect_reset(struct esb_detect *d)
{
	if (!d)
		return;
	for (int ch = 0; ch < ESB_NCHAN; ch++) {
		d->at[ch].open = 0;
		d->open_pos[ch] = -1;
	}
	if (d->had_wide) {
		memset(d->wide_prev, 0, sizeof(d->wide_prev));
		d->had_wide = 0;
	}
	d->n_open = 0;
}

void esb_detect_dc(const struct esb_detect *d, float *i, float *q)
{
	*i = d->dc_i;
	*q = d->dc_q;
}

int esb_detect_take_peak(struct esb_detect *d)
{
	return atomic_exchange_explicit(&d->peak, 0, memory_order_relaxed);
}

int esb_detect_take_clips(struct esb_detect *d)
{
	return atomic_exchange_explicit(&d->clip_looks, 0, memory_order_relaxed);
}

uint64_t esb_detect_images(const struct esb_detect *d)
{
	return atomic_load_explicit(&d->images, memory_order_relaxed);
}

float esb_detect_floor(const struct esb_detect *d, int ch)
{
	if (ch < 0 || ch >= ESB_NCHAN || !d->usable[ch])
		return 0.0f;
	return atomic_load_explicit(&d->ch_floor[ch], memory_order_relaxed);
}

static void close_burst(struct esb_detect *d, int ch)
{
	struct esb_open *o = &d->at[ch];
	struct esb_burst b;

	o->open = 0;
	open_remove(d, ch);
	/* Require >= 2 active looks (or 1 strong look) so single-look noise spikes drop. */
	if (o->n_active < 2 && !o->strong)
		return;
	if (o->mirror > IMAGE_OVER * o->own &&
	    o->dot_re * o->dot_re + o->dot_im * o->dot_im > IMAGE_COHERENCE2 * o->mirror * o->own) {
		atomic_fetch_add_explicit(&d->images, 1, memory_order_relaxed);
		return;
	}
	b.channel = ch;
	/* Pad 1 look before and 1 look after the last active look (plus DDC_PAD_US in pipeline). */
	b.first = (int64_t)(o->first > 0 ? o->first - 1 : 0) * d->look_samples;
	b.last = (int64_t)(o->last + 1) * d->look_samples;
	b.power = (float)(o->power / (double)(o->n_active > 0 ? o->n_active : 1)) * d->scale;
	b.floor = esb_detect_floor(d, ch);
	d->cb(d->ctx, &b);
}

static void look(struct esb_detect *d, uint64_t idx, const uint32_t *words)
{
	float re[N_MAX], im[N_MAX], p[N_MAX];
	float sum_i = 0.0f, sum_q = 0.0f, top = 0.0f;
	const int n = d->n, half = n >> 1;
	const float dc_i = d->dc_i, dc_q = d->dc_q;

#if defined(__ARM_NEON)
	{
		float wr_tmp[N_MAX], wi_tmp[N_MAX];
		float32x4_t v_dci = vdupq_n_f32(dc_i);
		float32x4_t v_dcq = vdupq_n_f32(dc_q);
		int32x4_t v_si = vdupq_n_s32(0), v_sq = vdupq_n_s32(0);
		int16x8_t v_top = vdupq_n_s16(0);

		for (int i = 0; i < n; i += 8) {
			int16x8x2_t raw = vld2q_s16((const int16_t *)(const void *)(words + i));
			int16x8_t q16 = vshrq_n_s16(vshlq_n_s16(raw.val[0], 2), 2);
			int16x8_t i16 = vshrq_n_s16(vshlq_n_s16(raw.val[1], 2), 2);

			v_top = vmaxq_s16(v_top, vmaxq_s16(vabsq_s16(i16), vabsq_s16(q16)));
			v_si = vpadalq_s16(v_si, i16);
			v_sq = vpadalq_s16(v_sq, q16);

			float32x4_t w0 = vld1q_f32(d->window + i);
			float32x4_t w1 = vld1q_f32(d->window + i + 4);
			float32x4_t i0 = vmulq_f32(vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(i16))), v_dci), w0);
			float32x4_t q0 = vmulq_f32(vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(q16))), v_dcq), w0);
			float32x4_t i1 = vmulq_f32(vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(i16))), v_dci), w1);
			float32x4_t q1 = vmulq_f32(vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(q16))), v_dcq), w1);

			vst1q_f32(wr_tmp + i, i0);
			vst1q_f32(wi_tmp + i, q0);
			vst1q_f32(wr_tmp + i + 4, i1);
			vst1q_f32(wi_tmp + i + 4, q1);
		}
		sum_i = (float)vaddvq_s32(v_si);
		sum_q = (float)vaddvq_s32(v_sq);
		top = (float)vmaxvq_s16(v_top);
		for (int i = 0; i < n; i++) {
			unsigned int r = d->bitrev[i];

			re[r] = wr_tmp[i];
			im[r] = wi_tmp[i];
		}
	}
#else
	for (int i = 0; i < n; i++) {
		uint32_t w = words[i];
		float vi = (float)((int32_t)(w << 2) >> 18);
		float vq = (float)((int32_t)(w << 18) >> 18);
		float ai = fabsf(vi), aq = fabsf(vq);

		sum_i += vi;
		sum_q += vq;
		if (ai > top)
			top = ai;
		if (aq > top)
			top = aq;
		int r = d->bitrev[i];
		float win = d->window[i];

		re[r] = (vi - dc_i) * win;
		im[r] = (vq - dc_q) * win;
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

		vst1q_f32(p + b, vmlaq_f32(vmulq_f32(r0, r0), i0, i0));
		vst1q_f32(p + b + half, vmlaq_f32(vmulq_f32(r1, r1), i1, i1));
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

	const int do_floor = ((idx & 3u) == 0);
	int active_list[ESB_NCHAN];
	float active_sig[ESB_NCHAN], active_ratio[ESB_NCHAN], active_peak[ESB_NCHAN];
	uint8_t active_solid[ESB_NCHAN];
	int n_active = 0;

	for (int ui = 0; ui < d->n_usable; ui++) {
		int ch = d->usable_ch[ui];
		int c = d->centre[ch];
		float s = p[c - 1] + p[c] + p[c + 1];
		int is_solid = s > d->ch_open_thr[ch];

		if (is_solid || (d->at[ch].open && s > d->ch_keep_thr[ch])) {
			int lo = d->bin_lo[ch];

			active_list[n_active] = ch;
			active_sig[n_active] = s;
			active_ratio[n_active] = s * d->ch_inv_floor[ch];
			active_peak[n_active] = d->bin_w0[ch] * p[lo] + d->bin_w1[ch] * p[lo + 1];
			active_solid[n_active] = (uint8_t)is_solid;
			n_active++;
		}
	}

	if (n_active >= 3) {
		/* Compensate instantaneous broadband floor lift (reciprocal mixing / TX phase noise /
		 * ADC quantization noise raised across the entire 160 MHz band during a strong nearby
		 * transmission). The lower quartile (4th of 16) of strided bins across the whole band
		 * is ~1.0 under normal noise + Wi-Fi, but tracks any whole-band floor lift directly. */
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
					active_peak[keep_n] = active_peak[ai];
					active_solid[keep_n] = (uint8_t)is_sol;
					keep_n++;
				}
			}
			n_active = keep_n;
		}
	}

	uint8_t busy[N_MAX];
	int any_busy = 0, any_wide = 0;

	if (n_active > 0) {
		float *sig = d->sc_sig, *ratio = d->sc_ratio, *peak = d->sc_peak;
		uint8_t *solid = d->sc_solid, *suppressed = d->sc_suppressed, *wide_now = d->sc_wide_now;

		if (do_floor)
			memset(busy, 0, (size_t)n);
		for (int ai = 0; ai < n_active; ai++) {
			int ch = active_list[ai];

			sig[ch] = active_sig[ai];
			ratio[ch] = active_ratio[ai];
			peak[ch] = active_peak[ai];
			solid[ch] = active_solid[ai];
		}

		/* Reject broadband interferers (strong 20/40 MHz Wi-Fi lighting up 10+ channels across
		 * >= 12 MHz, OR weaker flat-top Wi-Fi with >= 6 channels within 10 dB of the run peak),
		 * while keeping any narrowband ESB burst standing >= +10.8 dB above the wideband run's
		 * median power, and marking wideband bins busy so noise floors stay clean. */
		for (int rs = 0; rs < n_active; ) {
			int re_idx = rs;

			while (re_idx + 1 < n_active && active_list[re_idx + 1] - active_list[re_idx] <= 3)
				re_idx++;
			int count = re_idx - rs + 1;
			int span = active_list[re_idx] - active_list[rs] + 1;
			int is_wide = (count >= WIDE_MIN_COUNT && span >= WIDE_MIN_SPAN);

			if (!is_wide && count >= WIDE_FLAT_MIN && span >= WIDE_FLAT_MIN + 1) {
				float max_r = 0.0f;
				int flat = 0;

				for (int k = 0; k < count; k++) {
					float v = ratio[active_list[rs + k]];

					if (v > max_r)
						max_r = v;
				}
				for (int k = 0; k < count; k++) {
					if (ratio[active_list[rs + k]] >= 0.10f * max_r)
						flat++;
				}
				if (flat >= WIDE_FLAT_MIN)
					is_wide = 1;
			}

			if (is_wide) {
				float rv[ESB_NCHAN];

				for (int k = 0; k < count; k++) {
					float val = ratio[active_list[rs + k]];
					int j = k;

					for (; j > 0 && rv[j - 1] > val; j--)
						rv[j] = rv[j - 1];
					rv[j] = val;
				}
				float med = rv[count / 2];
				int lo_edge = active_list[rs] > 0 ? active_list[rs] - 1 : 0;
				int hi_edge = active_list[re_idx] + 1 < ESB_NCHAN ? active_list[re_idx] + 1 : ESB_NCHAN - 1;

				for (int ch = lo_edge; ch <= hi_edge; ch++) {
					if (do_floor && d->usable[ch]) {
						for (int b = d->centre[ch] - HALF_BINS; b <= d->centre[ch] + HALF_BINS; b++)
							busy[b] = 1;
						any_busy = 1;
					}
					float keep_ratio = (d->at[ch].open && d->at[ch].n_active >= 4)
								   ? WIDE_OPEN_RATIO
								   : WIDE_SPIKE_RATIO;

					if (ratio[ch] <= keep_ratio * med) {
						suppressed[ch] = 1;
						wide_now[ch] = 1;
						any_wide = 1;
						/* Cancel 1-look leading-edge openings from the Wi-Fi frame's start. */
						if (d->at[ch].open && d->at[ch].n_active <= 1) {
							d->at[ch].open = 0;
							open_remove(d, ch);
						}
					}
				}
			}
			rs = re_idx + 1;
		}

		/* Suppress trailing-edge ghosts on channels that were inside a wideband Wi-Fi run 1 look ago. */
		if (d->had_wide) {
			for (int ai = 0; ai < n_active; ai++) {
				int ch = active_list[ai];

				if (!suppressed[ch] && d->wide_prev[ch] && !d->at[ch].open)
					suppressed[ch] = 1;
			}
		}

		/* Suppress monotonic shoulders/skirts around narrowband peaks (a single strong 2 Mbps
		 * burst spans ±1..±3 MHz; only the local spectral peak should open a burst, with 3 dB
		 * hysteresis so a burst centered at X.5 MHz stays on one channel instead of chattering).
		 * Also suppress non-monotonic PA spectral regrowth / far sidelobes at ±2..±4 MHz from
		 * strong -45..-55 dBm transmitters (+9/+12/+16 dB below peak) so adjacent hopping
		 * channels (e.g. ±2..±3 MHz apart) don't open simultaneous ghost bursts and double DDC load. */
		static const float skirt_thr[5] = { 0.0f, 0.0f, 8.0f, 16.0f, 40.0f };

		for (int ai = 0; ai < n_active; ai++) {
			int ch = active_list[ai];

			if (suppressed[ch])
				continue;
			float r = ratio[ch];
			float pk = peak[ch];
			float pkl = ch > 0 ? peak[ch - 1] : 0.0f;
			float pkr = ch + 1 < ESB_NCHAN ? peak[ch + 1] : 0.0f;

			if (d->at[ch].open) {
				if (pkl > 3.0f * pk || pkr > 3.0f * pk) {
					suppressed[ch] = 1;
					continue;
				}
			} else {
				int adj_open = (ch > 0 && d->at[ch - 1].open && pk <= 3.0f * pkl) ||
					       (ch + 1 < ESB_NCHAN && d->at[ch + 1].open && pk <= 3.0f * pkr);

				if (adj_open || pkl > pk || pkr >= pk) {
					suppressed[ch] = 1;
					continue;
				}
			}
			for (int off = 2; off <= 4; off++) {
				float thr = skirt_thr[off];

				if ((ch >= off && !suppressed[ch - off] && ratio[ch - off] > thr * r) ||
				    (ch + off < ESB_NCHAN && !suppressed[ch + off] && ratio[ch + off] > thr * r)) {
					suppressed[ch] = 1;
					break;
				}
			}
		}
		for (int ai = 0; ai < n_active; ai++)
			if (suppressed[active_list[ai]])
				ratio[active_list[ai]] = 0.0f;

		for (int ai = 0; ai < n_active; ai++) {
			int best = active_list[ai];

			if (ratio[best] <= 0.0f)
				continue;
			struct esb_open *o = &d->at[best];

			if (!o->open) {
				if (!solid[best])
					continue;
				*o = (struct esb_open){ .open = 1, .first = idx };
				open_add(d, best);
			}
			o->last = idx;
			if (!solid[best])
				continue;
			o->n_active++;
			o->strong |= ratio[best] > d->cfg.strong_db;
			o->power += sig[best];
			if (do_floor)
				any_busy = 1;
			for (int b = d->centre[best] - HALF_BINS; b <= d->centre[best] + HALF_BINS; b++) {
				int m = n - b;

				if (do_floor)
					busy[b] = 1;
				if (m > 0 && m < n && m != b) {
					int kb = (b + half) & (n - 1);
					int km = (m + half) & (n - 1);
					float dr = re[kb] * re[km] - im[kb] * im[km];
					float di = re[kb] * im[km] + im[kb] * re[km];

					o->own += p[b];
					o->mirror += p[m];
					o->dot_re += (double)dr;
					o->dot_im += (double)di;
				}
			}
		}

		if (any_wide) {
			memcpy(d->wide_prev, wide_now, sizeof(d->wide_prev));
			d->had_wide = 1;
			memset(suppressed, 0, sizeof(d->sc_suppressed));
			memset(wide_now, 0, sizeof(d->sc_wide_now));
		} else {
			if (d->had_wide) {
				memset(d->wide_prev, 0, sizeof(d->wide_prev));
				d->had_wide = 0;
			}
			for (int ai = 0; ai < n_active; ai++)
				suppressed[active_list[ai]] = 0;
		}
		for (int ai = 0; ai < n_active; ai++) {
			int ch = active_list[ai];

			ratio[ch] = 0.0f;
			peak[ch] = 0.0f;
			solid[ch] = 0;
		}
	} else if (d->had_wide) {
		memset(d->wide_prev, 0, sizeof(d->wide_prev));
		d->had_wide = 0;
	}

	if (d->n_open > 0) {
		for (int oi = d->n_open - 1; oi >= 0; oi--) {
			int ch = d->open_ch[oi];
			struct esb_open *o = &d->at[ch];

			if (idx - o->last >= QUIET_LOOKS) {
				close_burst(d, ch);
			} else if (idx - o->first >= (uint64_t)d->max_looks) {
				double avg_p = o->power / (double)(o->n_active > 0 ? o->n_active : 1);

				close_burst(d, ch);
				/* Immediately re-open with >= 180 us overlap (4 looks @ 51.2 us, 5 @ 38.4 us, 7 @ 25.6 us)
				 * so continuous back-to-back 32B packets straddling max_us are never cut. */
				uint64_t ov = (uint64_t)(d->slice_stride >= 3 ? 4 : 6);

				*o = (struct esb_open){
					.open = 1,
					.n_active = 1,
					.strong = 1,
					.first = idx > ov ? idx - ov : 0,
					.last = idx,
					.power = avg_p,
				};
				open_add(d, ch);
			}
		}
	}

	/* Update per-bin lower-quartile noise floor every 4th look (153.6 us @ 160M) using branchless NEON. */
	if (do_floor) {
		const float up_q = 1.0f + 0.25f * ETA, dn_q = 1.0f - 0.75f * ETA;
		const float up_b = 1.0f + 0.25f * (ETA / 16.0f), dn_b = 1.0f - 0.75f * (ETA / 16.0f);

		if (!any_busy) {
#if defined(__ARM_NEON)
			const float32x4_t v_up = vdupq_n_f32(up_q);
			const float32x4_t v_dn = vdupq_n_f32(dn_q);
			const float32x4_t v_min = vdupq_n_f32(1e-6f);

			for (int b = 0; b < n; b += 4) {
				float32x4_t qv = vld1q_f32(d->quarter + b);
				float32x4_t pv = vld1q_f32(p + b);
				float32x4_t fac = vbslq_f32(vcgtq_f32(pv, qv), v_up, v_dn);

				vst1q_f32(d->quarter + b, vmaxq_f32(vmulq_f32(qv, fac), v_min));
			}
#else
			for (int b = 0; b < n; b++) {
				float v = d->quarter[b] * (p[b] > d->quarter[b] ? up_q : dn_q);

				d->quarter[b] = v < 1e-6f ? 1e-6f : v;
			}
#endif
		} else {
#if defined(__ARM_NEON)
			const float32x4_t v_upq = vdupq_n_f32(up_q), v_dnq = vdupq_n_f32(dn_q);
			const float32x4_t v_upb = vdupq_n_f32(up_b), v_dnb = vdupq_n_f32(dn_b);
			const float32x4_t v_min = vdupq_n_f32(1e-6f);
			const uint32x4_t v_zero = vdupq_n_u32(0);

			for (int b = 0; b < n; b += 4) {
				uint32_t bm[4] = { busy[b], busy[b + 1], busy[b + 2], busy[b + 3] };
				uint32x4_t is_b = vcgtq_u32(vld1q_u32(bm), v_zero);
				float32x4_t qv = vld1q_f32(d->quarter + b);
				float32x4_t pv = vld1q_f32(p + b);
				uint32x4_t gt = vcgtq_f32(pv, qv);
				float32x4_t fq = vbslq_f32(gt, v_upq, v_dnq);
				float32x4_t fb = vbslq_f32(gt, v_upb, v_dnb);
				float32x4_t fac = vbslq_f32(is_b, fb, fq);

				vst1q_f32(d->quarter + b, vmaxq_f32(vmulq_f32(qv, fac), v_min));
			}
#else
			for (int b = 0; b < n; b++) {
				float fac = busy[b] ? (p[b] > d->quarter[b] ? up_b : dn_b)
						    : (p[b] > d->quarter[b] ? up_q : dn_q);
				float v = d->quarter[b] * fac;

				d->quarter[b] = v < 1e-6f ? 1e-6f : v;
			}
#endif
		}
		if ((idx & 15u) == 0)
			refresh_ch_qsum(d);
		if ((idx & 63u) == 0)
			publish_floors(d);
	}
}

void esb_detect_slice(struct esb_detect *d, uint64_t seq, const uint32_t *words)
{
	if (!words || (d->primed && seq != d->last_seq + (uint64_t)d->slice_stride && seq != d->last_seq + 1)) {
		for (int ch = 0; ch < ESB_NCHAN; ch++)
			if (d->at[ch].open)
				close_burst(d, ch);
		if (!words)
			return;
	}
	d->last_seq = seq;
	if (d->slice_stride > 1) {
		if ((seq % (uint64_t)d->slice_stride) != 0)
			return;
		look(d, seq / (uint64_t)d->slice_stride, words);
	} else {
		for (int k = 0; k < d->looks; k++)
			look(d, seq * (uint64_t)d->looks + (uint64_t)k, words + k * d->look_samples);
	}
}
